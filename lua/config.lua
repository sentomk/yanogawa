-- Runtime configuration loader for Yanogawa.
-- Precedence: explicit overrides > process environment > yanogawa.json > defaults.

local M = {}

local function trim(s)
  return (s:gsub("^%s+", ""):gsub("%s+$", ""))
end

-- Kept for compatibility with existing tests and optional env files.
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

local function parse_bool(val, default_val)
  if type(val) == "boolean" then
    return val
  end
  if type(val) == "string" then
    local lower = val:lower()
    if lower == "1" or lower == "true" or lower == "yes" then
      return true
    end
    if lower == "0" or lower == "false" or lower == "no" then
      return false
    end
  end
  return default_val
end

function M.load(overrides)
  local ov = overrides or {}
  local jcfg = {}

  local cfg_path = ov.config_path or sys.getenv("YANOGAWA_CONFIG")
  if cfg_path and cfg_path ~= "" then
    local text, err = sys.read_file(cfg_path)
    if not text then
      return nil, "failed to read config '" .. cfg_path .. "': " .. tostring(err)
    end
    local decoded, derr = json.decode(text)
    if not decoded or type(decoded) ~= "table" then
      return nil, "invalid JSON in '" .. cfg_path .. "': " .. tostring(derr)
    end
    jcfg = decoded
  else
    local text = sys.read_file("./yanogawa.json")
    if text then
      local decoded = json.decode(text)
      if type(decoded) == "table" then
        jcfg = decoded
      end
    end
  end

  local gh = type(jcfg.github) == "table" and jcfg.github or {}
  local or_cfg = type(jcfg.openrouter) == "table" and jcfg.openrouter or {}
  local auto = type(jcfg.automation) == "table" and jcfg.automation or {}

  local function pick_str(field, env_name, json_val, default_val)
    if ov[field] ~= nil then
      return ov[field]
    end
    if env_name then
      local v = sys.getenv(env_name)
      if v ~= nil and v ~= "" then
        return v
      end
    end
    if json_val ~= nil and json_val ~= "" then
      return tostring(json_val)
    end
    return default_val
  end

  local function pick_bool(field, env_name, json_val, default_val)
    if ov[field] ~= nil then
      return parse_bool(ov[field], default_val)
    end
    if env_name then
      local v = sys.getenv(env_name)
      if v ~= nil and v ~= "" then
        return parse_bool(v, default_val)
      end
    end
    if json_val ~= nil then
      return parse_bool(json_val, default_val)
    end
    return default_val
  end

  local default_install = ov.default_installation_id
    or tonumber(sys.getenv("YANOGAWA_DEFAULT_INSTALLATION_ID"))
    or tonumber(gh.default_installation_id)

  local cfg = {
    owner = pick_str("owner", "YANOGAWA_OWNER", jcfg.owner, "sentomk"),
    bot_login = pick_str("bot_login", "YANOGAWA_BOT_LOGIN", jcfg.bot_login, "yanogawa[bot]"),
    github_api_base = pick_str("github_api_base", "GITHUB_API_BASE", gh.api_base, "https://api.github.com"),
    github_app_id = pick_str("github_app_id", "GITHUB_APP_ID", gh.app_id, nil),
    github_private_key_path = pick_str("github_private_key_path", "GITHUB_PRIVATE_KEY_PATH", gh.private_key_path, nil),
    github_private_key = pick_str("github_private_key", "GITHUB_PRIVATE_KEY", gh.private_key, nil),
    github_token = pick_str("github_token", "GITHUB_TOKEN", gh.token, nil),
    github_webhook_secret = pick_str("github_webhook_secret", "GITHUB_WEBHOOK_SECRET", gh.webhook_secret, nil),
    default_installation_id = default_install,
    openrouter_api_base = pick_str(
      "openrouter_api_base",
      "OPENROUTER_API_BASE",
      or_cfg.api_base,
      "https://openrouter.ai/api/v1"
    ),
    openrouter_decisions_url = pick_str(
      "openrouter_decisions_url",
      "OPENROUTER_DECISIONS_URL",
      or_cfg.decisions_url,
      nil
    ),
    openrouter_api_key = pick_str("openrouter_api_key", "OPENROUTER_API_KEY", or_cfg.api_key, nil),
    review_model = pick_str(
      "review_model",
      "YANOGAWA_REVIEW_MODEL",
      or_cfg.review_model,
      "anthropic/claude-sonnet-5.5"
    ),
    review_reasoning_effort = pick_str(
      "review_reasoning_effort",
      "YANOGAWA_REVIEW_REASONING_EFFORT",
      or_cfg.review_reasoning_effort,
      "high"
    ),
    weak_model = pick_str("weak_model", "YANOGAWA_WEAK_MODEL", or_cfg.weak_model, "anthropic/claude-haiku-5.5"),
    decision_model = pick_str("decision_model", "YANOGAWA_DECISION_MODEL", or_cfg.decision_model, "typesafe/jev-1.14"),
    db_path = pick_str("db_path", "YANOGAWA_DB_PATH", jcfg.db_path, "./yanogawa.sqlite3"),
    worktree_root = pick_str("worktree_root", "YANOGAWA_WORKTREE_ROOT", jcfg.worktree_root, "/tmp/yanogawa-worktrees"),

    auto_review_on_ci_pass = pick_bool(
      "auto_review_on_ci_pass",
      "YANOGAWA_AUTO_REVIEW",
      auto.auto_review_on_ci_pass,
      true
    ),
    auto_ci_feedback_on_fail = pick_bool(
      "auto_ci_feedback_on_fail",
      "YANOGAWA_AUTO_CI_FEEDBACK",
      auto.auto_ci_feedback_on_fail,
      true
    ),
    auto_merge_enabled = pick_bool("auto_merge_enabled", "YANOGAWA_AUTO_MERGE", auto.auto_merge_enabled, true),
    auto_merge_require_base_ci = pick_bool(
      "auto_merge_require_base_ci",
      "YANOGAWA_AUTO_MERGE_REQUIRE_BASE_CI",
      auto.auto_merge_require_base_ci,
      true
    ),
    auto_merge_method = pick_str("auto_merge_method", "YANOGAWA_AUTO_MERGE_METHOD", auto.auto_merge_method, "squash"),
    auto_delete_branch = pick_bool("auto_delete_branch", "YANOGAWA_AUTO_DELETE_BRANCH", auto.auto_delete_branch, true),
    auto_distill_memories = pick_bool(
      "auto_distill_memories",
      "YANOGAWA_AUTO_DISTILL_MEMORIES",
      auto.auto_distill_memories,
      true
    ),
    feedback_on_draft_pr = pick_bool(
      "feedback_on_draft_pr",
      "YANOGAWA_FEEDBACK_ON_DRAFT",
      auto.feedback_on_draft_pr,
      false
    ),
  }

  cfg.github_api_base = cfg.github_api_base:gsub("/+$", "")
  cfg.openrouter_api_base = cfg.openrouter_api_base:gsub("/+$", "")
  if not cfg.openrouter_decisions_url or cfg.openrouter_decisions_url == "" then
    cfg.openrouter_decisions_url = cfg.openrouter_api_base:gsub("/api/v1$", "") .. "/api/alpha/decisions"
  else
    cfg.openrouter_decisions_url = cfg.openrouter_decisions_url:gsub("/+$", "")
  end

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
