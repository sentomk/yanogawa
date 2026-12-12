local sys_mod = require("sys")
local config = require("config")
local github = require("github")
local llm = require("llm")

assert(sys_mod == sys)

-- 1. sys module tests
do
  local t0 = sys.monotonic_ms()
  assert(type(t0) == "number" and t0 >= 0)
  sys.sleep_ms(5)
  local t1 = sys.monotonic_ms()
  assert(t1 >= t0)

  local smoke = assert(sys.read_file("tests/lua/smoke.lua"))
  assert(smoke:find("yanogawa runtime ok", 1, true) ~= nil)

  local dir_ok, dir_err = sys.read_file("lua")
  assert(dir_ok == nil and type(dir_err) == "string")

  local missing_ok, missing_err = sys.read_file("lua/does_not_exist_xyz.lua")
  assert(missing_ok == nil and type(missing_err) == "string")
end

-- 2. config module tests
do
  local parsed = config.parse_dotenv([[
    # Comment line
    YANOGAWA_OWNER=sentomk
    export GITHUB_APP_ID="98765"
    OPENROUTER_API_KEY = 'sk-or-test'
  ]])
  assert(parsed.YANOGAWA_OWNER == "sentomk")
  assert(parsed.GITHUB_APP_ID == "98765")
  assert(parsed.OPENROUTER_API_KEY == "sk-or-test")

  local cfg = assert(config.load({
    github_api_base = "https://api.github.com///",
    openrouter_api_base = "https://openrouter.ai/api/v1/",
    owner = "sentomk",
  }))
  assert(cfg.github_api_base == "https://api.github.com")
  assert(cfg.openrouter_api_base == "https://openrouter.ai/api/v1")
  assert(cfg.review_model == "anthropic/claude-sonnet-5.5")
end

-- Throwaway RSA-2048 private key for offline JWT generation tests.
local test_priv_pem = table.concat({
  "-----BEGIN " .. "PRIVATE KEY-----",
  "MIIEvAIBADANBgkqhkiG9w0BAQEFAASCBKYwggSiAgEAAoIBAQDpbYrNsGipLXFi",
  "RGuQpATiqNamNKDEzouo4JFnR7vFP2Rwl9k0dG+AIp5+f31XYavwp6xnje6v/LuF",
  "ljncQZNwr5xUso66ANKYJntvmaHkZYKSoZ/SUv6H/MtE1blK+nL8RXdpz98rlIAR",
  "U2qnpSozy98JnJRQWxnhczgLE1vLD8GnaRebIawHPQZ6HHsNQbvJ+HxYLvU9npRf",
  "I80bTHO9bFK2R4N7oQ1I5FJaWZJQJ77PfvMYLekZERGGNGAX2iEqRMP7E8+D5JBn",
  "lZCxqeh15YILN/3ZK+E/xKsT2cYcYQSM3ZdAy6DPGBil2H2mK3O3sLceG5GoHJLK",
  "wg0HryXJAgMBAAECggEAA7Au5sQYS0AEEBzrpCvrRdeMGLExLxriWwc9VOftwBaZ",
  "1CuaC3mhf2FMpswF43kQGevUTgiQkmhIYDp47JF+rmOf8TinB6pWqX/GKIPBapXu",
  "A7oZB9421lg4r/w+gsBFS9YfJmVZ7drZUSzDvSVfbtUUT5cRQtnFpWnII2ipZSJx",
  "X8fxr6QkTh3md2HTmHiJorJ0//hKGj1uDcN4hw/7vFUqunJlP4pWwQYDu1tyBMY4",
  "DF9IUXwLMS/iPMTx1JgkIbmG/ipR2v4aJnsheSQt3iy4dRO/iz/KKV9u4jKUAdVJ",
  "DJ/FR3NaxbjcKFbuqBwRp5tRHdql2B6uxLfoZbiHJwKBgQD0h7esJosTvP0ATYGq",
  "J074X97eY1BwyP21nXGDPXFePUnBsn8YDzll3V+OdV0cbeomC9sTCQgYRWNKkegB",
  "e1hvaJwx0oLi6VeAACUnd0kQL/48A3VJ3kFKpLk4YPoMxaAcNOZI1DeFu03iUGP3",
  "7LHme/4UEbLgerYSWUBkCBHzfwKBgQD0YIKz3u/bGZ6wsE1wx0J3dXMQMR7HEzbc",
  "uyORjaEJTvYsvMyS/r1eJvimYgmYEeVhvASdvLuW62S9xOj2BrI3yOmJdUBypTEv",
  "aPoAldA3fYHBceRrTAv8TEfUsMgv543ijmZValIKvdjUA1rP4ZfFbuFOlFEIgTPZ",
  "OJn7qbjqtwKBgGKXtf67K6gxsvDET1uDrduHDB0ufeh7oY/wgywfQe51V5+5kHTq",
  "7oGb2ENgHsKvrpDYhuQN6C2hDH+shJbUXLvOuet8rTlAS/9YD6Lx/YuBTkh0PH4k",
  "Fr8521RYBXnQ1NWKnq8OobRR6P0u3J/B15jOtYrx9+V6lJ6hTc0HU/WRAoGAUDvD",
  "jeS7IVdnB6HKuyVgyDHShlVqQngngg8bHXW/knvPTV7rV7O1Xs0yxAXaGoh9pDoD",
  "1foaKPG+EKQuzF/kcXZQXqYVc86SuHsh4cFOLHnTeTy4fxXntX0h9E3aXAgNSH3y",
  "UUboCsjMAMfdL/VkTBkcdh0yAbXR3Ra9T6gooz8CgYAMjgCBphHtX2O4K7pm1Gs/",
  "mqjYNIPY5IfwGQMP7QUKUjIpbkxdWevmhFSt1Dj1VVCET/VTjze/onf/jpAPVWDk",
  "kSvjgOc9+yWpCLZ+7c2mG3OY3Ae2o3fgQnp/2pcrSxlrHk0yCDTol039ANLxfAqr",
  "MZS71ECcj75KnOfoIglOig==",
  "-----END " .. "PRIVATE KEY-----",
}, "\n") .. "\n"

