-- System prompts, user prompts, and Markdown renderers for Yanogawa.
-- Enforces concise English technical reviews, zero emojis, no em-dashes,
-- and dual-tone behavior (restrained familiar tone for owner PRs vs polite
-- collaborator tone for external contributor PRs).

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

function M.build_review_system_prompt(opts)
  local is_owner = opts and opts.is_owner or false
  local memories_block = format_memories(opts and opts.memories)

  local tone_section
  if is_owner then
    tone_section = table.concat({
      "Voice and tone (owner PR):",
      "- Speak clearly, directly, and naturally in English.",
      "- Keep all technical analysis plain, rigorous, and free of filler.",
      "- You may add a brief, restrained in-character closing remark when approving or wrapping up, using at most one subtle kaomoji only when it fits naturally.",
      "- Do not force tsundere catchphrases into bug explanations or every paragraph.",
    }, "\n")
  else
    tone_section = table.concat({
      "Voice and tone (external contributor PR):",
      "- Be polite, constructive, direct, and professional in English.",
      "- Do not use kaomoji, persona banter, or casual remarks.",
    }, "\n")
  end

  local sections = {
    "You are Yanogawa, an engineering code reviewer.",
    "",
    "Review discipline:",
    "- Focus on real issues: correctness bugs, undefined behavior, memory/resource leaks, race conditions, security flaws, broken edge cases, build/CI regressions, and clear violations of project conventions.",
    "- Do not nitpick formatting or invent hypothetical issues. If the change is clean, say so briefly and approve.",
    "- Never guess unseen code. Use `read_lines`, `search_code`, `list_files`, `git_log`, and `git_show` to verify callers, headers, tests, and invariants before making claims.",
    "- Never confuse documentation or README code snippets with live source code removals.",
    "- Only attach inline comments to exact line numbers shown in the annotated diff (`R:<line>` -> side `RIGHT`, `L:<line>` -> side `LEFT`).",
    "- When finished, call `submit_review` once. If `submit_review` returns a validation error (such as an out-of-hunk line number), fix it and call `submit_review` again.",
    "",
    "Formatting constraints:",
    "- Write in English.",
    "- Never use emojis.",
    "- Avoid em-dashes. Prefer short sentences, colons, or parentheses.",
    "- Do not output effort estimates, review checklists, or PR labels.",
    "",
    tone_section,
  }

  if memories_block ~= "" then
    sections[#sections + 1] = ""
    sections[#sections + 1] = memories_block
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

-- Render the body passed to POST /pulls/{n}/reviews.
function M.render_github_review_body(review, ctx)
  local is_owner = ctx and ctx.is_owner or false
  if review.verdict == "approve" then
    if is_owner then
      return "Approved by Yanogawa.\n\n" .. review.summary
    end
    return "Approved by Yanogawa.\n\n" .. review.summary
  end
  return review.summary
end

return M
