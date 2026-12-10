-- CI check gates, dual-gate approval verification, own-thread auto-resolution,
-- base-branch serialized auto-merge, and Ruleset-safe branch deletion.

local schema = require("db.schema")

local M = {}

local PASS_CONCLUSIONS = {
  success = true,
  neutral = true,
  skipped = true,
}

local FAIL_CONCLUSIONS = {
  failure = true,
  timed_out = true,
  cancelled = true,
  action_required = true,
  stale = true,
  startup_failure = true,
}

local function normalize_login(login)
  local s = tostring(login or ""):lower()
  s = s:gsub("%[bot%]$", "")
  return s
end

local function is_own_bot_login(login, cfg)
  local norm = normalize_login(login)
  if norm == "" then
    return false
  end
  local bot_norm = normalize_login(cfg and cfg.bot_login or "yanogawa[bot]")
  return norm == bot_norm or norm == "yanogawa"
end

local function is_own_check_run(run, cfg)
  local name = tostring(run.name or ""):lower()
  local app_slug = tostring((run.app and run.app.slug) or ""):lower()
  local bot_norm = normalize_login(cfg and cfg.bot_login or "yanogawa[bot]")
  if app_slug ~= "" and (app_slug == bot_norm or app_slug == "yanogawa") then
    return true
  end
  if name:find("yanogawa", 1, true) or name:find("pr-agent", 1, true) then
    return true
  end
  return false
end

-- Collect required status check names from both classic branch protection and
-- GitHub Repository Rulesets. Returns a map { [check_name] = true } or nil if none.
function M.get_required_checks(gh, owner, repo, base_branch, installation_id)
  local required = {}
  local count = 0

  local prot = gh:get_branch_protection(owner, repo, base_branch, installation_id)
  if type(prot) == "table" and type(prot.required_status_checks) == "table" then
    local rsc = prot.required_status_checks
    for _, ctx in ipairs(rsc.contexts or {}) do
      if type(ctx) == "string" and ctx ~= "" and not required[ctx] then
        required[ctx] = true
        count = count + 1
      end
    end
    for _, chk in ipairs(rsc.checks or {}) do
      if type(chk) == "table" and type(chk.context) == "string" and chk.context ~= "" and not required[chk.context] then
        required[chk.context] = true
        count = count + 1
      end
    end
  end

  local rules = gh:get_branch_rules(owner, repo, base_branch, installation_id)
  for _, rule in ipairs(rules or {}) do
    if type(rule) == "table" and rule.type == "required_status_checks" and type(rule.parameters) == "table" then
      for _, chk in ipairs(rule.parameters.required_status_checks or {}) do
        if
          type(chk) == "table"
          and type(chk.context) == "string"
          and chk.context ~= ""
          and not required[chk.context]
        then
          required[chk.context] = true
          count = count + 1
        end
      end
    end
  end

  if count == 0 then
    return nil
  end
  return required
end

