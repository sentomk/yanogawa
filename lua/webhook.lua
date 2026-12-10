-- GitHub webhook dispatcher entrypoint invoked by C worker threads.
-- Implements full parity with the previous VPS Yanogawa deployment:
-- - SQLite delivery deduplication and per-(repo, pr, head_sha, kind) run dedup
-- - issue_comment: /review and /ci_feedback commands
-- - check_suite / workflow_run: base-branch auto-merge retry, CI-pass auto /review,
--   and CI-fail auto /ci_feedback (only once no pending checks remain)
-- - pull_request_review (approved) & pull_request_review_thread (resolved):
--   immediate auto-merge re-evaluation
-- - pull_request (closed): release merge locks + owner post-merge memory distillation

local ci_feedback = require("agent.ci_feedback")
local config = require("config")
local gates = require("gates")
local github = require("github")
local memory_agent = require("agent.memory")
local review_agent = require("agent.review")
local schema = require("db.schema")

local M = {}

local function split_repo(full_name)
  if type(full_name) ~= "string" then
    return nil, nil
  end
  return full_name:match("^([^/]+)/([^/]+)$")
end

local function is_bot_sender(payload, cfg)
  local sender = payload.sender
  if type(sender) ~= "table" then
    return false
  end
  if sender.type == "Bot" then
    return true
  end
  local login = tostring(sender.login or ""):lower()
  local bot_login = tostring(cfg.bot_login or "yanogawa[bot]"):lower()
  return login == bot_login or login:sub(-5) == "[bot]"
end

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

-- Check whether an automated run already exists (running or completed) for this
-- exact (repo, pr_number, head_sha, kind) so concurrent webhooks never duplicate.
local function has_existing_run(conn, repo_full, pr_number, head_sha, kind)
  local row = conn:query_one(
    [[
      SELECT id, status FROM pr_runs
      WHERE repo = ? AND pr_number = ? AND head_sha = ? AND kind = ?
        AND status IN ('running', 'completed')
      LIMIT 1
    ]],
    { repo_full, pr_number, head_sha, kind }
  )
  return row ~= nil
end

local function parse_comment_command(body)
  if type(body) ~= "string" then
    return nil
  end
  for raw_line in (body .. "\n"):gmatch("([^\r\n]*)\r?\n") do
    local line = raw_line:gsub("^%s+", ""):gsub("%s+$", "")
    local cmd = line:match("^/([%w_%-]+)")
    if cmd == "review" or cmd == "ci_feedback" then
      return cmd
    end
  end
  return nil
end

local function is_authorized_commenter(payload, cfg)
  local sender = tostring((payload.sender and payload.sender.login) or ""):lower()
  if sender ~= "" and sender == tostring(cfg.owner or ""):lower() then
    return true
  end
  local assoc = tostring((payload.comment and payload.comment.author_association) or ""):upper()
  return assoc == "OWNER" or assoc == "MEMBER" or assoc == "COLLABORATOR"
end

local function handle_issue_comment(ctx)
  local payload = ctx.payload
  if payload.action ~= "created" then
    return true
  end
  if is_bot_sender(payload, ctx.cfg) then
    return true
  end
  if not (payload.issue and payload.issue.pull_request) then
    return true
  end
  local cmd = parse_comment_command(payload.comment and payload.comment.body)
  if not cmd then
    return true
  end
  if not is_authorized_commenter(payload, ctx.cfg) then
    sys.log(
      "INFO",
      string.format("ignoring /%s from unauthorized user on %s#%s", cmd, ctx.repo, tostring(ctx.pr_number))
    )
    return true
  end

  local owner, repo = split_repo(ctx.repo)
  if not owner or not ctx.pr_number then
    return true
  end

  if cmd == "review" then
    local res, err = review_agent.run({
      cfg = ctx.cfg,
      db_conn = ctx.conn,
      github_client = ctx.gh,
      owner = owner,
      repo = repo,
      pr_number = ctx.pr_number,
      installation_id = ctx.installation_id,
      dry_run = false,
    })
    if not res then
      error("manual /review failed: " .. tostring(err))
    end
    if res.review and res.review.verdict == "approve" then
      gates.try_auto_merge({
        cfg = ctx.cfg,
        gh = ctx.gh,
        conn = ctx.conn,
        owner = owner,
        repo = repo,
        pr_number = ctx.pr_number,
        installation_id = ctx.installation_id,
      })
    end
  elseif cmd == "ci_feedback" then
    local res, err = ci_feedback.run({
      cfg = ctx.cfg,
      gh = ctx.gh,
      conn = ctx.conn,
      owner = owner,
      repo = repo,
      pr_number = ctx.pr_number,
      installation_id = ctx.installation_id,
    })
    if not res then
      sys.log("INFO", "manual /ci_feedback skipped/failed: " .. tostring(err))
    end
  end
  return true
end

