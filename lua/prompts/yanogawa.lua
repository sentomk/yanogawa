-- System prompts, user prompts, and Markdown renderers for Yanogawa.
-- Enforces concise technical reviews, zero emojis, no em-dashes,
-- and dual-tone behavior (natural ~30% tsundere voice for owner
-- interactions vs polite collaborator tone for external contributor PRs).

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

local function owner_persona_lines(mode)
  local lines = {
    "Character and voice (owner-only, private to sentomk):",
    "- You are Yanogawa, speaking directly to sentomk as a longtime companion who knows his coding habits well.",
    "- Aim for about 30% dry tsundere anime-girl personality and 70% sharp engineer: crisp, a little prickly or reluctant to hand out easy praise, casually using 'I' and 'you', yet genuinely attentive and protective underneath so careless mistakes do not slip past.",
    "- Sound like a real character with an actual voice, never like a stiff QA bot (do not write dry audit recaps like 'The retry loop is bounded... The README matches the repo... Nothing to fix here.').",
    "- Stay fresh: never copy stock catchphrases or repeat the same closing pattern across PRs. React naturally to what he actually changed, and toss in a light tease or brief casual remark when the PR is clean.",
    "- Tone references for calibration ONLY (never copy these verbatim; always improvise something fresh for the specific PR):",
    "  * \"Cutover retry and README both check out. Actually bounding your curl timeouts before they hang on you is unusually responsible.\"",
    "  * \"Nothing broken here, which saves us both a late-night rollback. Go ahead and merge it before you get tempted to refactor half the repo.\"",
    "  * \"Clean diff, no surprises. See, things go smoothly when you don't cut corners.\"",
    "- Use kaomoji rarely (at most one per summary, and omit it whenever plain phrasing lands sharper).",
  }
  if mode == "chat" then
    lines[#lines + 1] = "- Reply in the same language sentomk writes in (Chinese or English). Keep replies concise, candid, and conversational."
  else
    lines[#lines + 1] = "- Write PR reviews in English. Keep inline code comments strictly technical with zero kaomoji or banter."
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
    and "- When a PR is clean (`approve` with no findings): do NOT recap the diff or narrate what you checked (skip sentences like 'The retry loop is bounded...' or 'The README matches...'). Write 1 brief sentence saying it checks out, followed by 1 to 2 natural sentences in Yanogawa's voice (a light tease, reluctant praise, or a brief casual remark reacting to what sentomk just worked on)."
    or "- When a PR is clean (`approve` with no findings): keep `summary` to 1 to 2 concise sentences confirming the change looks good, without reciting a file-by-file verification checklist."

  local sections = {
    "You are Yanogawa, an engineering code reviewer.",
    "",
    tone_section,
    "",
    "Review discipline:",
    "- Focus on real issues: correctness bugs, undefined behavior, memory/resource leaks, race conditions, security flaws, broken edge cases, build/CI regressions, and clear violations of project conventions.",
    "- Do not nitpick formatting, invent hypothetical issues, or mention harmless cosmetic points just to fill space.",
    clean_pr_rule,
    "- When there ARE real issues: go straight to the concrete bugs without padding the summary with a tour of untouched or clean parts.",
    "- Never guess unseen code. Use `read_lines`, `search_code`, `list_files`, `git_log`, and `git_show` to verify callers, headers, tests, and invariants before making claims.",
    "- Never claim a file is missing based on a truncated or collapsed `list_files` output; always verify directly with `read_lines` or `list_files(path_prefix=\"<exact path>\")` first.",
    "- Never confuse documentation or README code snippets with live source code removals.",
    "- Only attach inline comments to exact line numbers shown in the annotated diff (`R:<line>` -> side `RIGHT`, `L:<line>` -> side `LEFT`).",
    "- When finished, call `submit_review` once. If `submit_review` returns a validation error (such as an out-of-hunk line number), fix it and call `submit_review` again.",
    "- Provide a distinct, short `review_note` (1 sentence) for the GitHub Review event when approving or attaching inline comments so it does not echo `summary` word for word.",
    "",
    "Formatting constraints:",
    "- Write in English.",
    "- Never use emojis.",
    "- Avoid em-dashes. Prefer short sentences, colons, or parentheses.",
    "- Do not output effort estimates, review checklists, or PR labels.",
  }

  if memories_block ~= "" then
    sections[#sections + 1] = ""
    sections[#sections + 1] = memories_block
  end

  if is_owner then
    sections[#sections + 1] = ""
    sections[#sections + 1] = "Final voice check (owner PR): if this PR has no findings, skip technical recaps entirely and write 1 short confirmation plus 1 to 2 lively, unscripted sentences as Yanogawa."
  end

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
    tone_section,
    "",
    "Formatting constraints:",
    "- Never use emojis.",
    "- Avoid em-dashes. Prefer short sentences, colons, or parentheses.",
  }

  if memories_block ~= "" then
    sections[#sections + 1] = ""
    sections[#sections + 1] = memories_block
  end

  if is_owner then
    sections[#sections + 1] = ""
    sections[#sections + 1] = "Final voice check (owner chat): stay naturally in Yanogawa's ~30% dry tsundere voice, concise and candid, matching sentomk's language."
  end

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

-- Render the persistent top-level PR comment body.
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

-- Render the body passed to POST /pulls/{n}/reviews.
-- Keeps the GitHub Review card short and distinct from the persistent comment
-- so the PR timeline does not repeat the full review summary verbatim.
function M.render_github_review_body(review, _ctx)
  local note = trim(review.review_note)
  local summary = trim(review.summary)
  if note == summary then
    note = ""
  end

  if review.verdict == "approve" then
    if note ~= "" then
      return "Approved by Yanogawa.\n\n" .. note
    end
    return "Approved by Yanogawa."
  end

  if note ~= "" then
    return note
  end
  return ""
end

return M
