-- Runtime configuration loader for Yanogawa.
-- Precedence: explicit overrides > process environment > optional env file > defaults.

local M = {}

local function trim(s)
  return (s:gsub("^%s+", ""):gsub("%s+$", ""))
end

function M.parse_dotenv(text)
  local env = {}
  if type(text) ~= "string" then
    return env
  end
  for raw_line in (text .. "\n"):gmatch("([^\r\n]*)\r?\n") do
    local line = trim(raw_line)
    if line ~= "" and line:sub(1, 1) ~= "#" then
      if line:sub(1, 7) == "export " then
        line = trim(line:sub(8))
      end
      local eq = line:find("=", 1, true)
      if eq and eq > 1 then
        local k = trim(line:sub(1, eq - 1))
        local v = trim(line:sub(eq + 1))
        if #v >= 2 then
          local q1 = v:sub(1, 1)
          local q2 = v:sub(-1, -1)
          if (q1 == '"' and q2 == '"') or (q1 == "'" and q2 == "'") then
            v = v:sub(2, -2)
          end
        end
        if k ~= "" then
          env[k] = v
        end
      end
    end
  end
  return env
end

function M.load(overrides)
  local ov = overrides or {}
  local file_env = {}

  local env_file = ov.env_file or sys.getenv("YANOGAWA_ENV_FILE")
  if env_file and env_file ~= "" then
    local text, err = sys.read_file(env_file)
    if not text then
      return nil, "failed to read env file '" .. env_file .. "': " .. tostring(err)
    end
    file_env = M.parse_dotenv(text)
  end

  local function pick(field, env_name, default_val)
    if ov[field] ~= nil then
      return ov[field]
    end
    local v = sys.getenv(env_name)
    if v ~= nil and v ~= "" then
      return v
    end
    local fv = file_env[env_name]
    if fv ~= nil and fv ~= "" then
      return fv
    end
    return default_val
  end

  local cfg = {
    owner = pick("owner", "YANOGAWA_OWNER", "sentomk"),
    bot_login = pick("bot_login", "YANOGAWA_BOT_LOGIN", "yanogawa[bot]"),
    github_api_base = pick("github_api_base", "GITHUB_API_BASE", "https://api.github.com"),
    github_app_id = pick("github_app_id", "GITHUB_APP_ID", nil),
    github_private_key_path = pick("github_private_key_path", "GITHUB_PRIVATE_KEY_PATH", nil),
    github_private_key = pick("github_private_key", "GITHUB_PRIVATE_KEY", nil),
    github_token = pick("github_token", "GITHUB_TOKEN", nil),
    github_webhook_secret = pick("github_webhook_secret", "GITHUB_WEBHOOK_SECRET", nil),
    openrouter_api_base = pick("openrouter_api_base", "OPENROUTER_API_BASE", "https://openrouter.ai/api/v1"),
    openrouter_api_key = pick("openrouter_api_key", "OPENROUTER_API_KEY", nil),
    review_model = pick("review_model", "YANOGAWA_REVIEW_MODEL", "anthropic/claude-sonnet-5.5"),
    review_reasoning_effort = pick("review_reasoning_effort", "YANOGAWA_REVIEW_REASONING_EFFORT", "high"),
    weak_model = pick("weak_model", "YANOGAWA_WEAK_MODEL", "anthropic/claude-haiku-5.5"),
    db_path = pick("db_path", "YANOGAWA_DB_PATH", "./yanogawa.sqlite3"),
    worktree_root = pick("worktree_root", "YANOGAWA_WORKTREE_ROOT", "/tmp/yanogawa-worktrees"),
  }

  -- Strip trailing slashes from API base URLs so path joins stay clean.
  cfg.github_api_base = cfg.github_api_base:gsub("/+$", "")
  cfg.openrouter_api_base = cfg.openrouter_api_base:gsub("/+$", "")

  return cfg
end

function M.resolve_private_key(cfg)
  if cfg.github_private_key and cfg.github_private_key ~= "" then
    return cfg.github_private_key
  end
  if cfg.github_private_key_path and cfg.github_private_key_path ~= "" then
    local pem, err = sys.read_file(cfg.github_private_key_path)
    if not pem then
      return nil, "failed to load GitHub App private key: " .. tostring(err)
    end
    cfg.github_private_key = pem
    return pem
  end
  return nil, "GitHub App private key is not configured"
end

return M
