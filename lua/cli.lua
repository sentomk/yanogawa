-- CLI command dispatcher for Yanogawa.
-- Invoked by src/main.c with the global `arg` table populated.

local config = require("config")
local review_agent = require("agent.review")
local schema = require("db.schema")
local worktree = require("worktree")

local function print_help()
  print([[
Yanogawa CLI

Usage:
  yanogawa serve [--listen <addr>] [--workers <n>]
  yanogawa review --pr <owner/repo#num> [--dry-run] [--installation <id>] [--model <id>] [--effort <level>]
  yanogawa review --local [base_ref] [--head <ref>] [--repo <dir>] [--model <id>] [--effort <level>]
  yanogawa memory list
  yanogawa memory disable <id>
  yanogawa help

Environment:
  OPENROUTER_API_KEY               OpenRouter API key
  YANOGAWA_REVIEW_MODEL            Review model (default: anthropic/claude-sonnet-5.5)
  YANOGAWA_REVIEW_REASONING_EFFORT Reasoning effort (default: high)
  GITHUB_TOKEN                     Personal access token for local --pr dry-runs
  GITHUB_APP_ID                    GitHub App ID (with GITHUB_PRIVATE_KEY_PATH)
  YANOGAWA_DB_PATH                 SQLite path (default: ./yanogawa.sqlite3)
  YANOGAWA_ENV_FILE                Optional dotenv file path]])
end

local function die(msg)
  sys.log("ERROR", msg)
  error(msg, 0)
end

local function parse_pr_spec(spec)
  local owner, repo, num = tostring(spec or ""):match("^([A-Za-z0-9._-]+)/([A-Za-z0-9._-]+)#(%d+)$")
  if not owner then
    return nil
  end
  return owner, repo, tonumber(num)
end

