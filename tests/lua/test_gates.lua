local ci_feedback = require("agent.ci_feedback")
local config = require("config")
local gates = require("gates")
local github = require("github")
local llm = require("llm")
local memory_agent = require("agent.memory")
local schema = require("db.schema")

-- 1. Config loading from yanogawa.json example
do
  local cfg = assert(config.load({ config_path = "yanogawa.example.json" }))
  assert(cfg.owner == "sentomk")
  assert(cfg.bot_login == "yanogawa[bot]")
  assert(cfg.auto_merge_enabled == true)
  assert(cfg.auto_merge_require_base_ci == true)
  assert(cfg.auto_merge_method == "squash")
  assert(cfg.feedback_on_draft_pr == false)
end

-- 2. Gates: required checks, CI eval, dual-gate approvals, own-thread resolve, auto-merge + safe delete
do
  local conn <close> = assert(db.open(":memory:"))
  assert(schema.migrate(conn))

  local resolved_threads = {}
  local merged_called = false
  local deleted_branches = {}
  local reviews_list = {
    { state = "APPROVED", user = { login = "yanogawa[bot]" } },
  }
  local head_branch_protected = false

  local function mock_gh_http(req)
    local u = req.url
    if u:find("/branches/main/protection", 1, true) then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ required_status_checks = { contexts = json.array({ "PR Gate" }) } }),
      }
    end
    if u:find("/rules/branches/main", 1, true) then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode(json.array({
          {
            type = "required_status_checks",
            parameters = { required_status_checks = json.array({ { context = "lint" } }) },
          },
        })),
      }
    end
    if u:find("/rules/branches/feat/fix", 1, true) then
      local rules = head_branch_protected and { { type = "deletion" } } or {}
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode(json.array(rules)),
      }
    end
    if u:find("/branches/main", 1, true) then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ name = "main", protected = true, commit = { sha = "base111" } }),
      }
    end
    if u:find("/branches/feat/fix", 1, true) then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ name = "feat/fix", protected = head_branch_protected, commit = { sha = "head222" } }),
      }
    end
    if u:find("/commits/head222/check-runs", 1, true) then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({
          check_runs = json.array({
            { id = 1, name = "PR Gate", status = "completed", conclusion = "success" },
            { id = 2, name = "lint", status = "completed", conclusion = "success" },
            {
              id = 3,
              name = "Yanogawa review",
              status = "in_progress",
              conclusion = json.null,
              app = { slug = "yanogawa" },
            },
          }),
        }),
      }
    end
    if u:find("/commits/base111/check-runs", 1, true) then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({
          check_runs = json.array({
            { id = 10, name = "full-matrix", status = "completed", conclusion = "success" },
          }),
        }),
      }
    end
    if u:find("/status", 1, true) then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ state = "success", statuses = json.array({}) }),
      }
    end
    if u:find("/pulls/20/reviews", 1, true) then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode(json.array(reviews_list)),
      }
    end
    if u:find("/graphql", 1, true) then
      local p = assert(json.decode(req.body))
      if p.query:find("reviewThreads", 1, true) then
        return {
          status = 200,
          headers = { ["content-type"] = "application/json" },
          body = json.encode({
            data = {
              repository = {
                pullRequest = {
                  reviewThreads = {
                    nodes = json.array({
                      {
                        id = "T_BOT",
                        isResolved = false,
                        comments = { nodes = json.array({ { author = { login = "yanogawa" } } }) },
                      },
                      {
                        id = "T_HUMAN",
                        isResolved = false,
                        comments = { nodes = json.array({ { author = { login = "sentomk" } } }) },
                      },
                    }),
                  },
                },
              },
            },
          }),
        }
      else
        resolved_threads[#resolved_threads + 1] = p.variables.threadId
        return {
          status = 200,
          headers = { ["content-type"] = "application/json" },
          body = json.encode({
            data = { resolveReviewThread = { thread = { id = p.variables.threadId, isResolved = true } } },
          }),
        }
      end
    end
    if u:find("/pulls/20/merge", 1, true) and req.method == "PUT" then
      local p = assert(json.decode(req.body))
      assert(p.sha == "head222" and p.merge_method == "squash")
      merged_called = true
      return { status = 200, headers = { ["content-type"] = "application/json" }, body = '{"merged":true}' }
    end
    if u:find("/git/refs/heads/", 1, true) and req.method == "DELETE" then
      deleted_branches[#deleted_branches + 1] = u
      return { status = 204, headers = {}, body = "" }
    end
    error("unexpected mock URL: " .. req.method .. " " .. u)
  end

  local cfg = assert(config.load({
    owner = "sentomk",
    bot_login = "yanogawa[bot]",
    github_token = "ghp_test",
    auto_merge_enabled = true,
    auto_merge_require_base_ci = true,
    auto_delete_branch = true,
  }))
  local gh = github.new(cfg, { http_request = mock_gh_http, backoff_ms = 0 })

  -- External PR with only Yanogawa approval must NOT merge yet
  local ext_pr = {
    number = 20,
    state = "open",
    draft = false,
    merged = false,
    user = { login = "contributor" },
    head = { sha = "head222", ref = "feat/fix", repo = { full_name = "sentomk/anybind" } },
    base = { ref = "main", repo = { full_name = "sentomk/anybind", default_branch = "main" } },
  }
  local ok_ext, reason_ext = gates.try_auto_merge({
    cfg = cfg,
    gh = gh,
    conn = conn,
    owner = "sentomk",
    repo = "anybind",
    pr_number = 20,
    pr = ext_pr,
  })
  assert(ok_ext == false and reason_ext:find("sentomk", 1, true) ~= nil)

  -- Once sentomk also approves, external PR merges, resolves ONLY T_BOT (not T_HUMAN), and deletes branch
  reviews_list[#reviews_list + 1] = { state = "APPROVED", user = { login = "sentomk" } }
  local ok_m, reason_m = gates.try_auto_merge({
    cfg = cfg,
    gh = gh,
    conn = conn,
    owner = "sentomk",
    repo = "anybind",
    pr_number = 20,
    pr = ext_pr,
  })
  assert(ok_m == true and reason_m == "merged")
  assert(merged_called == true)
  assert(#resolved_threads == 1 and resolved_threads[1] == "T_BOT")
  assert(#deleted_branches == 1)

  -- Protected branch is never deleted
  head_branch_protected = true
  assert(gates.is_branch_protected(gh, "sentomk", "anybind", "feat/fix", "main", nil) == true)
end

-- 3. CI feedback & owner-only memory distillation
do
  local conn <close> = assert(db.open(":memory:"))
  assert(schema.migrate(conn))

  local cfg = assert(config.load({
    owner = "sentomk",
    bot_login = "yanogawa[bot]",
    github_token = "ghp_test",
    openrouter_api_key = "sk-or-test",
  }))

  local posted_ci_comment = nil
  local gh = github.new(cfg, {
    backoff_ms = 0,
    http_request = function(req)
      if req.url:find("/actions/jobs/901/logs", 1, true) then
        return {
          status = 200,
          headers = { ["content-type"] = "text/plain" },
          body = "error: undefined reference to foo\n",
        }
      end
      if req.url:find("/actions/jobs/900/logs", 1, true) then
        return {
          status = 200,
          headers = { ["content-type"] = "text/plain" },
          body = "PR Gate: required job build-linux failed\n",
        }
      end
      if req.url:find("/issues/", 1, true) and req.url:find("/comments", 1, true) and req.method == "GET" then
        return { status = 200, headers = { ["content-type"] = "application/json" }, body = "[]" }
      end
      if req.url:find("/issues/21/comments", 1, true) and req.method == "POST" then
        posted_ci_comment = assert(json.decode(req.body)).body
        return { status = 201, headers = { ["content-type"] = "application/json" }, body = json.encode({ id = 777 }) }
      end
      if req.url:find("/graphql", 1, true) then
        return {
          status = 200,
          headers = { ["content-type"] = "application/json" },
          body = json.encode({
            data = { repository = { pullRequest = { reviewThreads = { nodes = json.array({}) } } } },
          }),
        }
      end
      if req.url:find("/pulls/", 1, true) and req.method == "GET" then
        return {
          status = 200,
          headers = { ["content-type"] = "text/plain" },
          body = "diff --git a/a.c b/a.c\n+int x = 1;\n",
        }
      end
      error("unexpected URL: " .. req.url)
    end,
  })

  local haiku_calls = 0
  local mock_llm = llm.new(cfg, {
    backoff_ms = 0,
    http_request = function(req)
      local b = assert(json.decode(req.body))
      if req.url:find("/api/alpha/decisions", 1, true) then
        if b.questions.should_distill then
          local is_trivial = b.state:find("Trivial typo", 1, true) ~= nil
          return {
            status = 200,
            headers = { ["content-type"] = "application/json" },
            body = json.encode({
              model = "typesafe/jev-1.14",
              answers = {
                should_distill = is_trivial
                    and { choice = "skip", confidence = 0.98, probabilities = { distill = 0.01, skip = 0.99 } }
                  or { choice = "distill", confidence = 0.90, probabilities = { distill = 0.95, skip = 0.05 } },
              },
              usage = { input_tokens = 120, output_tokens = 20, cost = 0.00002 },
            }),
          }
        end
        local is_good = b.state:find("warning-free", 1, true) ~= nil
        return {
          status = 200,
          headers = { ["content-type"] = "application/json" },
          body = json.encode({
            model = "typesafe/jev-1.14",
            answers = {
              should_store = is_good
                  and { choice = "store", confidence = 0.94, probabilities = { store = 0.97, discard = 0.03 } }
                or { choice = "discard", confidence = 0.92, probabilities = { store = 0.04, discard = 0.96 } },
              visibility = { choice = "public", confidence = 0.80 },
              is_repo_agnostic = { noul = is_good and 0.95 or 0.05 },
            },
            usage = { input_tokens = 90, output_tokens = 20, cost = 0.00002 },
          }),
        }
      end

      haiku_calls = haiku_calls + 1
      local is_distill = b.messages[1].content:find("extract durable", 1, true) ~= nil
      local content = is_distill
          and json.encode({
            memories = json.array({
              {
                scope = "build",
                topic = "c.zero_warnings",
                rule = "Keep C11 builds warning-free under -Wall -Wextra -Wpedantic.",
                rationale = "Catches UB and ABI mismatches early.",
              },
              {
                scope = "style",
                topic = "leaked.repo",
                rule = "In anybind always run stubgen.",
                rationale = "Repo specific.",
              },
            }),
          })
        or "The linker failed on an undefined reference to `foo`. Add the missing object file to the target."
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({
          model = "anthropic/claude-haiku-5.5",
          choices = json.array({ { finish_reason = "stop", message = { role = "assistant", content = content } } }),
          usage = { prompt_tokens = 80, completion_tokens = 20, total_tokens = 100 },
        }),
      }
    end,
  })

  local ci_res = assert(ci_feedback.run({
    cfg = cfg,
    gh = gh,
    llm_client = mock_llm,
    conn = conn,
    owner = "sentomk",
    repo = "anybind",
    pr_number = 21,
    pr = {
      number = 21,
      title = "Link fix",
      user = { login = "sentomk" },
      head = { sha = "abc12345" },
      base = { ref = "main" },
    },
    failed_runs = {
      { id = 900, name = "PR Gate", conclusion = "failure" },
      { id = 901, name = "build-linux", conclusion = "failure", html_url = "https://example.com/job/901" },
    },
  }))
  assert(ci_res.comment_id == 777)
  assert(posted_ci_comment:find(ci_feedback.CI_FEEDBACK_MARKER, 1, true) ~= nil)

  -- Memory distillation: stores general rule, drops rule mentioning repo name "anybind"
  local mem_res = assert(memory_agent.distill_from_pr({
    cfg = cfg,
    gh = gh,
    llm_client = mock_llm,
    conn = conn,
    owner = "sentomk",
    repo = "anybind",
    pr = {
      number = 21,
      title = "Link fix",
      body = "Fix build",
      user = { login = "sentomk" },
      head = { sha = "abc12345" },
    },
  }))
  assert(mem_res.stored == 1, "expected only repo-agnostic rule to be stored, got " .. tostring(mem_res.stored))

  -- External PR must never distill memories
  local ext_mem = assert(memory_agent.distill_from_pr({
    cfg = cfg,
    gh = gh,
    llm_client = mock_llm,
    conn = conn,
    owner = "sentomk",
    repo = "anybind",
    pr = { number = 22, title = "Ext", user = { login = "other" }, head = { sha = "fff" } },
  }))
  assert(ext_mem.stored == 0 and ext_mem.skipped == "not_owner_pr")

  -- Trivial PR must short-circuit at the Jev gate without calling Haiku
  local calls_before = haiku_calls
  local skip_mem = assert(memory_agent.distill_from_pr({
    cfg = cfg,
    gh = gh,
    llm_client = mock_llm,
    conn = conn,
    owner = "sentomk",
    repo = "anybind",
    pr = {
      number = 23,
      title = "Trivial typo",
      body = "Fix comment typo",
      user = { login = "sentomk" },
      head = { sha = "eee" },
    },
  }))
  assert(skip_mem.stored == 0 and tostring(skip_mem.skipped):find("jev_skip", 1, true) ~= nil)
  assert(haiku_calls == calls_before, "Jev skip must not invoke Haiku")
end

print("gates, ci_feedback, and memory tests ok")