-- Evaluate CI check runs and commit statuses on a SHA.
-- When opts.required_checks is provided (and opts.require_all is not true),
-- only required check names determine pass/fail/pending.
function M.evaluate_ci(gh, owner, repo, sha, opts)
  opts = opts or {}
  local cfg = opts.cfg
  local installation_id = opts.installation_id

  local runs, rerr = gh:list_check_runs(owner, repo, sha, installation_id)
  if not runs then
    return nil, rerr
  end
  local combined = gh:get_combined_status(owner, repo, sha, installation_id)
  local statuses = (type(combined) == "table" and type(combined.statuses) == "table") and combined.statuses or {}

  -- Keep latest check run per check name (higher id wins on reruns).
  local latest_by_name = {}
  for _, run in ipairs(runs) do
    if not is_own_check_run(run, cfg) then
      local name = tostring(run.name or "")
      if name ~= "" then
        local prev = latest_by_name[name]
        if not prev or (tonumber(run.id) or 0) > (tonumber(prev.id) or 0) then
          latest_by_name[name] = run
        end
      end
    end
  end

  -- Map commit statuses by context name.
  local status_by_ctx = {}
  for _, st in ipairs(statuses) do
    if type(st) == "table" and type(st.context) == "string" and st.context ~= "" then
      status_by_ctx[st.context] = st
    end
  end

  local req_set = (not opts.require_all) and opts.required_checks or nil
  local total = 0
  local has_pending = false
  local has_failed = false
  local failed_runs = {}

  local function inspect_entry(name, run, st)
    total = total + 1
    if run then
      local rstatus = tostring(run.status or ""):lower()
      local concl = tostring(run.conclusion or ""):lower()
      if rstatus ~= "completed" then
        has_pending = true
      elseif FAIL_CONCLUSIONS[concl] then
        has_failed = true
        failed_runs[#failed_runs + 1] = run
      elseif not PASS_CONCLUSIONS[concl] then
        has_pending = true
      end
    elseif st then
      local s = tostring(st.state or ""):lower()
      if s == "pending" then
        has_pending = true
      elseif s == "failure" or s == "error" then
        has_failed = true
        failed_runs[#failed_runs + 1] = {
          id = nil,
          name = name,
          conclusion = s,
          html_url = st.target_url,
          output = { title = st.description or "", summary = "" },
        }
      end
    else
      -- Required check has not reported yet.
      has_pending = true
    end
  end

  if req_set then
    for req_name in pairs(req_set) do
      inspect_entry(req_name, latest_by_name[req_name], status_by_ctx[req_name])
    end
    -- Also capture any other failed runs on the same SHA so CI feedback can
    -- inspect leaf jobs behind an aggregator check (such as "PR Gate").
    if has_failed then
      local seen_ids = {}
      for _, fr in ipairs(failed_runs) do
        if fr.id then
          seen_ids[fr.id] = true
        end
      end
      for _, run in pairs(latest_by_name) do
        local concl = tostring(run.conclusion or ""):lower()
        if tostring(run.status or ""):lower() == "completed" and FAIL_CONCLUSIONS[concl] then
          if not run.id or not seen_ids[run.id] then
            failed_runs[#failed_runs + 1] = run
            if run.id then
              seen_ids[run.id] = true
            end
          end
        end
      end
    end
  else
    for name, run in pairs(latest_by_name) do
      inspect_entry(name, run, nil)
    end
    for ctx, st in pairs(status_by_ctx) do
      if not latest_by_name[ctx] then
        inspect_entry(ctx, nil, st)
      end
    end
  end

  local overall = "none"
  if total == 0 then
    overall = "none"
  elseif has_failed then
    overall = "failed"
  elseif has_pending then
    overall = "pending"
  else
    overall = "passed"
  end

  return {
    status = overall,
    has_pending = has_pending,
    total = total,
    failed_runs = failed_runs,
  }
end

-- Check dual-gate approval requirements:
-- - Owner PRs: Yanogawa must approve and no reviewer may have CHANGES_REQUESTED.
-- - External PRs: both Yanogawa and owner must approve and no CHANGES_REQUESTED.
function M.check_approvals(gh, owner, repo, pr, cfg, installation_id)
  local reviews, err = gh:list_pr_reviews(owner, repo, pr.number, installation_id)
  if not reviews then
    return nil, err
  end

  local latest_state = {}
  for _, rev in ipairs(reviews) do
    local st = tostring(rev.state or ""):upper()
    local login = normalize_login(rev.user and rev.user.login)
    if login ~= "" and (st == "APPROVED" or st == "CHANGES_REQUESTED" or st == "DISMISSED") then
      latest_state[login] = st
    end
  end

  local bot_approved = false
  local owner_approved = false
  local owner_norm = normalize_login(cfg.owner or "sentomk")

  for login, st in pairs(latest_state) do
    if st == "CHANGES_REQUESTED" then
      return {
        ok = false,
        reason = "changes requested by " .. login,
        yanogawa_approved = bot_approved,
        owner_approved = owner_approved,
      }
    end
    if st == "APPROVED" then
      if is_own_bot_login(login, cfg) then
        bot_approved = true
      end
      if login == owner_norm then
        owner_approved = true
      end
    end
  end

  local author_norm = normalize_login(pr.user and pr.user.login)
  local is_owner_pr = (author_norm == owner_norm)

  if not bot_approved then
    return {
      ok = false,
      reason = "waiting for Yanogawa approval",
      yanogawa_approved = false,
      owner_approved = owner_approved,
    }
  end
  if not is_owner_pr and not owner_approved then
    return {
      ok = false,
      reason = "external PR waiting for owner (" .. owner_norm .. ") approval",
      yanogawa_approved = true,
      owner_approved = false,
    }
  end

  return {
    ok = true,
    reason = "approvals satisfied",
    yanogawa_approved = bot_approved,
    owner_approved = owner_approved,
  }
end

-- Resolve unresolved review threads opened by Yanogawa itself (never touches human threads).
function M.resolve_own_threads(gh, owner, repo, pr_number, cfg, installation_id)
  local threads, err = gh:list_review_threads(owner, repo, pr_number, installation_id)
  if not threads then
    sys.log("WARN", "failed to list review threads: " .. tostring(err))
    return 0
  end

  local resolved = 0
  for _, th in ipairs(threads) do
    if th.isResolved == false and th.id then
      local first_comment = th.comments and th.comments.nodes and th.comments.nodes[1]
      local author = first_comment and first_comment.author and first_comment.author.login
      if is_own_bot_login(author, cfg) then
        local ok, rerr = gh:resolve_review_thread(th.id, installation_id)
        if ok then
          resolved = resolved + 1
        else
          sys.log("WARN", "failed to resolve thread " .. tostring(th.id) .. ": " .. tostring(rerr))
        end
      end
    end
  end
  return resolved
end

-- Fail-safe protection check before deleting a merged PR head branch.
function M.is_branch_protected(gh, owner, repo, branch, default_branch, installation_id)
  if not branch or branch == "" then
    return true
  end
  if default_branch and branch == default_branch then
    return true
  end

  local binfo, berr = gh:get_branch(owner, repo, branch, installation_id)
  if not binfo then
    sys.log("WARN", "branch protection lookup failed (fail-safe skip delete): " .. tostring(berr))
    return true
  end
  if binfo.protected == true then
    return true
  end

  local rules, rerr = gh:get_branch_rules(owner, repo, branch, installation_id)
  if not rules then
    sys.log("WARN", "branch rules lookup failed (fail-safe skip delete): " .. tostring(rerr))
    return true
  end
  for _, rule in ipairs(rules) do
    local t = type(rule) == "table" and rule.type or ""
    if t == "deletion" or t == "non_fast_forward" or t == "pull_request" then
      return true
    end
  end
  return false
end

-- Attempt to auto-merge a PR when all gates pass.
function M.try_auto_merge(opts)
  local cfg = opts.cfg
  local gh = opts.gh
  local conn = opts.conn
  local owner = opts.owner
  local repo = opts.repo
  local pr_number = opts.pr_number
  local installation_id = opts.installation_id

  if not cfg.auto_merge_enabled then
    return false, "auto_merge disabled"
  end

  local pr = opts.pr
  if not pr then
    local fetched, perr = gh:get_pr(owner, repo, pr_number, installation_id)
    if not fetched then
      return false, perr
    end
    pr = fetched
  end

  if pr.state ~= "open" or pr.draft == true or pr.merged == true then
    return false, "PR is not open/mergeable"
  end

  local head_sha = pr.head and pr.head.sha
  local base_branch = pr.base and pr.base.ref
  if not head_sha or not base_branch then
    return false, "PR missing head SHA or base branch"
  end

  -- 1. Check approvals (owner vs external dual-gate).
  local appr, aerr = M.check_approvals(gh, owner, repo, pr, cfg, installation_id)
  if not appr then
    return false, aerr
  end
  if not appr.ok then
    return false, appr.reason
  end

  -- 2. Check PR head CI.
  local req_checks = M.get_required_checks(gh, owner, repo, base_branch, installation_id)
  local head_ci, ci_err = M.evaluate_ci(gh, owner, repo, head_sha, {
    cfg = cfg,
    installation_id = installation_id,
    required_checks = req_checks,
  })
  if not head_ci then
    return false, ci_err
  end
  if head_ci.status ~= "passed" then
    return false, "head CI status is " .. tostring(head_ci.status)
  end

  -- 3. Base-branch CI serialization gate.
  local repo_full = owner .. "/" .. repo
  local claimed_base = false
  if cfg.auto_merge_require_base_ci then
    local base_info, berr = gh:get_branch(owner, repo, base_branch, installation_id)
    if not base_info or not (base_info.commit and base_info.commit.sha) then
      return false, "failed to read base branch tip: " .. tostring(berr)
    end
    local base_sha = base_info.commit.sha
    local base_ci, bci_err = M.evaluate_ci(gh, owner, repo, base_sha, {
      cfg = cfg,
      installation_id = installation_id,
      require_all = true,
    })
    if not base_ci then
      return false, bci_err
    end
    if base_ci.status ~= "passed" and base_ci.status ~= "none" then
      return false, "base branch CI status is " .. tostring(base_ci.status)
    end

    if conn then
      local ok_claim, cerr = schema.claim_merge_base(conn, repo_full, base_branch, pr.number, head_sha, 900)
      if cerr then
        return false, "merge claim error: " .. tostring(cerr)
      end
      if not ok_claim then
        return false, "base branch '" .. base_branch .. "' already claimed by another PR"
      end
      claimed_base = true
    end
  end

  -- 4. Auto-resolve Yanogawa's own earlier review threads before merging.
  local resolved = M.resolve_own_threads(gh, owner, repo, pr.number, cfg, installation_id)
  if resolved > 0 then
    sys.log(
      "INFO",
      string.format("auto-resolved %d Yanogawa review thread(s) on %s#%d", resolved, repo_full, pr.number)
    )
  end

  -- 5. Merge with expected head SHA safety guard.
  local merge_res, merr, mstatus = gh:merge_pr(owner, repo, pr.number, head_sha, cfg.auto_merge_method, installation_id)
  if not merge_res then
    if claimed_base and conn then
      schema.release_merge_base(conn, repo_full, base_branch, pr.number)
    end
    sys.log(
      "WARN",
      string.format(
        "auto-merge rejected for %s#%d (HTTP %s): %s",
        repo_full,
        pr.number,
        tostring(mstatus or "?"),
        tostring(merr)
      )
    )
    return false, merr
  end

  sys.log("INFO", string.format("auto-merged %s#%d (%s)", repo_full, pr.number, head_sha:sub(1, 8)))

  -- 6. Safely delete same-repo head branch if unprotected.
  if cfg.auto_delete_branch then
    local head_repo = pr.head and pr.head.repo and pr.head.repo.full_name
    local head_ref = pr.head and pr.head.ref
    local default_branch = pr.base and pr.base.repo and pr.base.repo.default_branch
    if head_repo and head_repo:lower() == repo_full:lower() and head_ref and head_ref ~= base_branch then
      if not M.is_branch_protected(gh, owner, repo, head_ref, default_branch, installation_id) then
        local del_ok, del_err = gh:delete_branch(owner, repo, head_ref, installation_id)
        if del_ok ~= nil then
          sys.log("INFO", string.format("deleted merged branch %s:%s", repo_full, head_ref))
        else
          sys.log("WARN", string.format("failed to delete branch %s:%s: %s", repo_full, head_ref, tostring(del_err)))
        end
      end
    end
  end

  return true, "merged"
end

-- Retry auto-merge for open PRs targeting a base branch whose CI just completed.
function M.retry_base_merges(opts)
  local cfg = opts.cfg
  local gh = opts.gh
  local conn = opts.conn
  local owner = opts.owner
  local repo = opts.repo
  local base_branch = opts.base_branch
  local installation_id = opts.installation_id

  if not cfg.auto_merge_enabled or not base_branch or base_branch == "" then
    return 0
  end

  -- Clear any existing base-branch lock now that the base tip finished CI.
  if conn then
    conn:execute("DELETE FROM merge_claims WHERE repo = ? AND base_branch = ?", {
      owner .. "/" .. repo,
      base_branch,
    })
  end

  local prs, err = gh:list_open_prs(owner, repo, installation_id, { base = base_branch, per_page = 20 })
  if not prs then
    sys.log("WARN", "retry_base_merges failed listing PRs: " .. tostring(err))
    return 0
  end

  local merged_count = 0
  for _, pr in ipairs(prs) do
    if pr.state == "open" and pr.draft ~= true then
      local ok, reason = M.try_auto_merge({
        cfg = cfg,
        gh = gh,
        conn = conn,
        owner = owner,
        repo = repo,
        pr_number = pr.number,
        pr = pr,
        installation_id = installation_id,
      })
      if ok then
        merged_count = merged_count + 1
        -- Serialize one merge at a time when base CI gate is active.
        if cfg.auto_merge_require_base_ci then
          break
        end
      else
        sys.log("INFO", string.format("base CI retry skipped %s/%s#%d: %s", owner, repo, pr.number, tostring(reason)))
      end
    end
  end
  return merged_count
end

return M
