local config = require("config")
local github = require("github")
local llm = require("llm")
local prompts = require("prompts.yanogawa")
local review_agent = require("agent.review")
local schema = require("db.schema")
local worktree = require("worktree")

local cfg = assert(config.load({
  owner = "sentomk",
  bot_login = "yanogawa[bot]",
  openrouter_api_key = "sk-or-test",
  github_token = "ghp_test",
  db_path = ":memory:",
}))

local conn <close> = assert(db.open(":memory:"))
assert(schema.migrate(conn))

-- Seed one public engineering preference and one owner-only preference.
assert(schema.upsert_memory(conn, {
  scope = "style",
  topic = "c.check_null",
  visibility = "public",
  rule = "Always check allocation results before dereferencing.",
  rationale = "Avoid null dereference on OOM.",
  confidence = 0.9,
}))
assert(schema.upsert_memory(conn, {
  scope = "tone",
  topic = "owner.secret_pref",
  visibility = "owner_only",
  rule = "OWNER_PRIVATE_RULE_MARKER",
  rationale = "Only for owner PRs.",
  confidence = 0.95,
}))

local wt_root = "/tmp/yanogawa-agent-test"
local wt <close> = assert(worktree.prepare_local({
  repo_path = ".",
  ref = "HEAD",
  worktree_root = wt_root,
}))

local sample_diff = table.concat({
  "diff --git a/tests/lua/smoke.lua b/tests/lua/smoke.lua",
  "index 1111111..2222222 100644",
  "--- a/tests/lua/smoke.lua",
  "+++ b/tests/lua/smoke.lua",
  "@@ -1,1 +1,2 @@",
  ' assert(os == nil, "os library must be disabled")',
  '+assert(io == nil, "io library must be disabled")',
}, "\n") .. "\n"

