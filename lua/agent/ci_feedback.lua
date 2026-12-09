-- Weak-model CI failure diagnosis agent for Yanogawa.
-- Collects tail-capped logs from failed GitHub Actions jobs on the PR head,
-- diagnoses the root cause with Haiku, and posts a persistent PR comment.

local gates = require("gates")
local github = require("github")
local llm = require("llm")

local M = {}

M.CI_FEEDBACK_MARKER = "<!-- yanogawa:ci-feedback -->"

local function build_system_prompt(is_owner)
  local tone = is_owner
    and "Keep the technical diagnosis plain and direct, with a light (~30%) natural Yanogawa edge: dry, observant, varied phrasing that reacts to the actual failure instead of reusing catchphrases (at most one kaomoji only if it fits)."
    or "Keep tone polite, constructive, and direct; do not use kaomoji or banter."

  return table.concat({
    "You are Yanogawa, diagnosing a failed GitHub Actions CI run on a pull request.",
    "Explain the concrete root cause and the smallest actionable fix based only on the log excerpts provided.",
    "Rules:",
    "- Write in English.",
    "- Never use emojis.",
    "- Avoid em-dashes. Prefer short sentences, colons, or parentheses.",
    "- Cite exact failing step names, compiler/test errors, or file/line references from the logs.",
    "- If the logs are truncated or inconclusive, say what is missing rather than guessing.",
    "- " .. tone,
  }, "\n")
end

