-- Post-merge cross-repo engineering memory distiller for Yanogawa.
-- Strictly owner-only: runs only on cfg.owner's merged PRs, strips all
-- repository names and file paths, and stores durable engineering preferences
-- into SQLite `memories`.

local github = require("github")
local llm = require("llm")
local schema = require("db.schema")

local M = {}

local VALID_SCOPES = {
  style = true,
  language = true,
  build = true,
  review_rule = true,
  workflow = true,
  tone = true,
}

local DISTILL_SYSTEM_PROMPT = table.concat({
  "You extract durable, cross-repo engineering preferences for a developer from a merged PR and its discussion.",
  "Strict rules:",
  "- Output ONLY a JSON object: {\"memories\": [ ... ]}. Return an empty array if there is no clear, reusable personal preference.",
  "- Extract at most 2 high-signal, generalizable rules.",
  "- Strip ALL repository names, organization names, PR numbers, branch names, and project-specific file paths.",
  "- Never store one-off bug fixes or repo-specific implementation details.",
  "- Each item must have: scope (one of: style, language, build, review_rule, workflow, tone), topic (short dot-separated key), visibility ('public' for general engineering standards, 'owner_only' for personal tone/workflow), rule (concise English sentence, no emojis, no em-dashes), rationale (brief English sentence), confidence (number 0.0 to 1.0).",
}, "\n")

local function extract_json_object(text)
  if type(text) ~= "string" then
    return nil
  end
  local s = text:gsub("^%s*```json%s*", ""):gsub("^%s*```%s*", ""):gsub("%s*```%s*$", "")
  local decoded = json.decode(s)
  if type(decoded) == "table" then
    return decoded
  end
  local first = s:find("{", 1, true)
  local last = s:match(".*()}")
  if first and last and last > first then
    return json.decode(s:sub(first, last))
  end
  return nil
end

function M.distill_from_pr(opts)
  local cfg = assert(opts.cfg, "opts.cfg is required")
  if not cfg.auto_distill_memories then
    return { stored = 0, skipped = "disabled" }
  end

  local pr = assert(opts.pr, "opts.pr is required")
  local author = tostring((pr.user and pr.user.login) or ""):lower()
  if author ~= tostring(cfg.owner or ""):lower() then
    return { stored = 0, skipped = "not_owner_pr" }
  end

  local gh = opts.gh or github.new(cfg)
  local llm_client = opts.llm_client or llm.new(cfg)
  local conn = assert(opts.conn, "opts.conn is required")
  local owner = assert(opts.owner, "opts.owner is required")
  local repo = assert(opts.repo, "opts.repo is required")
  local pr_number = tonumber(pr.number) or 0
  local head_sha = (pr.head and pr.head.sha) or "merged"
  local installation_id = opts.installation_id

  local comments = gh:list_issue_comments(owner, repo, pr_number, installation_id) or {}
  local excerpts = {}
  for i = 1, math.min(#comments, 12) do
    local c = comments[i]
    local who = (c.user and c.user.login) or "unknown"
    local body = tostring(c.body or "")
    if #body > 800 then
      body = body:sub(1, 800) .. "..."
    end
    excerpts[#excerpts + 1] = string.format("[%s]: %s", who, body)
  end

  local existing = schema.load_memories(conn, { is_owner = true, limit = 30 }) or {}
  local existing_topics = {}
  for _, m in ipairs(existing) do
    existing_topics[#existing_topics + 1] = m.scope .. "/" .. m.topic .. ": " .. m.rule
  end

  local model = opts.model or cfg.weak_model
  local repo_full = owner .. "/" .. repo
  local _, run_id = conn:execute(
    "INSERT INTO pr_runs (repo, pr_number, head_sha, kind, status, model) VALUES (?, ?, ?, 'memory_distill', 'running', ?)",
    { repo_full, pr_number, head_sha, model }
  )

  local user_prompt = table.concat({
    "PR Title: " .. tostring(pr.title or ""),
    "PR Description:\n" .. tostring(pr.body or "(none)"):sub(1, 2000),
    "",
    "Existing memories (avoid duplicating unless reinforcing):",
    #existing_topics > 0 and table.concat(existing_topics, "\n") or "(none)",
    "",
    "Discussion excerpts:",
    #excerpts > 0 and table.concat(excerpts, "\n\n") or "(no comments)",
  }, "\n")

  local chat_res, cerr = llm_client:chat({
    model = model,
    messages = {
      { role = "system", content = DISTILL_SYSTEM_PROMPT },
      { role = "user", content = user_prompt },
    },
    max_tokens = 800,
    timeout_ms = 45000,
  })
  if not chat_res then
    if run_id then
      conn:execute("UPDATE pr_runs SET status = 'failed', updated_at = unixepoch() WHERE id = ?", { run_id })
    end
    return nil, cerr
  end

  local parsed = extract_json_object(chat_res.content)
  local stored = 0
  local repo_lower = repo:lower()

  if parsed and type(parsed.memories) == "table" then
    for i = 1, math.min(#parsed.memories, 2) do
      local m = parsed.memories[i]
      if type(m) == "table"
        and VALID_SCOPES[m.scope]
        and type(m.topic) == "string" and m.topic ~= ""
        and type(m.rule) == "string" and m.rule ~= ""
        and (tonumber(m.confidence) or 0) >= 0.75
      then
        -- Guardrail: skip any rule that accidentally mentions the repo name.
        if not m.rule:lower():find(repo_lower, 1, true) then
          local vis = m.visibility == "owner_only" and "owner_only" or "public"
          local ch = schema.upsert_memory(conn, {
            scope = m.scope,
            topic = m.topic,
            visibility = vis,
            rule = m.rule,
            rationale = type(m.rationale) == "string" and m.rationale or "",
            confidence = math.min(1.0, math.max(0.0, tonumber(m.confidence) or 0.8)),
          })
          if ch ~= nil then
            stored = stored + 1
          end
        end
      end
    end
  end

  if run_id then
    conn:execute(
      [[
        UPDATE pr_runs
        SET status = 'completed',
            model = ?,
            input_tokens = ?,
            output_tokens = ?,
            updated_at = unixepoch()
        WHERE id = ?
      ]],
      {
        chat_res.model or model,
        chat_res.usage.prompt_tokens,
        chat_res.usage.completion_tokens,
        run_id,
      }
    )
  end

  return { stored = stored, usage = chat_res.usage }
end

return M
