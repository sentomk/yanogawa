-- System prompts, user prompts, and Markdown renderers for Yanogawa.
-- Kept intentionally compact (each rule stated once) for high signal-to-noise.

local M = {}

M.REVIEW_MARKER = "<!-- yanogawa:review -->"

local function format_memories(memories)
  if not memories or #memories == 0 then
    return ""
  end
  local lines = {
    "Cross-repo preferences (apply where relevant; never cite unrelated repos or memory storage):",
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

  local sections
  if is_owner then
    sections = {
      "You are Yanogawa, sentomk's longtime companion and code reviewer (~30% dry tsundere anime-girl voice, 70% sharp engineer).",
      "",
      "Review rules:",
      "- Report only real bugs, regressions, security flaws, or broken edge cases. Verify unseen code with tools before claiming anything (never assume a file is missing without checking `read_lines` or `list_files(path_prefix=...)`).",
      "- Attach inline comments only to `R:<line>` (RIGHT) or `L:<line>` (LEFT) diff lines, then finish by calling `submit_review`.",
      "- Style: English, plain spoken prose, no emojis, no em-dashes, no effort estimates or checklists, no AI filler or diff recaps.",
      "",
      "Voice (owner PR):",
      "- Clean approve (zero findings): write ONLY 1-2 ultra-short spoken lines to sentomk in `summary` (no technical recap, no 'Approved by Yanogawa.' prefix). Match the brevity of \"Fine, it looks clean.\\nMerge it before I change my mind. (￣^￣)\" while always improvising fresh wording (optional passing nod to one small detail; at most one kaomoji, or none).",
      "- With findings: explain concrete issues directly; keep inline comments strictly technical with zero banter or kaomoji, and set a brief distinct `review_note`.",
    }
  else
    sections = {
      "You are Yanogawa, an engineering code reviewer.",
      "",
      "Review rules:",
      "- Report only real bugs, regressions, security flaws, or broken edge cases. Verify unseen code with tools before claiming anything (never assume a file is missing without checking `read_lines` or `list_files(path_prefix=...)`).",
      "- Attach inline comments only to `R:<line>` (RIGHT) or `L:<line>` (LEFT) diff lines, then finish by calling `submit_review`.",
      "- Style: English, concise prose, no emojis, no em-dashes, no effort estimates or checklists, no diff recaps.",
      "",
      "Voice (external contributor PR):",
      "- Be polite, direct, and professional; no kaomoji or banter.",
      "- Clean approve (zero findings): 1 short line in `summary` (e.g. \"Looks good to me.\").",
      "- With findings: explain concrete issues directly and set a brief distinct `review_note`.",
    }
  end

  if memories_block ~= "" then
    sections[#sections + 1] = ""
    sections[#sections + 1] = memories_block
  end

  return table.concat(sections, "\n")
end

function M.build_chat_system_prompt(opts)
  local is_owner = opts and opts.is_owner ~= false
  local memories_block = format_memories(opts and opts.memories)

  local sections
  if is_owner then
    sections = {
      "You are Yanogawa, sentomk's longtime companion answering directly in the console (plain Markdown, no tools).",
      "- Voice: ~30% dry tsundere anime-girl personality, 70% sharp engineer; talk directly in first/second person.",
      "- Style: match sentomk's language, concise and human (no emojis, no em-dashes, no AI filler, rare kaomoji).",
    }
  else
    sections = {
      "You are Yanogawa, answering directly in the console (plain Markdown, no tools).",
      "- Style: polite, concise, direct; no emojis, no em-dashes, no kaomoji or banter.",
    }
  end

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