-- 3. GitHub client helpers and offline mock tests
do
  assert(github.parse_iso8601("1970-01-01T00:00:00Z") == 0)
  assert(github.parse_iso8601("2024-02-29T12:34:56Z") == 1709210096)
  assert(github.url_encode_ref("feat/my branch/v1") == "feat/my%20branch/v1")

  local fake_now = 1800000000
  local calls = {}
  local token_fetches = 0
  local pr_attempts = 0
  local existing_comments = {}

  local function mock_http(req)
    calls[#calls + 1] = req
    if req.url:find("/app/installations/42/access_tokens", 1, true) then
      token_fetches = token_fetches + 1
      assert(req.headers["Authorization"]:match("^Bearer [A-Za-z0-9_%-]+%.[A-Za-z0-9_%-]+%.[A-Za-z0-9_%-]+$"))
      return {
        status = 201,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({
          token = "ghs_tok_" .. tostring(token_fetches),
          expires_at = "2027-01-15T09:00:00Z", -- 1800003600
        }),
      }
    end

    assert(req.headers["Authorization"]:match("^Bearer ghs_tok_"))

    if req.url:find("/pulls/6", 1, true) and req.method == "GET" then
      if req.headers["Accept"] == "application/vnd.github.v3.diff" then
        return {
          status = 200,
          headers = { ["content-type"] = "text/plain" },
          body = "diff --git a/a.c b/a.c\n+int x = 1;\n",
        }
      end
      pr_attempts = pr_attempts + 1
      if pr_attempts == 1 then
        return { status = 503, headers = {}, body = "temporarily unavailable" }
      end
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ number = 6, title = "Fix build" }),
      }
    end

    if req.url:find("/issues/6/comments", 1, true) and req.method == "GET" then
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode(json.array(existing_comments)),
      }
    end

    if req.url:find("/issues/6/comments", 1, true) and req.method == "POST" then
      local payload = assert(json.decode(req.body))
      local c = { id = 700, body = payload.body, user = { login = "yanogawa[bot]" } }
      existing_comments[#existing_comments + 1] = c
      return {
        status = 201,
        headers = { ["content-type"] = "application/json" },
        body = json.encode(c),
      }
    end

    if req.url:find("/issues/comments/700", 1, true) and req.method == "PATCH" then
      local payload = assert(json.decode(req.body))
      existing_comments[1].body = payload.body
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode(existing_comments[1]),
      }
    end

    if req.url:find("/pulls/6/reviews", 1, true) and req.method == "POST" then
      local payload = assert(json.decode(req.body))
      assert(payload.event == "APPROVE")
      assert(type(payload.comments) == "table" and #payload.comments == 1)
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ id = 901, state = "APPROVED" }),
      }
    end

    if req.url:find("/actions/jobs/555/logs", 1, true) then
      assert(req.body_mode == "tail")
      assert(req.max_body_bytes == 1024)
      assert(req.follow_redirects == true)
      return { status = 200, headers = { ["content-type"] = "text/plain" }, body = "FAIL: test_x\n" }
    end

    if req.url:find("/git/refs/heads/feat/my%20branch", 1, true) and req.method == "DELETE" then
      return { status = 204, headers = {}, body = "" }
    end

    if req.url:find("/graphql", 1, true) then
      local payload = assert(json.decode(req.body))
      assert(payload.variables.threadId == "PRRT_123")
      return {
        status = 200,
        headers = { ["content-type"] = "application/json" },
        body = json.encode({ data = { resolveReviewThread = { thread = { id = "PRRT_123", isResolved = true } } } }),
      }
    end

    error("unexpected mock GitHub URL: " .. req.method .. " " .. req.url)
  end

  local cfg = assert(config.load({
    github_app_id = "12345",
    github_private_key = test_priv_pem,
    bot_login = "yanogawa[bot]",
  }))
  local gh = github.new(cfg, {
    http_request = mock_http,
    now_fn = function()
      return fake_now
    end,
    backoff_ms = 0,
  })

  -- First GET triggers 503 retry and succeeds; installation token fetched once.
  local pr = assert(gh:get_pr("sentomk", "anybind", 6, 42))
  assert(pr.number == 6 and pr_attempts == 2 and token_fetches == 1)

  -- Diff reuses cached token.
  local diff = assert(gh:get_pr_diff("sentomk", "anybind", 6, 42))
  assert(diff:find("+int x = 1;", 1, true) ~= nil)
  assert(token_fetches == 1)

  -- Persistent comment creates on first call, patches on second call.
  local marker = "<!-- yanogawa:review -->"
  local c_new = assert(gh:upsert_persistent_comment("sentomk", "anybind", 6, marker, marker .. "\nv1", 42))
  assert(c_new.id == 700 and c_new.body == marker .. "\nv1")
  local c_upd = assert(gh:upsert_persistent_comment("sentomk", "anybind", 6, marker, marker .. "\nv2", 42))
  assert(c_upd.id == 700 and c_upd.body == marker .. "\nv2")

  -- Submit review, tail logs, branch delete, and GraphQL thread resolve.
  local rev = assert(gh:submit_review("sentomk", "anybind", 6, "abc123", "APPROVE", "Looks clean.", {
    { path = "a.c", line = 1, side = "RIGHT", body = "Nice." },
  }, 42))
  assert(rev.state == "APPROVED")

  local logs = assert(gh:get_job_logs_tail("sentomk", "anybind", 555, 1024, 42))
  assert(logs == "FAIL: test_x\n")

  assert(gh:delete_branch("sentomk", "anybind", "feat/my branch", 42) ~= nil)

  local gql = assert(gh:resolve_review_thread("PRRT_123", 42))
  assert(gql.resolveReviewThread.thread.isResolved == true)

  -- Advancing clock past expiry refreshes installation token.
  fake_now = 1800003550
  assert(gh:get_pr_diff("sentomk", "anybind", 6, 42))
  assert(token_fetches == 2)
