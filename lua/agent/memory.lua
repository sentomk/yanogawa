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
  "You extract durable, cross-repo engineering preferences for owner sentomk from a merged PR, its diff, and review discussion.",
  "Rules:",
  '- Output ONLY JSON: {"memories": [ ... ]}. Return an empty array if there is no clear reusable preference.',
  "- Extract at most 2 high-signal, repo-agnostic rules.",
  "- Strip ALL repository names, org names, PR numbers, branch names, and project-specific namespaces or file paths.",
  "- Never store one-off bug fixes or temporary workarounds.",
  "- Each item requires: scope (style|language|build|review_rule|workflow|tone), topic (dot-separated key), rule (concise English sentence, no emojis or em-dashes), rationale (brief English sentence).",
}, "\n")

local JEV_GATE_QUESTIONS = {
  should_distill = {
    type = "choice",
    instructions = "Does this merged PR and discussion reveal a durable, cross-repo personal engineering preference worth extracting for owner sentomk?",
    criteria = {
      distill = "Shows a clear reusable coding standard, review habit, build convention, or explicit preference stated by the owner",
      skip = "Routine bugfix, feature implementation, refactor, or discussion with no reusable cross-repo personal preference",
    },
  },
}

local JEV_CANDIDATE_QUESTIONS = {
  should_store = {
    type = "choice",
    instructions = "Should this candidate rule be saved as a durable cross-repo preference for owner sentomk?",
    criteria = {
      store = "Clear, durable, reusable engineering or workflow preference",
      discard = "One-off bugfix, temporary tactical choice, vague truism, or repo-specific implementation detail",
    },
  },
  visibility = {
    type = "choice",
    instructions = "If stored, should this rule apply publicly to external contributor PRs or only owner PRs?",
    criteria = {
      public = "General engineering or code-quality standard safe to enforce on external contributor PRs",
      owner_only = "Personal tone, persona, git habit, or private workflow only for sentomk",
    },
  },
  is_repo_agnostic = {
    type = "noul",
    instructions = "Is this rule completely free of repository names, project-specific namespaces, or one-off file paths?",
  },
}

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

  local bot_login = tostring(cfg.bot_login or "yanogawa[bot]"):lower()
  local function is_noise_bot(login)
    local l = tostring(login or ""):lower()
    if l == bot_login then
      return false
    end
    return l:sub(-5) == "[bot]" or l == "codecov" or l == "github-actions"
  end

  local excerpts = {}
  local comments = gh:list_issue_comments(owner, repo, pr_number, installation_id) or {}
  for i = 1, math.min(#comments, 12) do
    local c = comments[i]
    local who = (c.user and c.user.login) or "unknown"
    if not is_noise_bot(who) then
      local body = tostring(c.body or "")
      if #body > 800 then
        body = body:sub(1, 800) .. "..."
      end
      excerpts[#excerpts + 1] = string.format("[%s]: %s", who, body)
    end
  end

  if gh.list_review_threads then
    local threads = gh:list_review_threads(owner, repo, pr_number, installation_id) or {}
    for i = 1, math.min(#threads, 8) do
      local t = threads[i]
      local nodes = t.comments and t.comments.nodes or {}
      for j = 1, math.min(#nodes, 4) do
        local nc = nodes[j]
        local who = (nc.author and nc.author.login) or "unknown"
        if not is_noise_bot(who) and type(nc.body) == "string" and nc.body ~= "" then
          excerpts[#excerpts + 1] = string.format("[inline %s]: %s", who, nc.body:sub(1, 600))
        end
      end
    end
  end

  local diff_excerpt = ""
  if gh.get_pr_diff then
    local raw_diff = gh:get_pr_diff(owner, repo, pr_number, installation_id)
    if type(raw_diff) == "string" and raw_diff ~= "" then
      diff_excerpt = raw_diff:sub(1, 4000)
      if #raw_diff > 4000 then
        diff_excerpt = diff_excerpt .. "\n...(truncated)"
      end
    end
  end

  local pr_context = table.concat({
    "PR Title: " .. tostring(pr.title or ""),
    "PR Description:\n" .. tostring(pr.body or "(none)"):sub(1, 2000),
    "",
    "Discussion excerpts:",
    #excerpts > 0 and table.concat(excerpts, "\n\n") or "(no human/yanogawa comments)",
    "",
    "Diff excerpt:",
    diff_excerpt ~= "" and diff_excerpt or "(unavailable)",
  }, "\n")

  -- Stage 1: System-One gate via Jev (fast, calibrated skip on routine PRs).
  local use_jev = (type(cfg.decision_model) == "string" and cfg.decision_model ~= "")
    and type(llm_client.decide) == "function"
  if use_jev then
    local gate_res, gerr = llm_client:decide({
      model = cfg.decision_model,
      state = pr_context,
      questions = JEV_GATE_QUESTIONS,
    })
    if gate_res and gate_res.answers and gate_res.answers.should_distill then
      local ans = gate_res.answers.should_distill
      local conf = tonumber(ans.confidence) or 0
      if ans.choice == "skip" and conf >= 0.70 then
        return {
          stored = 0,
          skipped = string.format("jev_skip(conf=%.2f)", conf),
          jev_usage = gate_res.usage,
        }
      end
    elseif gerr then
      sys.log("WARN", "Jev pre-gate unavailable, falling back to extractor: " .. tostring(gerr))
    end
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
    pr_context,
    "",
    "Existing memories (avoid duplicating unless reinforcing):",
    #existing_topics > 0 and table.concat(existing_topics, "\n") or "(none)",
  }, "\n")

  local chat_res, cerr = llm_client:chat({
    model = model,
    messages = {
      { role = "system", content = DISTILL_SYSTEM_PROMPT },
      { role = "user", content = user_prompt },
    },
    max_tokens = 1500,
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
  local parsed_count = 0
  local rejected_count = 0
  local repo_lower = repo:lower()

  if parsed and type(parsed.memories) == "table" then
    parsed_count = #parsed.memories
    for i = 1, math.min(parsed_count, 2) do
      local m = parsed.memories[i]
      if
        type(m) == "table"
        and VALID_SCOPES[m.scope]
        and type(m.topic) == "string"
        and m.topic ~= ""
        and type(m.rule) == "string"
        and m.rule ~= ""
        and not m.rule:lower():find(repo_lower, 1, true)
      then
        local accept = true
        local vis = "owner_only"
        local calibrated_conf = 0.80

        -- Stage 2: Calibrated per-candidate verification via Jev.
        if use_jev then
          local cand_state = string.format(
            "Owner: %s\nScope: %s\nTopic: %s\nRule: %s\nRationale: %s",
            tostring(cfg.owner or "sentomk"),
            m.scope,
            m.topic,
            m.rule,
            tostring(m.rationale or "")
          )
          local jres, jerr = llm_client:decide({
            model = cfg.decision_model,
            state = cand_state,
            questions = JEV_CANDIDATE_QUESTIONS,
          })
          if jres and jres.answers then
            local sd = jres.answers.should_store or {}
            local ag = jres.answers.is_repo_agnostic or {}
            local vs = jres.answers.visibility or {}
            local sd_conf = tonumber(sd.confidence) or 0
            local ag_prob = tonumber(ag.noul) or 0
            local store_prob = (type(sd.probabilities) == "table" and tonumber(sd.probabilities.store)) or sd_conf

            if sd.choice ~= "store" or sd_conf < 0.70 or ag_prob < 0.70 then
              accept = false
            else
              calibrated_conf = math.min(1.0, math.max(0.0, store_prob))
              if vs.choice == "public" and (tonumber(vs.confidence) or 0) >= 0.50 then
                vis = "public"
              else
                vis = "owner_only"
              end
            end
          elseif jerr then
            sys.log("WARN", "Jev candidate check failed, skipping candidate: " .. tostring(jerr))
            accept = false
          end
        else
          accept = (tonumber(m.confidence) or 0.8) >= 0.75
          vis = m.visibility == "public" and "public" or "owner_only"
        end

        if accept then
          local ch = schema.upsert_memory(conn, {
            scope = m.scope,
            topic = m.topic,
            visibility = vis,
            rule = m.rule,
            rationale = type(m.rationale) == "string" and m.rationale or "",
            confidence = calibrated_conf,
          })
          if ch ~= nil then
            stored = stored + 1
          end
        else
          rejected_count = rejected_count + 1
        end
      else
        rejected_count = rejected_count + 1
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

  return {
    stored = stored,
    parsed = parsed_count,
    rejected = rejected_count,
    usage = chat_res.usage,
  }
end

return M
