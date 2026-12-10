-- Agentic PR code review orchestrator for Yanogawa.
-- Connects diff parsing, sandboxed read-only repository tools, SQLite
-- cross-repo memory visibility isolation, and OpenRouter's tool-use loop.

local diff = require("diff")
local github = require("github")
local llm = require("llm")
local prompts = require("prompts.yanogawa")
local schema = require("db.schema")
local worktree = require("worktree")

local M = {}

local function build_tool_definitions()
  return {
    {
      type = "function",
      ["function"] = {
        name = "read_lines",
        description = "Read a 1-based inclusive line range from a file inside the checked-out PR worktree.",
        parameters = {
          type = "object",
          properties = {
            path = { type = "string", description = "Repository-relative file path." },
            start_line = { type = "integer", description = "1-based start line (default 1)." },
            end_line = { type = "integer", description = "1-based inclusive end line (default start_line + 120)." },
          },
          required = json.array({ "path" }),
        },
      },
    },
    {
      type = "function",
      ["function"] = {
        name = "search_code",
        description = "Search for a regex or literal pattern across the checked-out PR worktree using ripgrep.",
        parameters = {
          type = "object",
          properties = {
            pattern = { type = "string", description = "Search pattern." },
            path_glob = { type = "string", description = "Optional glob filter (for example '*.c' or 'src/**')." },
            max_results = { type = "integer", description = "Maximum matches per file (1-50, default 20)." },
          },
          required = json.array({ "pattern" }),
        },
      },
    },
    {
      type = "function",
      ["function"] = {
        name = "list_files",
        description = "List tracked repository files, optionally filtered by a path prefix.",
        parameters = {
          type = "object",
          properties = {
            path_prefix = { type = "string", description = "Optional relative directory or file prefix." },
          },
        },
      },
    },
    {
      type = "function",
      ["function"] = {
        name = "git_log",
        description = "Show recent commit history, optionally scoped to a relative file or directory path.",
        parameters = {
          type = "object",
          properties = {
            path = { type = "string", description = "Optional repository-relative path." },
            limit = { type = "integer", description = "Number of commits (1-20, default 10)." },
          },
        },
      },
    },
    {
      type = "function",
      ["function"] = {
        name = "git_show",
        description = "Inspect a specific commit's stat and patch inside the checked-out repository.",
        parameters = {
          type = "object",
          properties = {
            rev = { type = "string", description = "Commit SHA or ref (for example 'HEAD' or 'HEAD~1')." },
            path = { type = "string", description = "Optional repository-relative path to filter." },
          },
          required = json.array({ "rev" }),
        },
      },
    },
    {
      type = "function",
      ["function"] = {
        name = "submit_review",
        description = "Submit the final structured PR review once inspection is complete.",
        parameters = {
          type = "object",
          properties = {
            verdict = {
              type = "string",
              enum = json.array({ "approve", "comment", "request_changes" }),
              description = "Final verdict. Use 'approve' when there are no blocking issues.",
            },
            summary = {
              type = "string",
              description = "PR review message in English. If there are issues, explain them directly. If approving with zero findings, write ONLY 1-2 ultra-short lines (no technical recap, no diff summary, no 'Approved by Yanogawa.' prefix). No emojis or em-dashes.",
            },
            review_note = {
              type = "string",
              description = "Optional short 1-sentence note for the GitHub Review event itself, phrased distinctly from summary so the timeline does not repeat the same text.",
            },
            comments = {
              type = "array",
              description = "Optional inline comments targeting exact diff hunk lines.",
              items = {
                type = "object",
                properties = {
                  path = { type = "string", description = "Relative file path present in the PR diff." },
                  line = { type = "integer", description = "1-based line number from R:<line> or L:<line> in the diff." },
                  side = {
                    type = "string",
                    enum = json.array({ "RIGHT", "LEFT" }),
                    description = "Diff side (default RIGHT).",
                  },
                  severity = {
                    type = "string",
                    enum = json.array({ "blocker", "high", "medium", "low" }),
                    description = "Issue severity.",
                  },
                  body = { type = "string", description = "Direct, actionable technical comment." },
                },
                required = json.array({ "path", "line", "body" }),
              },
            },
          },
          required = json.array({ "verdict", "summary" }),
        },
      },
    },
  }