-- 1. Owner PR dry-run: real sandboxed tools + hunk validation + consistency check
do
  local turn = 0
  local captured_sys_prompt = nil

  local function mock_owner_llm(req)
    local body = assert(json.decode(req.body))
    if not captured_sys_prompt then
      captured_sys_prompt = body.messages[1].content
    end
    turn = turn + 1

    if turn == 1 then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({
          model = "anthropic/claude-sonnet-5.5",
          choices = json.array({
            {
              finish_reason = "tool_calls",
              message = {
                role = "assistant",
                content = json.null,
                tool_calls = json.array({
                  {
                    id = "c1",
                    type = "function",
                    ["function"] = {
                      name = "read_lines",
                      arguments = '{"path":"src/lua_env.h","start_line":1,"end_line":3}',
                    },
                  },
                  {
                    id = "c2",
                    type = "function",
                    ["function"] = {
                      name = "search_code",
                      arguments = '{"pattern":"yg_lua_new_with_limit","path_glob":"src/*.h"}',
                    },
                  },
                  {
                    id = "c3",
                    type = "function",
                    ["function"] = {
                      name = "git_log",
                      arguments = '{"limit":2}',
                    },
                  },
                  {
                    id = "c3b",
                    type = "function",
                    ["function"] = {
                      name = "list_files",
                      arguments = "{}",
                    },
                  },
                }),
              },
            },
          }),
          usage = { prompt_tokens = 200, completion_tokens = 40, total_tokens = 240 },
        }),
      }
    elseif turn == 2 then
      -- Confirm real sandbox tool outputs were fed back into messages.
      local tool_text = ""
      for i = 1, #body.messages do
        if body.messages[i].role == "tool" then
          tool_text = tool_text .. "\n" .. body.messages[i].content
        end
      end
      assert(tool_text:find("#ifndef YANOGAWA_LUA_ENV_H", 1, true) ~= nil, "read_lines output missing")
      assert(tool_text:find("lua_State *yg_lua_new_with_limit", 1, true) ~= nil, "search_code output missing")
      assert(
        tool_text:find("yanogawa.example.json", 1, true) ~= nil,
        "root file must not be truncated behind third_party/"
      )
      assert(tool_text:find("third_party/ (", 1, true) ~= nil, "third_party/ must be collapsed in full list_files")

      -- Try submitting an out-of-hunk line number (999) to test self-correction.
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({
          model = "anthropic/claude-sonnet-5.5",
          choices = json.array({
            {
              finish_reason = "tool_calls",
              message = {
                role = "assistant",
                content = json.null,
                tool_calls = json.array({
                  {
                    id = "c4",
                    type = "function",
                    ["function"] = {
                      name = "submit_review",
                      arguments = json.encode({
                        verdict = "comment",
                        summary = "Checking line.",
                        comments = json.array({
                          {
                            path = "tests/lua/smoke.lua",
                            line = 999,
                            side = "RIGHT",
                            severity = "low",
                            body = "Out of hunk.",
                          },
                        }),
                      }),
                    },
                  },
                }),
              },
            },
          }),
          usage = { prompt_tokens = 260, completion_tokens = 35, total_tokens = 295 },
        }),
      }
    elseif turn == 3 then
      local last = body.messages[#body.messages]
      assert(
        last.content:find("valid RIGHT ranges: 1-2", 1, true) ~= nil,
        "expected valid range hint: " .. last.content
      )

      -- Try inconsistent verdict (approve with high severity finding).
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({
          model = "anthropic/claude-sonnet-5.5",
          choices = json.array({
            {
              finish_reason = "tool_calls",
              message = {
                role = "assistant",
                content = json.null,
                tool_calls = json.array({
                  {
                    id = "c5",
                    type = "function",
                    ["function"] = {
                      name = "submit_review",
                      arguments = json.encode({
                        verdict = "approve",
                        summary = "Looks good.",
                        comments = json.array({
                          {
                            path = "tests/lua/smoke.lua",
                            line = 2,
                            side = "RIGHT",
                            severity = "high",
                            body = "Blocker.",
                          },
                        }),
                      }),
                    },
                  },
                }),
              },
            },
          }),
          usage = { prompt_tokens = 280, completion_tokens = 30, total_tokens = 310 },
        }),
      }
    else
      local last = body.messages[#body.messages]
      assert(last.content:find("cannot be 'approve'", 1, true) ~= nil)

      -- Submit clean approval.
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({
          model = "anthropic/claude-sonnet-5.5",
          choices = json.array({
            {
              finish_reason = "tool_calls",
              message = {
                role = "assistant",
                content = json.null,
                tool_calls = json.array({
                  {
                    id = "c6",
                    type = "function",
                    ["function"] = {
                      name = "submit_review",
                      arguments = json.encode({
                        verdict = "approve",
                        summary = "The sandbox assertions look clean. Merge it when ready.",
                        review_note = "Clean landing, nothing left dangling.",
                        comments = json.array({}),
                      }),
                    },
                  },
                }),
              },
            },
          }),
          usage = { prompt_tokens = 300, completion_tokens = 25, total_tokens = 325 },
        }),
      }
    end
  end

  local res = assert(review_agent.run({
    cfg = cfg,
    db_conn = conn,
    llm_client = llm.new(cfg, { http_request = mock_owner_llm, backoff_ms = 0 }),
    owner = "sentomk",
    repo = "yanogawa",
    pr = {
      number = 10,
      title = "Tighten runtime smoke assertions",
      body = "Ensure io is disabled.",
      user = { login = "sentomk" },
      base = { ref = "main" },
      head = { ref = "feat/smoke", sha = "deadbeef1234" },
    },
    raw_diff = sample_diff,
    worktree_path = wt.path,
    dry_run = true,
  }))

  assert(res.is_owner == true)
  assert(res.memories_used == 2)
  assert(captured_sys_prompt:find("OWNER_PRIVATE_RULE_MARKER", 1, true) ~= nil)
  assert(captured_sys_prompt:find("Always check allocation results", 1, true) ~= nil)
  assert(
    captured_sys_prompt:find("longtime companion", 1, true) ~= nil,
    "owner prompt should include owner persona grounding"
  )
  assert(captured_sys_prompt:find("skateboard", 1, true) == nil, "prompt should not inject literal backstory nouns")
  assert(res.review.verdict == "approve")
  assert(res.turns == 4)
  assert(res.usage.total_tokens == 1170)
  assert(res.rendered_comment:find(prompts.REVIEW_MARKER, 1, true) ~= nil)
  assert(res.rendered_comment:find("Yanogawa Review:", 1, true) == nil, "review heading should be omitted")
  assert(res.rendered_comment:find("The sandbox assertions look clean.", 1, true) ~= nil)
  assert(res.github_review_body == "Approved by Yanogawa.\n\nClean landing, nothing left dangling.")
  assert(
    res.github_review_body:find("The sandbox assertions look clean", 1, true) == nil,
    "review body must not duplicate summary"
  )

  local run_row = assert(
    conn:query_one(
      "SELECT status, input_tokens, output_tokens FROM pr_runs WHERE repo = 'sentomk/yanogawa' AND pr_number = 10"
    )
  )
  assert(run_row.status == "completed")
  assert(run_row.input_tokens == 1040)
  assert(run_row.output_tokens == 130)
