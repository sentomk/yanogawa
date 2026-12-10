-- Console UI REST API and async job runner for Yanogawa.
-- Fast reads/writes run directly on the HTTP thread's dedicated Lua state;
-- LLM-backed review and chat jobs enqueue onto the pthread worker pool.

local config = require("config")
local llm = require("llm")
local prompts = require("prompts.yanogawa")
local review_agent = require("agent.review")
local schema = require("db.schema")

local M = {}

local function ok_json(status, tbl, enqueue_job_id)
  return status, json.encode(tbl), enqueue_job_id
end

local function err_json(status, msg)
  return status, json.encode({ error = tostring(msg) })
end

local function parse_query_param(query, key)
  if type(query) ~= "string" or query == "" then
    return nil
  end
  for pair in (query .. "&"):gmatch("([^&]+)&") do
    local k, v = pair:match("^([^=]+)=(.*)$")
    if k == key then
      return (v:gsub("%%(%x%x)", function(h)
        return string.char(tonumber(h, 16))
      end))
    end
  end
  return nil
end

local function parse_pr_spec(spec)
  local owner, repo, num = tostring(spec or ""):match("^([A-Za-z0-9._-]+)/([A-Za-z0-9._-]+)#(%d+)$")
  if not owner then
    return nil
  end
  return owner, repo, tonumber(num)
end

local function open_db(cfg)
  -- Use a short busy_timeout on the single-threaded HTTP loop so SQLite write
  -- locks from worker threads never stall incoming GitHub webhook delivery.
  local conn, err = db.open(cfg.db_path, { busy_timeout_ms = 500 })
  if not conn then
    return nil, err
  end
  local ok, merr = schema.migrate(conn)
  if not ok then
    conn:close()
    return nil, merr
  end
  return conn
end

