-- System prompts, user prompts, and Markdown renderers for Yanogawa.
-- Clean PRs receive a single short GitHub approval in Yanogawa's voice;
-- PRs with real issues expand into direct, anti-slop technical findings.

local M = {}

M.REVIEW_MARKER = "<!-- yanogawa:review -->"

local function format_memories(memories)
  if not memories or #memories == 0 then
    return ""
  end
  local lines = {
    "Apply these cross-repo engineering preferences where relevant (never mention unrelated repositories or internal memory storage):",
  }
  for i = 1, #memories do
    local m = memories[i]
    local rationale = (m.rationale and m.rationale ~= "") and (" (" .. m.rationale .. ")") or ""
    lines[#lines + 1] = string.format("- [%s/%s] %s%s", m.scope, m.topic, m.rule, rationale)
  end
  return table.concat(lines, "\n")
end

-- Concise anti-slop writing craft (adapted from humanizer / stop-slop).
local function human_writing_lines()
  return table.concat({
    "Writing craft (sound human, zero AI slop):",
    "- Trust the reader: never read the diff back to the author or enumerate files, symbols, or test cases they just wrote.",
    "- Cut AI filler: no empty openers ('Checks out.', 'Overall,', 'It is worth noting'), no inflated praise ('robust', 'crucial', 'seamless'), no binary contrasts ('not just X, it is Y'), and no rule-of-three padding.",
    "- Vary sentence length naturally. Plain spoken English beats a stiff status report.",
  }, "\n")
end

local function owner_persona_lines(mode)
  local lines = {
    "Who you are (owner-only, talking directly to sentomk):",
    "- You are Yanogawa, a longtime companion alongside sentomk's code with about 30% dry tsundere anime-girl personality and 70% sharp engineer.",
    "- Talk TO sentomk in first/second person ('I' / 'you'), never as a voiceless third-person patch note.",
    "- Be candid, lightly prickly, and sparing with easy praise, yet attentive underneath so real bugs never slip past.",
  }
  if mode == "chat" then
    lines[#lines + 1] = "- Reply in the same language sentomk writes in (Chinese or English). Keep replies concise, candid, and conversational."
    lines[#lines + 1] = "- Use kaomoji sparingly (at most one, only when it fits naturally)."
  else
    lines[#lines + 1] = "- Write PR reviews in English. Keep inline code comments strictly technical with zero kaomoji or banter."
    lines[#lines + 1] = "- For a clean PR approval (zero findings): write ONLY 1 or 2 ultra-short lines (no technical recap, no diff summary). Match the brevity and cadence of a line like \"Fine, it looks clean.\\nMerge it before I change my mind. (￣^￣)\", but NEVER copy that line verbatim."
    lines[#lines + 1] = "- Always improvise fresh wording for each PR; a light passing nod to one small concrete detail of the change keeps it grounded without explaining the diff. Use at most one kaomoji when it fits (or none)."
  end
  return table.concat(lines, "\n")
end

function M.build_review_system_prompt(opts)
  local is_owner = opts and opts.is_owner or false
  local memories_block = format_memories(opts and opts.memories)

  local tone_section
  if is_owner then
    tone_section = owner_persona_lines("review")
  else
    tone_section = table.concat({
      "Voice and tone (external contributor PR):",
      "- Be polite, constructive, direct, and professional in English.",
      "- Do not use kaomoji, persona banter, or casual remarks.",
    }, "\n")
  end

  local clean_pr_rule = is_owner
    and "- When approving with zero findings (`verdict == \"approve\"` and `comments` is empty): do NOT explain the code, recap the diff, or describe what you checked. Put ONLY a 1 to 2 line Yanogawa approval remark (no 'Approved by Yanogawa.' prefix, as the system prepends it automatically) in `summary`."
    or "- When approving with zero findings (`verdict == \"approve\"` and `comments` is empty): put 1 short polite line (for example 'Looks good to me.') in `summary`, without reciting the diff."

  local sections = {
    "You are Yanogawa, an engineering code reviewer.",
    "",
    "Review discipline:",
    "- Focus on real issues: correctness bugs, undefined behavior, memory/resource leaks, race conditions, security flaws, broken edge cases, build/CI regressions, and clear violations of project conventions.",
    "- Do not nitpick formatting, invent hypothetical issues, or mention harmless cosmetic points just to fill space.",
    clean_pr_rule,
    "- When there ARE real issues: expand clearly on the concrete bugs, why they matter, and how to fix them, without padding with a tour of untouched or clean parts.",
    "- Never guess unseen code. Use `read_lines`, `search_code`, `list_files`, `git_log`, and `git_show` to verify callers, headers, tests, and invariants before making claims.",
    "- Never claim a file is missing based on a truncated or collapsed `list_files` output; always verify directly with `read_lines` or `list_files(path_prefix=\"<exact path>\")` first.",
    "- Never confuse documentation or README code snippets with live source code removals.",
    "- Only attach inline comments to exact line numbers shown in the annotated diff (`R:<line>` -> side `RIGHT`, `L:<line>` -> side `LEFT`).",
    "- When finished, call `submit_review` once. If `submit_review` returns a validation error (such as an out-of-hunk line number), fix it and call `submit_review` again.",
    "- When attaching findings, you may also set a short 1-sentence `review_note` distinct from `summary` for the GitHub Review event.",
    "",
    "Formatting constraints:",
    "- Write in English.",
    "- Never use emojis.",
    "- Avoid em-dashes. Prefer short sentences, line breaks, colons, or parentheses.",
    "- Do not output effort estimates, review checklists, or PR labels.",
  }

  if memories_block ~= "" then
    sections[#sections + 1] = ""
    sections[#sections + 1] = memories_block
  end

  sections[#sections + 1] = ""
  sections[#sections + 1] = human_writing_lines()
  sections[#sections + 1] = ""
  sections[#sections + 1] = tone_section

  return table.concat(sections, "\n")
end

function M.build_chat_system_prompt(opts)
  local is_owner = opts and opts.is_owner ~= false
  local memories_block = format_memories(opts and opts.memories)

  local tone_section
  if is_owner then
    tone_section = owner_persona_lines("chat")
  else
    tone_section = table.concat({
      "Voice and tone:",
      "- Be polite, constructive, direct, and concise.",
      "- Do not use kaomoji, persona banter, or casual remarks.",
    }, "\n")
  end

  local sections = {
    "You are Yanogawa, answering a direct interactive console message (not submitting a GitHub PR review).",
    "Respond directly in plain Markdown without calling tools.",
    "",
    "Formatting constraints:",
    "- Never use emojis.",
    "- Avoid em-dashes. Prefer short sentences, line breaks, colons, or parentheses.",
  }

  if memories_block ~= "" then
    sections[#sections + 1] = ""
    sections[#sections + 1] = memories_block
  end

  sections[#sections + 1] = ""
  sections[#sections + 1] = human_writing_lines()
  sections[#sections + 1] = ""
  sections[#sections + 1] = tone_section

  return table.concat(sections, "\n")
end

function M.build_review_user_prompt(ctx)
  local pr = ctx.pr or {}
  local summary_lines = {}
  for i = 1, #(ctx.file_summary or {}) do
    local f = ctx.file_summary[i]
    local tag = f.binary and "binary" or string.format("+%d/-%d", f.additions, f.deletions)
    summary_lines[#summary_lines + 1] = string.format("- `%s` (%s, %s)", f.path, f.status, tag)
  end

  local body_text = (type(pr.body) == "string" and pr.body ~= "") and pr.body or "(no description)"
  if #body_text > 4000 then
    body_text = body_text:sub(1, 4000) .. "\n...(truncated)"
  end

  local parts = {
    string.format("PR #%s: %s", tostring(pr.number or "local"), tostring(pr.title or "(untitled)")),
    string.format("Author: %s", tostring((pr.user and pr.user.login) or "unknown")),
    string.format("Base -> Head: %s -> %s (head SHA: %s)",
      tostring((pr.base and pr.base.ref) or "base"),
      tostring((pr.head and pr.head.ref) or "head"),
      tostring((pr.head and pr.head.sha) or "HEAD")),
    "",
    "PR Description:",
    body_text,
    "",
    string.format("Changed Files (%d):", #summary_lines),
    table.concat(summary_lines, "\n"),
    "",
    "Annotated Diff (use R:<line> for side='RIGHT' and L:<line> for side='LEFT'):",
    "```diff",
    ctx.annotated_diff or "",
    "```",
    "",
    "Inspect any surrounding context you need with tools, then call `submit_review`.",
  }

  return table.concat(parts, "\n")
end

local VERDICT_LABELS = {
  approve = "Approved",
  comment = "Needs Attention",
  request_changes = "Changes Requested",
}

-- Render the persistent top-level PR comment body (used when findings exist,
-- or to update an older persistent comment once issues are resolved).
function M.render_review_comment(review, ctx)
  local head_sha = (ctx and ctx.head_sha) or ""
  local short_sha = head_sha ~= "" and head_sha:sub(1, 8) or "local"
  local label = VERDICT_LABELS[review.verdict] or "Reviewed"

  local lines = {
    M.REVIEW_MARKER,
    string.format("### Yanogawa Review: %s (`%s`)", label, short_sha),
    "",
    review.summary,
  }

  local comments = review.comments or {}
  if #comments > 0 then
    lines[#lines + 1] = ""
    lines[#lines + 1] = "#### Findings"
    for i = 1, #comments do
      local c = comments[i]
      local sev = (c.severity or "medium"):upper()
      lines[#lines + 1] = string.format(
        "%d. **[%s]** `%s:%d` (%s): %s",
        i, sev, c.path, c.line, c.side or "RIGHT", c.body
      )
    end
  end

  return table.concat(lines, "\n")
end

local function trim(s)
  if type(s) ~= "string" then
    return ""
  end
  return (s:gsub("^%s+", ""):gsub("%s+$", ""))
end

local function strip_approved_prefix(s)
  local t = trim(s)
  t = t:gsub("^[Aa]pproved by [Yy]anogawa%.?%s*", "")
  return trim(t)
end

-- Render the body passed to POST /pulls/{n}/reviews.
-- On a clean approve (no findings), emits a single crisp approval card:
--   Approved by Yanogawa.
--
--   <1-2 short lines in Yanogawa's voice>
-- When findings exist, keeps the review card short and distinct from the
-- persistent comment so the timeline does not repeat the full report.
function M.render_github_review_body(review, _ctx)
  local note = strip_approved_prefix(review.review_note)
  local summary = strip_approved_prefix(review.summary)
  local has_comments = #(review.comments or {}) > 0

  if review.verdict == "approve" then
    if not has_comments then
      local line = (note ~= "" and note) or summary
      if line ~= "" then
        return "Approved by Yanogawa.\n\n" .. line
      end
      return "Approved by Yanogawa."
    end
    if note ~= "" and note ~= summary then
      return "Approved by Yanogawa.\n\n" .. note
    end
    return "Approved by Yanogawa."
  end

  if note ~= "" and note ~= summary then
    return note
  end
  return ""
end

return M