end

-- 2. External PR live-publish path: owner_only memory excluded + GitHub publish verified
do
  local captured_ext_sys = nil
  local gh_calls = { comment_created = false, review_submitted = false }

  local function mock_ext_llm(req)
    local body = assert(json.decode(req.body))
    captured_ext_sys = body.messages[1].content
    return {
      status = 200,
      headers = { ["content-type"] = "application/json" },
      body = json.encode({
        model = "anthropic/claude-sonnet-5.5",
        choices = json.array({
          {
            finish_reason = "tool_calls",
            message = {
              role = "assistant",
              content = json.null,
              tool_calls = json.array({
                {
                  id = "e1",
                  type = "function",
                  ["function"] = {
                    name = "submit_review",
                    arguments = json.encode({
                      verdict = "request_changes",
                      summary = "One issue needs attention before merging.",
                      comments = json.array({
                        {
                          path = "tests/lua/smoke.lua",
                          line = 2,
                          side = "RIGHT",
                          severity = "high",
                          body = "Verify error handling path here.",
                        },
                      }),
                    }),
                  },
                },
              }),
            },
          },
        }),
        usage = { prompt_tokens = 120, completion_tokens = 30, total_tokens = 150 },
      }),
    }
  end

  local function mock_gh_http(req)
    if req.url:find("/issues/11/comments", 1, true) and req.method == "GET" then
      return { status = 200, headers = { ["content-type"] = "application/json" }, body = "[]" }
    end
    if req.url:find("/issues/11/comments", 1, true) and req.method == "POST" then
      gh_calls.comment_created = true
      return {
        status = 201,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ id = 8801, body = "ok" }),
      }
    end
    if req.url:find("/pulls/11/reviews", 1, true) and req.method == "POST" then
      local p = assert(json.decode(req.body))
      assert(p.event == "REQUEST_CHANGES")
      assert(p.commit_id == "cafebabe5678")
      assert(#p.comments == 1 and p.comments[1].line == 2)
      gh_calls.review_submitted = true
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ id = 9901, state = "CHANGES_REQUESTED" }),
      }
    end
    error("unexpected GitHub call: " .. req.method .. " " .. req.url)
  end

  local res = assert(review_agent.run({
    cfg = cfg,
    db_conn = conn,
    github_client = github.new(cfg, { http_request = mock_gh_http, backoff_ms = 0 }),
    llm_client = llm.new(cfg, { http_request = mock_ext_llm, backoff_ms = 0 }),
    owner = "sentomk",
    repo = "yanogawa",
    pr = {
      number = 11,
      title = "External contribution",
      body = "Community PR.",
      user = { login = "external-dev" },
      base = { ref = "main" },
      head = { ref = "fix/ext", sha = "cafebabe5678" },
    },
    raw_diff = sample_diff,
    worktree_path = wt.path,
    dry_run = false,
  }))

  assert(res.is_owner == false)
  assert(res.memories_used == 1, "external PR must only receive public memories")
  assert(captured_ext_sys:find("Always check allocation results", 1, true) ~= nil)
  assert(captured_ext_sys:find("OWNER_PRIVATE_RULE_MARKER", 1, true) == nil, "owner_only memory leaked to external PR")
  assert(captured_ext_sys:find("longtime companion", 1, true) == nil, "owner persona leaked to external PR")
  assert(captured_ext_sys:find("external contributor PR", 1, true) ~= nil)
  assert(res.github_review_body == "", "external review without review_note must not repeat summary")
  assert(gh_calls.comment_created == true and gh_calls.review_submitted == true)
  assert(res.published_comment_id == 8801)

  local run_row =
    assert(conn:query_one("SELECT status, comment_id FROM pr_runs WHERE repo = 'sentomk/yanogawa' AND pr_number = 11"))
  assert(run_row.status == "completed" and run_row.comment_id == 8801)