function M.handle(req)
  local cfg, cfg_err = config.load()
  if not cfg then
    return err_json(500, cfg_err)
  end

  local conn <close>, db_err = open_db(cfg)
  if not conn then
    return err_json(500, db_err)
  end

  local uri = req.uri or ""
  local method = (req.method or "GET"):upper()

  if uri == "/api/ui/overview" and method == "GET" then
    local mem_cnt = assert(conn:query_one("SELECT COUNT(*) AS n FROM memories WHERE active = 1"))
    local run_agg = assert(
      conn:query_one("SELECT COUNT(*) AS n, COALESCE(SUM(input_tokens + output_tokens), 0) AS tokens FROM pr_runs")
    )
    local deliv_cnt = assert(conn:query_one("SELECT COUNT(*) AS n FROM deliveries"))
    local runs = assert(conn:query([[
      SELECT id, repo, pr_number, head_sha, kind, status, comment_id, model,
             input_tokens, output_tokens, created_at, updated_at
      FROM pr_runs
      ORDER BY id DESC
      LIMIT 30
    ]]))
    local deliveries = assert(conn:query([[
      SELECT delivery_id, event, repo, pr_number, status, received_at, finished_at
      FROM deliveries
      ORDER BY received_at DESC
      LIMIT 20
    ]]))
    local locks = assert(conn:query([[
      SELECT repo, base_branch, pr_number, head_sha, claimed_at, expires_at
      FROM merge_claims
      ORDER BY claimed_at DESC
    ]]))

    return ok_json(200, {
      now = crypto.now(),
      server = {
        workers = req.workers or 0,
        queued = req.queued or 0,
        inflight = req.inflight or 0,
        owner = cfg.owner,
        bot_login = cfg.bot_login,
        review_model = cfg.review_model,
        weak_model = cfg.weak_model,
        reasoning_effort = cfg.review_reasoning_effort,
        has_openrouter = cfg.openrouter_api_key ~= nil and cfg.openrouter_api_key ~= "",
        has_github_app = cfg.github_app_id ~= nil and cfg.github_app_id ~= "",
      },
      counts = {
        memories_active = mem_cnt.n or 0,
        runs_total = run_agg.n or 0,
        tokens_total = run_agg.tokens or 0,
        deliveries_total = deliv_cnt.n or 0,
        locks_active = #locks,
      },
      runs = json.array(runs),
      deliveries = json.array(deliveries),
      locks = json.array(locks),
    })
  end

  if uri == "/api/ui/memories" and method == "GET" then
    local rows = assert(conn:query([[
      SELECT id, scope, topic, visibility, rule, rationale, confidence,
             evidence_count, active, created_at, updated_at
      FROM memories
      ORDER BY active DESC, visibility ASC, scope ASC, confidence DESC, id DESC
    ]]))
    return ok_json(200, { memories = json.array(rows) })
  end

  if uri == "/api/ui/memories/save" and method == "POST" then
    local body, derr = json.decode(req.body or "")
    if not body or type(body) ~= "table" then
      return err_json(400, "invalid JSON: " .. tostring(derr))
    end
    local scope = type(body.scope) == "string" and body.scope:gsub("^%s+", ""):gsub("%s+$", "") or ""
    local topic = type(body.topic) == "string" and body.topic:gsub("^%s+", ""):gsub("%s+$", "") or ""
    local rule = type(body.rule) == "string" and body.rule:gsub("^%s+", ""):gsub("%s+$", "") or ""
    local rationale = type(body.rationale) == "string" and body.rationale:gsub("^%s+", ""):gsub("%s+$", "") or ""
    local visibility = body.visibility == "owner_only" and "owner_only" or "public"
    local confidence = tonumber(body.confidence) or 0.85
    if confidence < 0.0 then
      confidence = 0.0
    end
    if confidence > 1.0 then
      confidence = 1.0
    end

    if scope == "" or topic == "" or rule == "" then
      return err_json(400, "scope, topic, and rule are required")
    end

    local id = tonumber(body.id)
    if id and id > 0 then
      local ch, uerr = conn:execute(
        [[
          UPDATE memories
          SET scope = ?, topic = ?, visibility = ?, rule = ?, rationale = ?,
              confidence = ?, updated_at = unixepoch()
          WHERE id = ?
        ]],
        { scope, topic, visibility, rule, rationale, confidence, math.floor(id) }
      )
      if ch == nil then
        return err_json(400, uerr)
      end
      return ok_json(200, { ok = true, id = math.floor(id) })
    end

    local ch, rowid = schema.upsert_memory(conn, {
      scope = scope,
      topic = topic,
      visibility = visibility,
      rule = rule,
      rationale = rationale,
      confidence = confidence,
    })
    if ch == nil then
      return err_json(400, rowid)
    end
    return ok_json(200, { ok = true, id = rowid })
  end

  if uri == "/api/ui/memories/toggle" and method == "POST" then
    local body, derr = json.decode(req.body or "")
    if not body or type(body) ~= "table" then
      return err_json(400, "invalid JSON: " .. tostring(derr))
    end
    local id = tonumber(body.id)
    if not id or id < 1 then
      return err_json(400, "valid memory id is required")
    end
    local field = body.field
    if field == "active" then
      local ch, uerr = conn:execute(
        "UPDATE memories SET active = CASE WHEN active = 1 THEN 0 ELSE 1 END, updated_at = unixepoch() WHERE id = ?",
        { math.floor(id) }
      )
      if ch == nil then
        return err_json(400, uerr)
      end
    elseif field == "visibility" then
      local ch, uerr = conn:execute(
        "UPDATE memories SET visibility = CASE WHEN visibility = 'public' THEN 'owner_only' ELSE 'public' END, updated_at = unixepoch() WHERE id = ?",
        { math.floor(id) }
      )
      if ch == nil then
        return err_json(400, uerr)
      end
    else
      return err_json(400, "field must be 'active' or 'visibility'")
    end
    return ok_json(200, { ok = true })
  end

  if uri == "/api/ui/locks/release" and method == "POST" then
    local body, derr = json.decode(req.body or "")
    if not body or type(body) ~= "table" then
      return err_json(400, "invalid JSON: " .. tostring(derr))
    end
    if type(body.repo) ~= "string" or type(body.base_branch) ~= "string" then
      return err_json(400, "repo and base_branch are required")
    end
    local ch, uerr =
      conn:execute("DELETE FROM merge_claims WHERE repo = ? AND base_branch = ?", { body.repo, body.base_branch })
    if ch == nil then
      return err_json(400, uerr)
    end
    return ok_json(200, { ok = true, deleted = ch })
  end

  if uri == "/api/ui/review" and method == "POST" then
    local body, derr = json.decode(req.body or "")
    if not body or type(body) ~= "table" then
      return err_json(400, "invalid JSON: " .. tostring(derr))
    end
    local owner, repo, pr_num = parse_pr_spec(body.pr)
    if not owner then
      return err_json(400, "invalid pr format; expected owner/repo#number")
    end
    local job_id = string.format("rev-%d-%d", crypto.now(), sys.monotonic_ms() % 100000)
    local req_payload = {
      owner = owner,
      repo = repo,
      pr_number = pr_num,
      installation_id = tonumber(body.installation_id) or cfg.default_installation_id,
      dry_run = body.dry_run ~= false,
      model = (type(body.model) == "string" and body.model ~= "") and body.model or nil,
      reasoning_effort = (type(body.reasoning_effort) == "string") and body.reasoning_effort or nil,
    }
    local ch, ierr = conn:execute(
      "INSERT INTO ui_jobs (id, kind, status, request_json) VALUES (?, 'review', 'queued', ?)",
      { job_id, json.encode(req_payload) }
    )
    if ch == nil then
      return err_json(500, ierr)
    end
    return ok_json(202, { job_id = job_id, status = "queued" }, job_id)
  end

  if uri == "/api/ui/chat" and method == "POST" then
    local body, derr = json.decode(req.body or "")
    if not body or type(body) ~= "table" then
      return err_json(400, "invalid JSON: " .. tostring(derr))
    end
    local prompt_text = type(body.message) == "string" and body.message:gsub("^%s+", ""):gsub("%s+$", "") or ""
    if prompt_text == "" then
      return err_json(400, "message is required")
    end
    local job_id = string.format("chat-%d-%d", crypto.now(), sys.monotonic_ms() % 100000)
    local req_payload = {
      message = prompt_text,
      history = type(body.history) == "table" and body.history or {},
      is_owner = body.is_owner ~= false,
      model = (type(body.model) == "string" and body.model ~= "") and body.model or nil,
    }
    local ch, ierr = conn:execute(
      "INSERT INTO ui_jobs (id, kind, status, request_json) VALUES (?, 'chat', 'queued', ?)",
      { job_id, json.encode(req_payload) }
    )
    if ch == nil then
      return err_json(500, ierr)
    end
    return ok_json(202, { job_id = job_id, status = "queued" }, job_id)
  end

  if uri == "/api/ui/jobs" and method == "GET" then
    local job_id = parse_query_param(req.query, "id")
    if not job_id or job_id == "" then
      return err_json(400, "missing id query parameter")
    end
    local row, qerr = conn:query_one(
      "SELECT id, kind, status, result_json, error, created_at, updated_at FROM ui_jobs WHERE id = ?",
      { job_id }
    )
    if qerr then
      return err_json(500, qerr)
    end
    if not row then
      return err_json(404, "job not found")
    end
    local decoded_result = nil
    if row.result_json and row.result_json ~= "" then
      decoded_result = json.decode(row.result_json)
    end
    return ok_json(200, {
      id = row.id,
      kind = row.kind,
      status = row.status,
      result = decoded_result,
      error = row.error,
      created_at = row.created_at,
      updated_at = row.updated_at,
    })
  end

  return err_json(404, "unknown UI API route")