local function handle_ci_completed(ctx)
  local payload = ctx.payload
  if payload.action ~= "completed" then
    return true
  end

  local ci_obj = payload.check_suite or payload.workflow_run
  if type(ci_obj) ~= "table" then
    return true
  end

  local owner, repo = split_repo(ctx.repo)
  if not owner then
    return true
  end

  local head_sha = ci_obj.head_sha
  local head_branch = ci_obj.head_branch
  local default_branch = payload.repository and payload.repository.default_branch

  -- 1. If base branch CI completed cleanly, retry queued PR auto-merges.
  if head_branch and default_branch and head_branch == default_branch then
    local concl = tostring(ci_obj.conclusion or ""):lower()
    if concl == "success" or concl == "neutral" or concl == "skipped" then
      gates.retry_base_merges({
        cfg = ctx.cfg,
        gh = ctx.gh,
        conn = ctx.conn,
        owner = owner,
        repo = repo,
        base_branch = head_branch,
        installation_id = ctx.installation_id,
      })
    end
  end

  if not head_sha or head_sha == "" then
    return true
  end

  -- 2. Find open PRs matching head_sha (webhook pull_requests array may be empty for fork/workflow_run).
  local candidate_nums = {}
  local seen = {}
  for _, p in ipairs(ci_obj.pull_requests or {}) do
    if type(p) == "table" and p.number and not seen[p.number] then
      seen[p.number] = true
      candidate_nums[#candidate_nums + 1] = tonumber(p.number)
    end
  end
  if #candidate_nums == 0 then
    local open_prs = ctx.gh:list_open_prs(owner, repo, ctx.installation_id, { per_page = 30 }) or {}
    for _, p in ipairs(open_prs) do
      if p.head and p.head.sha == head_sha and not seen[p.number] then
        seen[p.number] = true
        candidate_nums[#candidate_nums + 1] = tonumber(p.number)
      end
    end
  end

  for _, pr_num in ipairs(candidate_nums) do
    local pr, perr = ctx.gh:get_pr(owner, repo, pr_num, ctx.installation_id)
    if pr and pr.state == "open" then
      local cur_sha = pr.head and pr.head.sha
      if cur_sha == head_sha and (pr.draft ~= true or ctx.cfg.feedback_on_draft_pr) then
        local base_branch = pr.base and pr.base.ref
        local req_checks = base_branch
            and gates.get_required_checks(ctx.gh, owner, repo, base_branch, ctx.installation_id)
          or nil
        local ci, ci_err = gates.evaluate_ci(ctx.gh, owner, repo, head_sha, {
          cfg = ctx.cfg,
          installation_id = ctx.installation_id,
          required_checks = req_checks,
        })
        if ci then
          if ci.status == "passed" and ctx.cfg.auto_review_on_ci_pass then
            if not has_existing_run(ctx.conn, ctx.repo, pr_num, head_sha, "review") then
              sys.log(
                "INFO",
                string.format("CI passed -> running auto /review on %s#%d@%s", ctx.repo, pr_num, head_sha:sub(1, 8))
              )
              local res, rerr = review_agent.run({
                cfg = ctx.cfg,
                db_conn = ctx.conn,
                github_client = ctx.gh,
                owner = owner,
                repo = repo,
                pr_number = pr_num,
                pr = pr,
                installation_id = ctx.installation_id,
                dry_run = false,
              })
              if not res then
                sys.log("ERROR", string.format("auto /review failed on %s#%d: %s", ctx.repo, pr_num, tostring(rerr)))
              elseif res.review and res.review.verdict == "approve" then
                gates.try_auto_merge({
                  cfg = ctx.cfg,
                  gh = ctx.gh,
                  conn = ctx.conn,
                  owner = owner,
                  repo = repo,
                  pr_number = pr_num,
                  pr = pr,
                  installation_id = ctx.installation_id,
                })
              end
            else
              -- Already reviewed on this SHA; still retry auto-merge in case CI just turned green.
              gates.try_auto_merge({
                cfg = ctx.cfg,
                gh = ctx.gh,
                conn = ctx.conn,
                owner = owner,
                repo = repo,
                pr_number = pr_num,
                pr = pr,
                installation_id = ctx.installation_id,
              })
            end
          elseif ci.status == "failed" and not ci.has_pending and ctx.cfg.auto_ci_feedback_on_fail then
            if not has_existing_run(ctx.conn, ctx.repo, pr_num, head_sha, "ci_feedback") then
              sys.log(
                "INFO",
                string.format(
                  "CI failed -> running auto /ci_feedback on %s#%d@%s",
                  ctx.repo,
                  pr_num,
                  head_sha:sub(1, 8)
                )
              )
              local _, ferr = ci_feedback.run({
                cfg = ctx.cfg,
                gh = ctx.gh,
                conn = ctx.conn,
                owner = owner,
                repo = repo,
                pr_number = pr_num,
                pr = pr,
                failed_runs = ci.failed_runs,
                installation_id = ctx.installation_id,
              })
              if ferr then
                sys.log(
                  "ERROR",
                  string.format("auto /ci_feedback failed on %s#%d: %s", ctx.repo, pr_num, tostring(ferr))
                )
              end
            end
          end
        else
          sys.log("WARN", "CI evaluation error: " .. tostring(ci_err))
        end
      end
    elseif perr then
      sys.log("WARN", string.format("failed fetching %s#%d: %s", ctx.repo, pr_num, tostring(perr)))
    end
  end
  return true
end

local function handle_review_or_thread(ctx)
  local payload = ctx.payload
  if is_bot_sender(payload, ctx.cfg) then
    return true
  end
  if ctx.event == "pull_request_review" then
    local state = tostring((payload.review and payload.review.state) or ""):lower()
    if payload.action ~= "submitted" or state ~= "approved" then
      return true
    end
  elseif ctx.event == "pull_request_review_thread" then
    if payload.action ~= "resolved" then
      return true
    end
  end

  local owner, repo = split_repo(ctx.repo)
  if not owner or not ctx.pr_number then
    return true
  end

  local ok, reason = gates.try_auto_merge({
    cfg = ctx.cfg,
    gh = ctx.gh,
    conn = ctx.conn,
    owner = owner,
    repo = repo,
    pr_number = ctx.pr_number,
    installation_id = ctx.installation_id,
  })
  sys.log(
    "INFO",
    string.format(
      "auto-merge recheck after %s on %s#%d: merged=%s (%s)",
      ctx.event,
      ctx.repo,
      ctx.pr_number,
      tostring(ok),
      tostring(reason)
    )
  )
  return true
end

local function handle_pull_request(ctx)
  local payload = ctx.payload
  if payload.action ~= "closed" then
    return true
  end

  local pr = payload.pull_request
  local owner, repo = split_repo(ctx.repo)
  if not pr or not owner then
    return true
  end

  local base_branch = pr.base and pr.base.ref
  if base_branch and pr.number then
    -- If closed without merging, release any lock held by this PR immediately.
    if pr.merged ~= true then
      schema.release_merge_base(ctx.conn, ctx.repo, base_branch, pr.number)
    end
  end

  if pr.merged == true and ctx.cfg.auto_distill_memories then
    local res, derr = memory_agent.distill_from_pr({
      cfg = ctx.cfg,
      gh = ctx.gh,
      conn = ctx.conn,
      owner = owner,
      repo = repo,
      pr = pr,
      installation_id = ctx.installation_id,
    })
    if res then
      if (res.stored or 0) > 0 then
        sys.log(
          "INFO",
          string.format(
            "distilled %d memory rule(s) from merged %s#%d (parsed=%d rejected=%d)",
            res.stored,
            ctx.repo,
            pr.number,
            res.parsed or 0,
            res.rejected or 0
          )
        )
      elseif res.skipped then
        sys.log(
          "INFO",
          string.format("memory distillation skipped for %s#%d: %s", ctx.repo, pr.number, tostring(res.skipped))
        )
      else
        sys.log(
          "INFO",
          string.format(
            "memory distillation stored 0 rules for %s#%d (parsed=%d rejected=%d)",
            ctx.repo,
            pr.number,
            res.parsed or 0,
            res.rejected or 0
          )
        )
      end
    elseif derr then
      sys.log("WARN", "memory distillation failed: " .. tostring(derr))
    end
  end
  return true
end

function M.dispatch(ctx)
  local event = ctx.event
  if event == "ping" then
    sys.log("INFO", string.format("webhook ping accepted (repo=%s delivery=%s)", ctx.repo, ctx.delivery_id))
    return true
  end
  if event == "issue_comment" then
    return handle_issue_comment(ctx)
  end
  if event == "check_suite" or event == "workflow_run" then
    return handle_ci_completed(ctx)
  end
  if event == "pull_request_review" or event == "pull_request_review_thread" then
    return handle_review_or_thread(ctx)
  end
  if event == "pull_request" then
    return handle_pull_request(ctx)
  end

  sys.log("INFO", string.format("ignored webhook event=%s delivery=%s", tostring(event), tostring(ctx.delivery_id)))
  return true
end

function M.handle(job)
  assert(type(job) == "table", "webhook job must be a table")
  local event = tostring(job.event or "")
  local delivery_id = tostring(job.delivery_id or "")
  local raw_body = tostring(job.body or "")

  if event == "__ui_job" then
    local ui_api = require("ui_api")
    return ui_api.run_job(delivery_id)
  end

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

  local installation_id = (payload.installation and tonumber(payload.installation.id)) or cfg.default_installation_id
  local gh = github.new(cfg)

  local ok, run_err = pcall(M.dispatch, {
    cfg = cfg,
    conn = conn,
    gh = gh,
    event = event,
    delivery_id = delivery_id,
    repo = repo,
    pr_number = pr_number,
    installation_id = installation_id,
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