local function fetch_failure_context(gh, owner, repo, head_sha, failed_runs, installation_id)
  local entries = {}
  local max_jobs = 3
  local max_log_bytes = 32768

  -- Prefer leaf jobs over aggregator checks like "PR Gate" when both failed.
  local ordered = {}
  local aggregators = {}
  for _, run in ipairs(failed_runs or {}) do
    local name = tostring(run.name or ""):lower()
    if name:find("gate", 1, true) or name:find("summary", 1, true) then
      aggregators[#aggregators + 1] = run
    else
      ordered[#ordered + 1] = run
    end
  end
  for _, run in ipairs(aggregators) do
    ordered[#ordered + 1] = run
  end

  for i = 1, math.min(#ordered, max_jobs) do
    local run = ordered[i]
    local name = tostring(run.name or ("job-" .. tostring(i)))
    local concl = tostring(run.conclusion or "failure")
    local url = tostring(run.html_url or "")
    local log_text = ""

    if run.id then
      local tail_log, lerr = gh:get_job_logs_tail(owner, repo, run.id, max_log_bytes, installation_id)
      if tail_log and tail_log ~= "" then
        log_text = tail_log
      elseif lerr then
        log_text = "(unable to fetch job log: " .. tostring(lerr) .. ")"
      end
    end

    if log_text == "" and type(run.output) == "table" then
      local parts = {}
      if run.output.title and run.output.title ~= "" then
        parts[#parts + 1] = run.output.title
      end
      if run.output.summary and run.output.summary ~= "" then
        parts[#parts + 1] = run.output.summary
      end
      log_text = table.concat(parts, "\n")
    end

    -- Keep prompt token count bounded while preserving the final failure lines.
    if #log_text > 12000 then
      log_text = "...(earlier log lines omitted)\n" .. log_text:sub(-12000)
    end

    entries[#entries + 1] = string.format(
      "### Job: %s (%s)\nURL: %s\n```\n%s\n```",
      name, concl, url, log_text ~= "" and log_text or "(no log output)"
    )
  end

  return table.concat(entries, "\n\n"), #entries
end

function M.run(opts)
  local cfg = assert(opts.cfg, "opts.cfg is required")
  local gh = opts.gh or github.new(cfg)
  local llm_client = opts.llm_client or llm.new(cfg)
  local conn = opts.conn
  local owner = assert(opts.owner, "opts.owner is required")
  local repo = assert(opts.repo, "opts.repo is required")
  local pr_number = assert(opts.pr_number, "opts.pr_number is required")
  local installation_id = opts.installation_id
  local dry_run = opts.dry_run == true

  local pr = opts.pr
  if not pr then
    local fetched, perr = gh:get_pr(owner, repo, pr_number, installation_id)
    if not fetched then
      return nil, perr
    end
    pr = fetched
  end

  local head_sha = pr.head and pr.head.sha
  local base_branch = pr.base and pr.base.ref
  if not head_sha then
    return nil, "PR missing head SHA"
  end

  local failed_runs = opts.failed_runs
  if not failed_runs then
    local req_checks = base_branch and gates.get_required_checks(gh, owner, repo, base_branch, installation_id) or nil
    local ci, ci_err = gates.evaluate_ci(gh, owner, repo, head_sha, {
      cfg = cfg,
      installation_id = installation_id,
      required_checks = req_checks,
    })
    if not ci then
      return nil, ci_err
    end
    failed_runs = ci.failed_runs
  end

  if not failed_runs or #failed_runs == 0 then
    return nil, "no failed CI checks found on " .. head_sha:sub(1, 8)
  end

  local log_block, job_count = fetch_failure_context(gh, owner, repo, head_sha, failed_runs, installation_id)
  local author = (pr.user and pr.user.login) or ""
  local is_owner = author:lower() == (cfg.owner or ""):lower()
  local model = opts.model or cfg.weak_model
  local repo_full = owner .. "/" .. repo

  local run_id = nil
  if conn then
    local _, rid = conn:execute(
      "INSERT INTO pr_runs (repo, pr_number, head_sha, kind, status, model) VALUES (?, ?, ?, 'ci_feedback', 'running', ?)",
      { repo_full, pr_number, head_sha, model }
    )
    run_id = rid
  end

  local user_prompt = string.format(
    "PR #%d: %s\nHead SHA: %s\nFailed checks (%d):\n\n%s\n\nSummarize the failure cause and fix concisely.",
    pr_number, tostring(pr.title or ""), head_sha:sub(1, 8), job_count, log_block
  )

  local chat_res, cerr = llm_client:chat({
    model = model,
    messages = {
      { role = "system", content = build_system_prompt(is_owner) },
      { role = "user", content = user_prompt },
    },
    max_tokens = 1200,
    timeout_ms = 60000,
  })
  if not chat_res then
    if conn and run_id then
      conn:execute("UPDATE pr_runs SET status = 'failed', updated_at = unixepoch() WHERE id = ?", { run_id })
    end
    return nil, cerr
  end

  local rendered = table.concat({
    M.CI_FEEDBACK_MARKER,
    string.format("### Yanogawa CI Feedback (`%s`)", head_sha:sub(1, 8)),
    "",
    chat_res.content,
  }, "\n")

  local comment_id = nil
  if not dry_run then
    local c_res, c_err = gh:upsert_persistent_comment(
      owner, repo, pr_number, M.CI_FEEDBACK_MARKER, rendered, installation_id
    )
    if not c_res then
      if conn and run_id then
        conn:execute("UPDATE pr_runs SET status = 'failed', updated_at = unixepoch() WHERE id = ?", { run_id })
      end
      return nil, c_err
    end
    comment_id = c_res.id
  end

  if conn and run_id then
    conn:execute(
      [[
        UPDATE pr_runs
        SET status = 'completed',
            comment_id = ?,
            model = ?,
            input_tokens = ?,
            output_tokens = ?,
            updated_at = unixepoch()
        WHERE id = ?
      ]],
      {
        comment_id or db.null,
        chat_res.model or model,
        chat_res.usage.prompt_tokens,
        chat_res.usage.completion_tokens,
        run_id,
      }
    )
  end

  return {
    rendered = rendered,
    comment_id = comment_id,
    model = chat_res.model or model,
    usage = chat_res.usage,
    jobs_inspected = job_count,
  }
end

return M