end

local function number_lines(text, start_line)
  if text == "" then
    return "(empty range)"
  end
  local out = {}
  local ln = start_line
  for line in (text .. "\n"):gmatch("([^\n]*)\n") do
    if ln == start_line and text:sub(-1) ~= "\n" then
      out[#out + 1] = string.format("%5d | %s", ln, line)
    elseif not (ln > start_line and line == "" and #out > 0 and text:sub(-1) == "\n") then
      out[#out + 1] = string.format("%5d | %s", ln, line)
    end
    ln = ln + 1
  end
  return table.concat(out, "\n")
end

local function is_safe_arg(s)
  return type(s) == "string" and s ~= "" and s:sub(1, 1) ~= "-" and not s:find("[%c]")
end

local function make_handlers(wt_path, parsed_diff)
  return {
    read_lines = function(args)
      local path = args.path
      if type(path) ~= "string" or path == "" then
        return nil, "path must be a non-empty string"
      end
      local start_line = math.max(1, math.floor(tonumber(args.start_line) or 1))
      local end_line = tonumber(args.end_line)
      if end_line then
        end_line = math.floor(end_line)
      else
        end_line = start_line + 120
      end
      if end_line < start_line then
        return nil, "end_line must be >= start_line"
      end
      if end_line - start_line > 400 then
        end_line = start_line + 400
      end

      local content, err = fs.read_lines(wt_path, path, start_line, end_line, 32768)
      if not content then
        return nil, err
      end
      return number_lines(content, start_line)
    end,

    search_code = function(args)
      local pattern = args.pattern
      if type(pattern) ~= "string" or pattern == "" then
        return nil, "pattern must be a non-empty string"
      end
      local max_results = math.floor(tonumber(args.max_results) or 20)
      if max_results < 1 then
        max_results = 1
      elseif max_results > 50 then
        max_results = 50
      end

      local rg_argv = {
        "rg",
        "--no-heading",
        "--line-number",
        "--color=never",
        "--max-count",
        tostring(max_results),
      }
      if type(args.path_glob) == "string" and args.path_glob ~= "" then
        rg_argv[#rg_argv + 1] = "--glob"
        rg_argv[#rg_argv + 1] = args.path_glob
      end
      rg_argv[#rg_argv + 1] = "--"
      rg_argv[#rg_argv + 1] = pattern

      local res = sandbox.run(wt_path, rg_argv, {
        timeout_ms = 8000,
        max_output_bytes = 32768,
      })

      -- Fall back to `git grep` if ripgrep is unavailable in the environment.
      if not res or res.exit_code == 127 then
        local grep_argv = { "git", "grep", "-n", "-I", "-E", "--", pattern }
        if is_safe_arg(args.path_glob) then
          grep_argv[#grep_argv + 1] = args.path_glob
        end
        local gres, gerr = sandbox.run(wt_path, grep_argv, {
          timeout_ms = 8000,
          max_output_bytes = 32768,
        })
        if not gres then
          return nil, gerr
        end
        res = gres
      end

      if res.timed_out then
        return nil, "search timed out"
      end
      if res.exit_code == 1 or (res.exit_code == 0 and res.stdout == "") then
        return "No matches found."
      end
      if res.exit_code ~= 0 then
        return nil, "search failed: " .. (res.stderr ~= "" and res.stderr or ("exit " .. tostring(res.exit_code)))
      end
      local out = res.stdout
      if res.stdout_truncated then
        out = out .. "\n...(truncated)"
      end
      return out
    end,

    list_files = function(args)
      local prefix = type(args.path_prefix) == "string" and args.path_prefix or ""
      local argv = { "git", "ls-files" }
      if prefix ~= "" then
        if not is_safe_arg(prefix) then
          return nil, "invalid path_prefix"
        end
        argv[#argv + 1] = "--"
        argv[#argv + 1] = prefix
      end
      local res, err = sandbox.run(wt_path, argv, {
        timeout_ms = 8000,
        max_output_bytes = 262144,
      })
      if not res then
        return nil, err
      end
      if res.exit_code ~= 0 then
        return nil, "git ls-files failed: " .. res.stderr
      end

      -- When listing the full repository (no path_prefix), collapse vendored
      -- trees so root and first-party files are never truncated behind them.
      local vendor_dirs = {
        ["third_party"] = true,
        ["vendor"] = true,
        ["node_modules"] = true,
        ["deps"] = true,
        ["external"] = true,
      }
      local collapsed_counts = {}
      local files = {}
      local raw_total = 0

      for line in (res.stdout .. "\n"):gmatch("([^\n]*)\n") do
        if line ~= "" then
          raw_total = raw_total + 1
          local top = line:match("^([^/]+)/")
          if prefix == "" and top and vendor_dirs[top] then
            collapsed_counts[top] = (collapsed_counts[top] or 0) + 1
          else
            files[#files + 1] = line
          end
        end
      end
      if raw_total == 0 then
        return "(no matching files)"
      end

      -- Sort shallower paths first (root files first) so top-level configs are
      -- always immediately visible before deep subdirectories.
      local function path_depth(p)
        local _, n = p:gsub("/", "")
        return n
      end
      table.sort(files, function(a, b)
        local da, db = path_depth(a), path_depth(b)
        if da ~= db then
          return da < db
        end
        return a < b
      end)

      local cap = 300
      local out_lines = {}
      for i = 1, math.min(#files, cap) do
        out_lines[#out_lines + 1] = files[i]
      end

      local collapsed_keys = {}
      for k in pairs(collapsed_counts) do
        collapsed_keys[#collapsed_keys + 1] = k
      end
      table.sort(collapsed_keys)
      for i = 1, #collapsed_keys do
        local k = collapsed_keys[i]
        out_lines[#out_lines + 1] = string.format(
          "%s/ (%d files collapsed; pass path_prefix=\"%s/\" to list)",
          k, collapsed_counts[k], k
        )
      end

      local out = table.concat(out_lines, "\n")
      if #files > cap then
        out = out .. string.format("\n...(%d more files omitted; pass path_prefix to narrow)", #files - cap)
      end
      return out
    end,

    git_log = function(args)
      local limit = math.floor(tonumber(args.limit) or 10)
      if limit < 1 then
        limit = 1
      elseif limit > 20 then
        limit = 20
      end
      local argv = { "git", "log", "-n", tostring(limit), "--oneline" }
      if type(args.path) == "string" and args.path ~= "" then
        if not is_safe_arg(args.path) then
          return nil, "invalid path"
        end
        argv[#argv + 1] = "--"
        argv[#argv + 1] = args.path
      end
      local res, err = sandbox.run(wt_path, argv, {
        timeout_ms = 8000,
        max_output_bytes = 16384,
      })
      if not res then
        return nil, err
      end
      if res.exit_code ~= 0 then
        return nil, "git log failed: " .. res.stderr
      end
      return res.stdout ~= "" and res.stdout or "(no commits)"
    end,

    git_show = function(args)
      if not is_safe_arg(args.rev) or args.rev:find("%s") then
        return nil, "invalid rev"
      end
      local argv = { "git", "show", "--stat", "--patch", args.rev }
      if type(args.path) == "string" and args.path ~= "" then
        if not is_safe_arg(args.path) then
          return nil, "invalid path"
        end
        argv[#argv + 1] = "--"
        argv[#argv + 1] = args.path
      end
      local res, err = sandbox.run(wt_path, argv, {
        timeout_ms = 8000,
        max_output_bytes = 16384,
      })
      if not res then
        return nil, err
      end
      if res.exit_code ~= 0 then
        return nil, "git show failed: " .. res.stderr
      end
      local out = res.stdout
      if res.stdout_truncated then
        out = out .. "\n...(truncated)"
      end
      return out
    end,

    submit_review = function(args)
      local verdict = type(args.verdict) == "string" and args.verdict:lower() or ""
      if verdict ~= "approve" and verdict ~= "comment" and verdict ~= "request_changes" then
        return nil, "verdict must be one of 'approve', 'comment', or 'request_changes'"
      end
      if type(args.summary) ~= "string" or args.summary:match("^%s*$") then
        return nil, "summary must be a non-empty string"
      end

      local raw_comments = args.comments
      if raw_comments ~= nil and type(raw_comments) ~= "table" then
        return nil, "comments must be an array"
      end

      local validated = {}
      local errs = {}
      local has_blocking = false

      for i = 1, #(raw_comments or {}) do
        local c = raw_comments[i]
        if type(c) ~= "table" then
          errs[#errs + 1] = string.format("comment[%d] must be an object", i)
        else
          local side = type(c.side) == "string" and c.side:upper() or "RIGHT"
          local ok, verr = diff.validate_comment(parsed_diff, c.path, c.line, side)
          if not ok then
            errs[#errs + 1] = string.format("comment[%d]: %s", i, verr)
          elseif type(c.body) ~= "string" or c.body:match("^%s*$") then
            errs[#errs + 1] = string.format("comment[%d]: body must be non-empty", i)
          else
            local sev = type(c.severity) == "string" and c.severity:lower() or "medium"
            if sev ~= "blocker" and sev ~= "high" and sev ~= "medium" and sev ~= "low" then
              sev = "medium"
            end
            if sev == "blocker" or sev == "high" then
              has_blocking = true
            end
            validated[#validated + 1] = {
              path = c.path,
              line = math.floor(tonumber(c.line)),
              side = side,
              severity = sev,
              body = c.body,
            }
          end
        end
      end

      if #errs > 0 then
        return nil, "comment validation failed; fix and resubmit:\n- " .. table.concat(errs, "\n- ")
      end
      if verdict == "approve" and has_blocking then
        return nil, "verdict cannot be 'approve' when blocker or high severity findings exist"
      end

      local review_note = type(args.review_note) == "string" and args.review_note or ""
      return {
        verdict = verdict,
        summary = args.summary,
        review_note = review_note,
        comments = validated,
      }
    end,
  }
end

local function github_event_for_verdict(verdict)
  if verdict == "approve" then
    return "APPROVE"
  elseif verdict == "request_changes" then
    return "REQUEST_CHANGES"
  end
  return "COMMENT"
end

-- Run an agentic review for a PR (either remote GitHub or pre-supplied local inputs).
function M.run(opts)
  assert(type(opts) == "table", "opts must be a table")
  local cfg = assert(opts.cfg, "opts.cfg is required")
  local dry_run = opts.dry_run == true

  local gh = opts.github_client or github.new(cfg)
  local llm_client = opts.llm_client or llm.new(cfg)

  -- Manage DB connection (use caller's handle or open cfg.db_path).
  local conn = opts.db_conn
  local owns_conn = false
  if not conn and cfg.db_path and cfg.db_path ~= "" then
    local opened, db_err = db.open(cfg.db_path)
    if not opened then
      return nil, "failed to open DB: " .. tostring(db_err)
    end
    conn = opened
    owns_conn = true
  end

  local wt_handle = nil
  local function cleanup_resources()
    if wt_handle then
      wt_handle:cleanup()
      wt_handle = nil
    end
    if owns_conn and conn then
      conn:close()
      conn = nil
    end
  end

  if conn then
    local mig_ok, mig_err = schema.migrate(conn)
    if not mig_ok then
      cleanup_resources()
      return nil, "DB migration failed: " .. tostring(mig_err)
    end
  end

  -- 1. Acquire PR metadata, raw diff, and sandboxed worktree path.
  local pr = opts.pr
  local raw_diff = opts.raw_diff
  local wt_path = opts.worktree_path

  if not pr then
    if not opts.owner or not opts.repo or not opts.pr_number then
      cleanup_resources()
      return nil, "either opts.pr or (owner, repo, pr_number) must be provided"
    end
    local fetched_pr, pr_err = gh:get_pr(opts.owner, opts.repo, opts.pr_number, opts.installation_id)
    if not fetched_pr then
      cleanup_resources()
      return nil, pr_err
    end
    pr = fetched_pr
  end

  if not raw_diff then
    local fetched_diff, diff_err = gh:get_pr_diff(opts.owner, opts.repo, opts.pr_number, opts.installation_id)
    if not fetched_diff then
      cleanup_resources()
      return nil, diff_err
    end
    raw_diff = fetched_diff
  end

  if not wt_path then
    local token, tok_err = gh:get_installation_token(opts.installation_id)
    if not token then
      cleanup_resources()
      return nil, tok_err
    end
    local prepared, wt_err = worktree.prepare_github({
      owner = opts.owner,
      repo = opts.repo,
      pr_number = opts.pr_number,
      head_sha = pr.head and pr.head.sha,
      base_branch = pr.base and pr.base.ref,
      token = token,
      worktree_root = cfg.worktree_root,
    })
    if not prepared then
      cleanup_resources()
      return nil, wt_err
    end
    wt_handle = prepared
    wt_path = prepared.path
  end

  -- 2. Determine ownership and load visibility-scoped cross-repo memories.
  local author = (pr.user and pr.user.login) or ""
  local is_owner = opts.is_owner
  if is_owner == nil then
    is_owner = author:lower() == (cfg.owner or ""):lower()
  end

  local memories = {}
  if conn then
    local loaded, mem_err = schema.load_memories(conn, { is_owner = is_owner, limit = 50 })
    if loaded then
      memories = loaded
    else
      sys.log("WARN", "failed to load memories: " .. tostring(mem_err))
    end
  end

  -- 3. Parse diff and build annotated prompt.
  local parsed_diff = diff.parse(raw_diff)
  local file_summary = diff.summary(parsed_diff)
  local annotated_diff = diff.format_annotated(parsed_diff, { max_bytes = opts.diff_budget or 120000 })

  local model = opts.model or cfg.review_model
  local reasoning_effort = opts.reasoning_effort
  if reasoning_effort == nil then
    reasoning_effort = cfg.review_reasoning_effort
  end

  -- 4. Track run in pr_runs table.
  local run_id = nil
  local repo_full = (opts.owner and opts.repo) and (opts.owner .. "/" .. opts.repo) or "local"
  local head_sha = (pr.head and pr.head.sha) or "HEAD"
  local pr_num = tonumber(pr.number) or 0

  if conn and opts.record_run ~= false then
    local _, rid = conn:execute(
      "INSERT INTO pr_runs (repo, pr_number, head_sha, kind, status, model) VALUES (?, ?, ?, 'review', 'running', ?)",
      { repo_full, pr_num, head_sha, model }
    )
    run_id = rid
  end

  -- 5. Run OpenRouter agentic tool-use loop.
  local sys_prompt = prompts.build_review_system_prompt({
    is_owner = is_owner,
    memories = memories,
  })
  local user_prompt = prompts.build_review_user_prompt({
    pr = pr,
    file_summary = file_summary,
    annotated_diff = annotated_diff,
  })

  local loop_res, loop_err = llm_client:run_tool_loop({
    model = model,
    reasoning_effort = reasoning_effort,
    messages = {
      { role = "system", content = sys_prompt },
      { role = "user", content = user_prompt },
    },
    tools = build_tool_definitions(),
    handlers = make_handlers(wt_path, parsed_diff),
    terminal_tools = { submit_review = true },
    max_turns = opts.max_turns or 12,
  })

  if not loop_res then
    if conn and run_id then
      conn:execute(
        "UPDATE pr_runs SET status = 'failed', updated_at = unixepoch() WHERE id = ?",
        { run_id }
      )
    end
    cleanup_resources()
    return nil, loop_err
  end

  local review = loop_res.terminal_result
  if not review then
    -- Fallback if the model returned plain prose without calling submit_review.
    review = {
      verdict = "comment",
      summary = (loop_res.content and loop_res.content ~= "") and loop_res.content or "Review completed without findings.",
      comments = {},
    }
  end

  local render_ctx = {
    head_sha = head_sha,
    is_owner = is_owner,
  }
  local rendered_comment = prompts.render_review_comment(review, render_ctx)
  local github_review_body = prompts.render_github_review_body(review, render_ctx)

  -- 6. Publish to GitHub unless dry_run is enabled.
  local is_clean_approve = (review.verdict == "approve") and (#(review.comments or {}) == 0)
  local published_comment_id = nil
  local published_review = nil
  if not dry_run then
    if is_clean_approve then
      -- Clean first-pass approvals only post the GitHub APPROVE review card.
      -- If an earlier review round left a persistent comment, update it cleanly.
      local comment_res, cerr = gh:update_existing_persistent_comment(
        opts.owner, opts.repo, pr_num, prompts.REVIEW_MARKER, rendered_comment, opts.installation_id
      )
      if cerr then
        sys.log("WARN", "failed to check/update existing review comment: " .. tostring(cerr))
      elseif comment_res then
        published_comment_id = comment_res.id
      end
    else
      local comment_res, cerr = gh:upsert_persistent_comment(
        opts.owner, opts.repo, pr_num, prompts.REVIEW_MARKER, rendered_comment, opts.installation_id
      )
      if not comment_res then
        if conn and run_id then
          conn:execute("UPDATE pr_runs SET status = 'failed', updated_at = unixepoch() WHERE id = ?", { run_id })
        end
        cleanup_resources()
        return nil, "failed to publish review comment: " .. tostring(cerr)
      end
      published_comment_id = comment_res.id
    end

    local gh_inline = {}
    for i = 1, #(review.comments or {}) do
      local c = review.comments[i]
      gh_inline[i] = {
        path = c.path,
        line = c.line,
        side = c.side or "RIGHT",
        body = c.body,
      }
    end
    local should_submit_review = (review.verdict ~= "comment")
      or (#gh_inline > 0)
      or (github_review_body ~= "")
    if should_submit_review then
      local rev_res, rerr = gh:submit_review(
        opts.owner,
        opts.repo,
        pr_num,
        head_sha,
        github_event_for_verdict(review.verdict),
        github_review_body,
        gh_inline,
        opts.installation_id
      )
      if not rev_res then
        if conn and run_id then
          conn:execute("UPDATE pr_runs SET status = 'failed', updated_at = unixepoch() WHERE id = ?", { run_id })
        end
        cleanup_resources()
        return nil, "failed to submit GitHub review: " .. tostring(rerr)
      end
      published_review = rev_res
    end
  end

  if conn and run_id then
    conn:execute(
      [[
        UPDATE pr_runs
        SET status = 'completed',
            comment_id = ?,
            model = ?,
            input_tokens = ?,
            output_tokens = ?,
            updated_at = unixepoch()
        WHERE id = ?
      ]],
      {
        published_comment_id or db.null,
        loop_res.model or model,
        loop_res.usage.prompt_tokens,
        loop_res.usage.completion_tokens,
        run_id,
      }
    )
  end

  cleanup_resources()

  return {
    review = review,
    rendered_comment = rendered_comment,
    github_review_body = github_review_body,
    published_comment_id = published_comment_id,
    published_review = published_review,
    usage = loop_res.usage,
    turns = loop_res.turns,
    model = loop_res.model or model,
    is_owner = is_owner,
    memories_used = #memories,
    dry_run = dry_run,
  }
end

return M