end

-- 4. OpenRouter LLM client + multi-turn tool loop tests
do
  local turn_idx = 0
  local req_count = 0

  local function mock_llm_http(req)
    req_count = req_count + 1
    assert(req.headers["Authorization"] == "Bearer sk-or-unit")
    assert(req.headers["HTTP-Referer"] == "https://yanogawa.sentomk.me")
    local body = assert(json.decode(req.body))
    assert(body.reasoning and body.reasoning.effort == "high")

    -- Simulate one 429 rate-limit before turn 1 succeeds.
    if req_count == 1 then
      return {
        status = 429,
        headers = { ["retry-after"] = "1" },
        body = '{"error":"rate limited"}',
      }
    end

    turn_idx = turn_idx + 1
    if turn_idx == 1 then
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
                    id = "tc_1",
                    type = "function",
                    ["function"] = {
                      name = "read_lines",
                      arguments = '{"path":"src/main.c","start_line":1,"end_line":3}',
                    },
                  },
                }),
              },
            },
          }),
          usage = { prompt_tokens = 100, completion_tokens = 25, total_tokens = 125 },
        }),
      }
    elseif turn_idx == 2 then
      -- Model tries terminal tool with an invalid line; handler returns nil, err.
      local last_msg = body.messages[#body.messages]
      assert(last_msg.role == "tool" and last_msg.tool_call_id == "tc_1")
      assert(last_msg.content:find("int main", 1, true) ~= nil)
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
                    id = "tc_2",
                    type = "function",
                    ["function"] = {
                      name = "submit_review",
                      arguments = '{"approve":false,"line":999}',
                    },
                  },
                }),
              },
            },
          }),
          usage = { prompt_tokens = 150, completion_tokens = 30, total_tokens = 180 },
        }),
      }
    else
      -- Model sees validation error from turn 2 and submits corrected review.
      local last_msg = body.messages[#body.messages]
      assert(last_msg.role == "tool" and last_msg.tool_call_id == "tc_2")
      assert(last_msg.content:find("line 999 not in diff hunk", 1, true) ~= nil)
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
                    id = "tc_3",
                    type = "function",
                    ["function"] = {
                      name = "submit_review",
                      arguments = '{"approve":true,"line":10}',
                    },
                  },
                }),
              },
            },
          }),
          usage = { prompt_tokens = 180, completion_tokens = 20, total_tokens = 200 },
        }),
      }
    end
  end

  local cfg = assert(config.load({ openrouter_api_key = "sk-or-unit" }))
  local client = llm.new(cfg, {
    http_request = mock_llm_http,
    backoff_ms = 0,
  })

  local res = assert(client:run_tool_loop({
    model = "anthropic/claude-sonnet-5.5",
    reasoning_effort = "high",
    messages = {
      { role = "system", content = "You are Yanogawa." },
      { role = "user", content = "Review PR #6." },
    },
    tools = {
      { type = "function", ["function"] = { name = "read_lines", parameters = { type = "object" } } },
      { type = "function", ["function"] = { name = "submit_review", parameters = { type = "object" } } },
    },
    terminal_tools = { submit_review = true },
    handlers = {
      read_lines = function(args)
        assert(args.path == "src/main.c")
        return "1: int main(void) { return 0; }\n"
      end,
      submit_review = function(args)
        if args.line == 999 then
          return nil, "line 999 not in diff hunk"
        end
        return { accepted = true, approve = args.approve, line = args.line }
      end,
    },
  }))

  assert(res.terminal_tool == "submit_review")
  assert(res.terminal_result.accepted == true and res.terminal_result.approve == true)
  assert(res.turns == 3)
  assert(res.usage.prompt_tokens == 430)
  assert(res.usage.completion_tokens == 75)
  assert(res.usage.total_tokens == 505)
end

print("client tests ok")
