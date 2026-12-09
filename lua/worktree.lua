-- Ephemeral, self-contained Git checkout manager for sandboxed PR review.
-- Maintains a bare mirror per repository on the host for fast incremental
-- fetches, then materializes a self-contained local clone (no external .git
-- pointer or alternates) so `git log`, `git show`, and `git blame` work
-- cleanly inside both Linux pivot_root and macOS Seatbelt sandboxes.

local M = {}

local Handle = {}
Handle.__index = Handle

local function is_valid_name(s)
  return type(s) == "string" and #s > 0 and #s <= 100
    and s:match("^[A-Za-z0-9._-]+$") ~= nil
    and s ~= "." and s ~= ".."
end

local function is_valid_ref(s)
  if type(s) ~= "string" or #s == 0 or #s > 200 then
    return false
  end
  if s:sub(1, 1) == "-" or s:find("%.%.") or s:find("[%c%s]") then
    return false
  end
  return true
end

local function run_git(cwd, args, opts)
  local res, err = git.exec(cwd, args, opts)
  if not res then
    return nil, err
  end
  if res.exit_code ~= 0 then
    local detail = (res.stderr and res.stderr ~= "" and res.stderr) or res.stdout or ""
    detail = detail:gsub("%s+$", "")
    return nil, string.format("git %s failed (exit %d): %s", args[1] or "", res.exit_code, detail)
  end
  return res
end

function Handle:cleanup()
  if self._cleaned then
    return true
  end
  self._cleaned = true
  if self.path and self.path ~= "" then
    return git.remove_dir(self.path)
  end
  return true
end

Handle.__close = Handle.cleanup

local function materialize_checkout(source_repo, checkout_dir, ref, opts)
  opts = opts or {}
  local ok, err = run_git(nil, { "clone", "--local", "--no-checkout", "--quiet", source_repo, checkout_dir }, {
    timeout_ms = opts.timeout_ms or 120000,
  })
  if not ok then
    git.remove_dir(checkout_dir)
    return nil, err
  end

  local co_ok, co_err = run_git(checkout_dir, { "checkout", "--detach", "--quiet", ref }, {
    timeout_ms = opts.timeout_ms or 60000,
  })
  if not co_ok then
    git.remove_dir(checkout_dir)
    return nil, co_err
  end

  -- Remove host origin URL so local filesystem paths are not exposed inside the sandbox.
  run_git(checkout_dir, { "remote", "remove", "origin" })

  return setmetatable({
    path = checkout_dir,
    ref = ref,
    _cleaned = false,
  }, Handle)
end

-- Prepare an ephemeral self-contained checkout from a local repository.
-- Ideal for `--dry-run` reviews and offline tests without touching the caller's tree.
function M.prepare_local(opts)
  assert(type(opts) == "table", "opts must be a table")
  local repo_path = opts.repo_path or "."
  local ref = opts.ref or "HEAD"
  if not is_valid_ref(ref) then
    return nil, "invalid git ref: " .. tostring(ref)
  end

  local root = (opts.worktree_root or "/tmp/yanogawa-worktrees"):gsub("/+$", "")
  local wt_parent = root .. "/wt"
  local mk_ok, mk_err = git.mkdir_p(wt_parent)
  if not mk_ok then
    return nil, mk_err
  end

  local wt_dir = string.format("%s/local_%d", wt_parent, sys.monotonic_ms())
  if git.path_exists(wt_dir) then
    wt_dir = wt_dir .. "_" .. tostring(crypto.now())
  end

  return materialize_checkout(repo_path, wt_dir, ref, opts)
end

-- Prepare an ephemeral self-contained checkout for a GitHub PR using a cached
-- bare mirror. Auth tokens are passed only via ephemeral env headers and never
-- written to .git/config.
function M.prepare_github(opts)
  assert(type(opts) == "table", "opts must be a table")
  if not is_valid_name(opts.owner) or not is_valid_name(opts.repo) then
    return nil, "invalid GitHub owner or repo name"
  end

  local target_ref = opts.head_sha
  if not is_valid_ref(target_ref) then
    return nil, "invalid head_sha"
  end
  if opts.base_branch and not is_valid_ref(opts.base_branch) then
    return nil, "invalid base_branch"
  end

  local root = (opts.worktree_root or "/tmp/yanogawa-worktrees"):gsub("/+$", "")
  local mirrors_dir = root .. "/mirrors"
  local wt_parent = root .. "/wt"

  local ok1, err1 = git.mkdir_p(mirrors_dir)
  if not ok1 then
    return nil, err1
  end
  local ok2, err2 = git.mkdir_p(wt_parent)
  if not ok2 then
    return nil, err2
  end

  local mirror_path = string.format("%s/%s__%s.git", mirrors_dir, opts.owner, opts.repo)
  local remote_url = string.format("https://github.com/%s/%s.git", opts.owner, opts.repo)

  if not git.path_exists(mirror_path) then
    local init_ok, init_err = run_git(nil, { "init", "--bare", "--quiet", mirror_path })
    if not init_ok then
      return nil, init_err
    end
    local rem_ok, rem_err = run_git(mirror_path, { "remote", "add", "origin", remote_url })
    if not rem_ok then
      return nil, rem_err
    end
  end

  local fetch_opts = {
    timeout_ms = opts.timeout_ms or 120000,
    http_host = "https://github.com/",
  }
  if opts.token and opts.token ~= "" then
    fetch_opts.extra_header = "Authorization: Basic " .. crypto.base64_encode("x-access-token:" .. opts.token)
  end

  local fetch_args = { "fetch", "--no-tags", "--quiet", "origin" }
  if opts.pr_number then
    local pr_n = tonumber(opts.pr_number)
    if not pr_n or pr_n < 1 or math.floor(pr_n) ~= pr_n then
      return nil, "invalid pr_number"
    end
    fetch_args[#fetch_args + 1] = string.format("+refs/pull/%d/head:refs/remotes/origin/pr-%d", pr_n, pr_n)
  else
    fetch_args[#fetch_args + 1] = target_ref
  end
  if opts.base_branch and opts.base_branch ~= "" then
    fetch_args[#fetch_args + 1] = string.format("+refs/heads/%s:refs/remotes/origin/%s", opts.base_branch, opts.base_branch)
  end

  local fetch_ok, fetch_err = run_git(mirror_path, fetch_args, fetch_opts)
  if not fetch_ok then
    return nil, fetch_err
  end

  local short_sha = target_ref:sub(1, 10)
  local wt_dir = string.format(
    "%s/%s__%s__pr%s__%s_%d",
    wt_parent,
    opts.owner,
    opts.repo,
    tostring(opts.pr_number or 0),
    short_sha,
    sys.monotonic_ms()
  )

  return materialize_checkout(mirror_path, wt_dir, target_ref, opts)
end

return M