local function cmd_review(args)
  local mode = nil
  local pr_spec = nil
  local local_base = "HEAD~1"
  local local_head = "HEAD"
  local local_repo = "."
  local dry_run = false
  local installation_id = nil
  local model = nil
  local effort = nil

  local i = 2
  while i <= #args do
    local a = args[i]
    if a == "--pr" then
      mode = "pr"
      i = i + 1
      pr_spec = args[i]
    elseif a == "--local" then
      mode = "local"
      if args[i + 1] and args[i + 1]:sub(1, 2) ~= "--" then
        i = i + 1
        local_base = args[i]
      end
    elseif a == "--head" then
      i = i + 1
      local_head = args[i]
    elseif a == "--repo" then
      i = i + 1
      local_repo = args[i]
    elseif a == "--dry-run" then
      dry_run = true
    elseif a == "--installation" then
      i = i + 1
      installation_id = tonumber(args[i])
    elseif a == "--model" then
      i = i + 1
      model = args[i]
    elseif a == "--effort" then
      i = i + 1
      effort = args[i]
    elseif a == "--help" or a == "-h" then
      print_help()
      return
    else
      die("unknown review option: " .. tostring(a))
    end
    i = i + 1
  end

  local cfg, cfg_err = config.load()
  if not cfg then
    die(cfg_err)
  end

  local res, err
  if mode == "pr" then
    local owner, repo, pr_num = parse_pr_spec(pr_spec)
    if not owner then
      die("invalid --pr format; expected <owner/repo#number>")
    end
    sys.log(
      "INFO",
      string.format("Starting %s review for %s/%s#%d", dry_run and "dry-run" or "live", owner, repo, pr_num)
    )
    res, err = review_agent.run({
      cfg = cfg,
      owner = owner,
      repo = repo,
      pr_number = pr_num,
      installation_id = installation_id,
      dry_run = dry_run,
      model = model,
      reasoning_effort = effort,
    })
  elseif mode == "local" then
    local head_sha_res, sha_err = git.exec(local_repo, { "rev-parse", local_head })
    if not head_sha_res or head_sha_res.exit_code ~= 0 then
      die(
        "failed to resolve head ref '"
          .. tostring(local_head)
          .. "': "
          .. tostring(sha_err or (head_sha_res and head_sha_res.stderr))
      )
    end
    local head_sha = head_sha_res.stdout:gsub("%s+$", "")

    local diff_res, diff_err = git.exec(local_repo, { "diff", local_base .. ".." .. head_sha })
    if not diff_res or diff_res.exit_code ~= 0 then
      die("failed to compute local diff: " .. tostring(diff_err or (diff_res and diff_res.stderr)))
    end

    local subj_res = git.exec(local_repo, { "log", "-1", "--pretty=%s", head_sha })
    local title = (subj_res and subj_res.exit_code == 0 and subj_res.stdout:gsub("%s+$", "")) or "Local review"

    local wt <close>, wt_err = worktree.prepare_local({
      repo_path = local_repo,
      ref = head_sha,
      worktree_root = cfg.worktree_root,
    })
    if not wt then
      die("failed to prepare local worktree: " .. tostring(wt_err))
    end

    sys.log("INFO", string.format("Starting local dry-run review (%s..%s)", local_base, head_sha:sub(1, 8)))
    res, err = review_agent.run({
      cfg = cfg,
      pr = {
        number = 0,
        title = title,
        body = "Local diff range " .. local_base .. ".." .. head_sha,
        user = { login = cfg.owner },
        base = { ref = local_base },
        head = { ref = local_head, sha = head_sha },
      },
      raw_diff = diff_res.stdout,
      worktree_path = wt.path,
      is_owner = true,
      dry_run = true,
      model = model,
      reasoning_effort = effort,
    })
  else
    die("review requires either --pr <owner/repo#num> or --local [base_ref]")
  end

  if not res then
    die("review failed: " .. tostring(err))
  end

  local is_clean_approve = (res.review.verdict == "approve") and (#(res.review.comments or {}) == 0)
  if is_clean_approve then
    print(res.github_review_body)
  else
    print(res.rendered_comment)
  end
  print("")
  print(
    string.format(
      "[yanogawa] model=%s turns=%d tokens=%d (in=%d out=%d) memories=%d dry_run=%s",
      tostring(res.model),
      res.turns,
      res.usage.total_tokens,
      res.usage.prompt_tokens,
      res.usage.completion_tokens,
      res.memories_used,
      tostring(res.dry_run)
    )
  )
end

local function cmd_memory(args)
  local sub = args[2]
  local cfg, cfg_err = config.load()
  if not cfg then
    die(cfg_err)
  end

  local conn <close>, db_err = db.open(cfg.db_path)
  if not conn then
    die("failed to open DB: " .. tostring(db_err))
  end
  assert(schema.migrate(conn))

  if sub == "list" or sub == nil then
    local rows = assert(conn:query([[
      SELECT id, scope, topic, visibility, rule, rationale, confidence, evidence_count
      FROM memories
      WHERE active = 1
      ORDER BY visibility ASC, scope ASC, confidence DESC, id ASC
    ]]))
    if #rows == 0 then
      print("# Yanogawa Memories\n\n(no active memories)")
      return
    end
    print("# Yanogawa Memories\n")
    for i = 1, #rows do
      local m = rows[i]
      local rat = (m.rationale and m.rationale ~= "") and (" (" .. m.rationale .. ")") or ""
      print(
        string.format(
          "- #%d `[%s]` `[%s/%s]` (conf=%.2f, n=%d): %s%s",
          m.id,
          m.visibility,
          m.scope,
          m.topic,
          m.confidence,
          m.evidence_count,
          m.rule,
          rat
        )
      )
    end
  elseif sub == "disable" then
    local id = tonumber(args[3])
    if not id or id < 1 or math.floor(id) ~= id then
      die("memory disable requires a positive integer <id>")
    end
    local changes, err =
      conn:execute("UPDATE memories SET active = 0, updated_at = unixepoch() WHERE id = ? AND active = 1", { id })
    if changes == nil then
      die("failed to disable memory: " .. tostring(err))
    end
    if changes == 0 then
      print(string.format("memory #%d was not found or already inactive", id))
    else
      print(string.format("disabled memory #%d", id))
    end
  else
    die("unknown memory subcommand: " .. tostring(sub))
  end
end

local cmd = arg and arg[1] or "help"
if cmd == "help" or cmd == "--help" or cmd == "-h" then
  print_help()
elseif cmd == "review" then
  cmd_review(arg)
elseif cmd == "memory" then
  cmd_memory(arg)
else
  die("unknown command '" .. tostring(cmd) .. "' (run 'yanogawa help')")
end