end

-- 3. Clean owner approve live-publish path: skips creating an issue comment,
--    submits only a single concise APPROVE review card.
do
  local gh_calls = { issue_comment_posted = false, review_body = nil }

  local function mock_clean_llm(_req)
    return {
      status = 200,
      headers = { ["content-type"] = "application/json" },
      body = json.encode({
        model = "anthropic/claude-sonnet-5.5",
        choices = json.array({
          {
            finish_reason = "tool_calls",
            message = {
              role = "assistant",
              content = json.null,
              tool_calls = json.array({
                {
                  id = "a1",
                  type = "function",
                  ["function"] = {
                    name = "submit_review",
                    arguments = json.encode({
                      verdict = "approve",
                      summary = "Fine, it looks clean.\nMerge it before I change my mind. (￣^￣)",
                      comments = json.array({}),
                    }),
                  },
                },
              }),
            },
          },
        }),
        usage = { prompt_tokens = 100, completion_tokens = 20, total_tokens = 120 },
      }),
    }
  end

  local function mock_clean_gh_http(req)
    if req.url:find("/issues/12/comments", 1, true) and req.method == "GET" then
      return { status = 200, headers = { ["content-type"] = "application/json" }, body = "[]" }
    end
    if req.url:find("/issues/12/comments", 1, true) and req.method == "POST" then
      gh_calls.issue_comment_posted = true
      error("clean first-pass approve must not create an issue comment")
    end
    if req.url:find("/pulls/12/reviews", 1, true) and req.method == "POST" then
      local p = assert(json.decode(req.body))
      assert(p.event == "APPROVE")
      gh_calls.review_body = p.body
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ id = 9902, state = "APPROVED" }),
      }
    end
    error("unexpected GitHub call: " .. req.method .. " " .. req.url)
  end

  local res = assert(review_agent.run({
    cfg = cfg,
    db_conn = conn,
    github_client = github.new(cfg, { http_request = mock_clean_gh_http, backoff_ms = 0 }),
    llm_client = llm.new(cfg, { http_request = mock_clean_llm, backoff_ms = 0 }),
    owner = "sentomk",
    repo = "yanogawa",
    pr = {
      number = 12,
      title = "Tiny clean fix",
      body = "Fix typo.",
      user = { login = "sentomk" },
      base = { ref = "main" },
      head = { ref = "fix/typo", sha = "12345678abcd" },
    },
    raw_diff = sample_diff,
    worktree_path = wt.path,
    dry_run = false,
  }))

  assert(gh_calls.issue_comment_posted == false)
  assert(
    gh_calls.review_body
      == "Approved by Yanogawa.\n\nFine, it looks clean.\nMerge it before I change my mind. (￣^￣)"
  )
  assert(res.published_comment_id == nil)
end

wt:cleanup()
assert(git.remove_dir(wt_root) == true)

print("agent review tests ok")