end

-- Worker-side execution of an enqueued UI job (review or chat).
function M.run_job(job_id)
  local cfg = assert(config.load())
  local conn <close> = assert(open_db(cfg))

  local row = assert(conn:query_one("SELECT id, kind, status, request_json FROM ui_jobs WHERE id = ?", { job_id }))
  if not row or row.status ~= "queued" then
    return
  end

  conn:execute("UPDATE ui_jobs SET status = 'running', updated_at = unixepoch() WHERE id = ?", { job_id })

  local req = assert(json.decode(row.request_json))
  local ok, result_or_err = pcall(function()
    if row.kind == "review" then
      local res, rerr = review_agent.run({
        cfg = cfg,
        db_conn = conn,
        owner = req.owner,
        repo = req.repo,
        pr_number = req.pr_number,
        installation_id = req.installation_id,
        dry_run = req.dry_run ~= false,
        model = req.model,
        reasoning_effort = req.reasoning_effort,
      })
      if not res then
        error(rerr or "review failed", 0)
      end
      local is_clean_approve = (res.review.verdict == "approve") and (#(res.review.comments or {}) == 0)
      return {
        verdict = res.review.verdict,
        summary = res.review.summary,
        comments = json.array(res.review.comments or {}),
        rendered_comment = is_clean_approve and res.github_review_body or res.rendered_comment,
        github_review_body = res.github_review_body,
        model = res.model,
        turns = res.turns,
        usage = res.usage,
        memories_used = res.memories_used,
        dry_run = res.dry_run,
        published_comment_id = res.published_comment_id,
      }
    elseif row.kind == "chat" then
      local is_owner = req.is_owner ~= false
      local memories = assert(schema.load_memories(conn, { is_owner = is_owner, limit = 50 }))
      local sys_prompt = prompts.build_chat_system_prompt({
        is_owner = is_owner,
        memories = memories,
      })

      local messages = { { role = "system", content = sys_prompt } }
      for i = 1, math.min(#(req.history or {}), 12) do
        local h = req.history[i]
        if type(h) == "table" and (h.role == "user" or h.role == "assistant") and type(h.content) == "string" then
          messages[#messages + 1] = { role = h.role, content = h.content }
        end
      end
      messages[#messages + 1] = { role = "user", content = req.message }

      local client = llm.new(cfg)
      local model = req.model or cfg.weak_model
      local chat_res, cerr = client:chat({
        model = model,
        messages = messages,
        max_tokens = 2048,
      })
      if not chat_res then
        error(cerr or "chat failed", 0)
      end
      return {
        reply = chat_res.content,
        model = chat_res.model,
        usage = chat_res.usage,
        memories_used = #memories,
        is_owner = is_owner,
      }
    end
    error("unsupported job kind: " .. tostring(row.kind), 0)
  end)

  if ok then
    conn:execute(
      "UPDATE ui_jobs SET status = 'done', result_json = ?, updated_at = unixepoch() WHERE id = ?",
      { json.encode(result_or_err), job_id }
    )
  else
    conn:execute(
      "UPDATE ui_jobs SET status = 'failed', error = ?, updated_at = unixepoch() WHERE id = ?",
      { tostring(result_or_err), job_id }
    )
  end
end

return M
