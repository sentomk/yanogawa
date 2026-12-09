-- GitHub webhook dispatcher entrypoint invoked by C worker threads.
-- Performs SQLite delivery deduplication and dispatches events to handlers.

local config = require("config")
local schema = require("db.schema")

local M = {}

local function extract_repo_and_pr(payload)
  local repo = (payload.repository and payload.repository.full_name) or "unknown"
  local pr_number = nil
  if payload.pull_request and payload.pull_request.number then
    pr_number = tonumber(payload.pull_request.number)
  elseif payload.issue and payload.issue.pull_request and payload.issue.number then
    pr_number = tonumber(payload.issue.number)
  elseif payload.check_suite and payload.check_suite.pull_requests and payload.check_suite.pull_requests[1] then
    pr_number = tonumber(payload.check_suite.pull_requests[1].number)
  elseif payload.workflow_run and payload.workflow_run.pull_requests and payload.workflow_run.pull_requests[1] then
    pr_number = tonumber(payload.workflow_run.pull_requests[1].number)
  end
  return repo, pr_number
end

function M.dispatch(ctx)
  local event = ctx.event
  if event == "ping" then
    sys.log("INFO", string.format("webhook ping accepted (repo=%s delivery=%s)", ctx.repo, ctx.delivery_id))
    return true
  end

  sys.log("INFO", string.format(
    "webhook event=%s action=%s repo=%s pr=%s delivery=%s (no handler yet)",
    tostring(event),
    tostring(ctx.payload.action or ""),
    tostring(ctx.repo),
    tostring(ctx.pr_number or "-"),
    tostring(ctx.delivery_id)
  ))
  return true
end

function M.handle(job)
  assert(type(job) == "table", "webhook job must be a table")
  local event = tostring(job.event or "")
  local delivery_id = tostring(job.delivery_id or "")
  local raw_body = tostring(job.body or "")

  local payload, dec_err = json.decode(raw_body)
  if not payload or type(payload) ~= "table" then
    error("invalid webhook JSON payload: " .. tostring(dec_err))
  end

  local cfg = assert(config.load())
  local conn <close> = assert(db.open(cfg.db_path))
  assert(schema.migrate(conn))

  local repo, pr_number = extract_repo_and_pr(payload)
  local claimed, claim_err = schema.claim_delivery(conn, delivery_id, event, repo, pr_number)
  if claim_err then
    error("delivery dedup failed: " .. tostring(claim_err))
  end
  if not claimed then
    sys.log("INFO", string.format("skipping duplicate delivery=%s event=%s", delivery_id, event))
    return
  end

  local ok, run_err = pcall(M.dispatch, {
    cfg = cfg,
    conn = conn,
    event = event,
    delivery_id = delivery_id,
    repo = repo,
    pr_number = pr_number,
    payload = payload,
  })

  if ok then
    conn:execute(
      "UPDATE deliveries SET status = 'done', finished_at = unixepoch() WHERE delivery_id = ?",
      { delivery_id }
    )
  else
    conn:execute(
      "UPDATE deliveries SET status = 'failed', finished_at = unixepoch() WHERE delivery_id = ?",
      { delivery_id }
    )
    error(run_err)
  end
end

return M
