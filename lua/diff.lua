-- Unified diff parser, GitHub inline comment line validator, and
-- line-numbered diff renderer for Yanogawa.

local M = {}

local function unquote_git_path(s)
  if #s >= 2 and s:sub(1, 1) == '"' and s:sub(-1, -1) == '"' then
    s = s:sub(2, -2)
    s = s:gsub('\\"', '"'):gsub("\\\\", "\\")
  end
  return s
end

local function parse_header_path(raw, prefix)
  -- Strip optional trailing tab + timestamp metadata.
  local tab = raw:find("\t", 1, true)
  if tab then
    raw = raw:sub(1, tab - 1)
  end
  raw = unquote_git_path(raw)
  if raw == "/dev/null" then
    return nil
  end
  if prefix and raw:sub(1, #prefix) == prefix then
    return raw:sub(#prefix + 1)
  end
  return raw
end

local function parse_diff_git_line(line)
  -- Handle quoted or unquoted "diff --git a/foo b/bar" lines.
  local rest = line:sub(12) -- after "diff --git "
  local a, b
  if rest:sub(1, 1) == '"' then
    a, b = rest:match('^("(?:[^"\\]|\\.)*")%s+(.+)$')
    if not a then
      local qend = 2
      while qend <= #rest do
        local ch = rest:sub(qend, qend)
        if ch == "\\" then
          qend = qend + 2
        elseif ch == '"' then
          a = rest:sub(1, qend)
          b = rest:sub(qend + 1):gsub("^%s+", "")
          break
        else
          qend = qend + 1
        end
      end
    end
  else
    a, b = rest:match("^([^%s]+)%s+(.+)$")
  end
  if not a or not b then
    return nil, nil
  end
  return parse_header_path(a, "a/"), parse_header_path(b, "b/")
end

local function format_ranges(line_map)
  local nums = {}
  for ln in pairs(line_map) do
    nums[#nums + 1] = ln
  end
  table.sort(nums)
  if #nums == 0 then
    return "none"
  end

  local parts = {}
  local r_start = nums[1]
  local r_prev = nums[1]
  for i = 2, #nums do
    local n = nums[i]
    if n == r_prev + 1 then
      r_prev = n
    else
      if r_start == r_prev then
        parts[#parts + 1] = tostring(r_start)
      else
        parts[#parts + 1] = tostring(r_start) .. "-" .. tostring(r_prev)
      end
      r_start = n
      r_prev = n
    end
  end
  if r_start == r_prev then
    parts[#parts + 1] = tostring(r_start)
  else
    parts[#parts + 1] = tostring(r_start) .. "-" .. tostring(r_prev)
  end
  return table.concat(parts, ", ")
end

local function finalize_file(file)
  if not file then
    return
  end
  file.path = file.new_path or file.old_path or ""
  if file.is_new then
    file.status = "added"
  elseif file.is_deleted then
    file.status = "deleted"
  elseif file.is_renamed then
    file.status = "renamed"
  else
    file.status = "modified"
  end
end

function M.parse(raw_diff)
  local parsed = {
    files = {},
    by_path = {},
    total_additions = 0,
    total_deletions = 0,
  }
  if type(raw_diff) ~= "string" or raw_diff == "" then
    return parsed
  end

  local cur_file = nil
  local cur_hunk = nil
  local cur_old = 0
  local cur_new = 0
  local rem_old = 0
  local rem_new = 0

  local function finish_current_file()
    if cur_file then
      finalize_file(cur_file)
      if cur_file.path ~= "" then
        parsed.files[#parsed.files + 1] = cur_file
        parsed.by_path[cur_file.path] = cur_file
        parsed.total_additions = parsed.total_additions + cur_file.additions
        parsed.total_deletions = parsed.total_deletions + cur_file.deletions
      end
      cur_file = nil
      cur_hunk = nil
    end
  end

  local diff_text = raw_diff:sub(-1) == "\n" and raw_diff or (raw_diff .. "\n")
  for raw_line in diff_text:gmatch("([^\n]*)\n") do
    local line = raw_line:gsub("\r$", "")

    if line:sub(1, 11) == "diff --git " then
      finish_current_file()
      local old_p, new_p = parse_diff_git_line(line)
      cur_file = {
        old_path = old_p,
        new_path = new_p,
        path = new_p or old_p or "",
        status = "modified",
        is_new = false,
        is_deleted = false,
        is_renamed = false,
        is_binary = false,
        additions = 0,
        deletions = 0,
        hunks = {},
        left_lines = {},
        right_lines = {},
      }
      cur_hunk = nil
    elseif cur_file then
      local in_hunk = cur_hunk ~= nil and (rem_old > 0 or rem_new > 0)

      if line:sub(1, 3) == "@@ " then
        local os_s, oc_s, ns_s, nc_s, hdr = line:match("^@@ %-(%d+),?(%d*) %+(%d+),?(%d*) @@(.*)")
        if os_s and ns_s then
          local old_start = tonumber(os_s)
          local old_count = (oc_s == "" and 1) or tonumber(oc_s)
          local new_start = tonumber(ns_s)
          local new_count = (nc_s == "" and 1) or tonumber(nc_s)
          cur_hunk = {
            old_start = old_start,
            old_count = old_count,
            new_start = new_start,
            new_count = new_count,
            header = hdr or "",
            lines = {},
          }
          cur_file.hunks[#cur_file.hunks + 1] = cur_hunk
          cur_old = old_start
          cur_new = new_start
          rem_old = old_count
          rem_new = new_count
        end
      elseif in_hunk then
        local prefix = line:sub(1, 1)
        local content = line:sub(2)
        if prefix == "+" then
          cur_file.right_lines[cur_new] = "add"
          cur_file.additions = cur_file.additions + 1
          cur_hunk.lines[#cur_hunk.lines + 1] = {
            op = "+",
            old_line = nil,
            new_line = cur_new,
            text = content,
          }
          cur_new = cur_new + 1
          if rem_new > 0 then
            rem_new = rem_new - 1
          end
        elseif prefix == "-" then
          cur_file.left_lines[cur_old] = "del"
          cur_file.deletions = cur_file.deletions + 1
          cur_hunk.lines[#cur_hunk.lines + 1] = {
            op = "-",
            old_line = cur_old,
            new_line = nil,
            text = content,
          }
          cur_old = cur_old + 1
          if rem_old > 0 then
            rem_old = rem_old - 1
          end
        elseif prefix == " " or line == "" then
          cur_file.left_lines[cur_old] = "context"
          cur_file.right_lines[cur_new] = "context"
          cur_hunk.lines[#cur_hunk.lines + 1] = {
            op = " ",
            old_line = cur_old,
            new_line = cur_new,
            text = content,
          }
          cur_old = cur_old + 1
          cur_new = cur_new + 1
          if rem_old > 0 then
            rem_old = rem_old - 1
          end
          if rem_new > 0 then
            rem_new = rem_new - 1
          end
        elseif prefix == "\\" then
          cur_hunk.lines[#cur_hunk.lines + 1] = {
            op = "\\",
            text = line,
          }
        end
      else
        -- File metadata outside hunks.
        if line:sub(1, 14) == "new file mode " then
          cur_file.is_new = true
        elseif line:sub(1, 18) == "deleted file mode " then
          cur_file.is_deleted = true
        elseif line:sub(1, 12) == "rename from " then
          cur_file.is_renamed = true
          cur_file.old_path = unquote_git_path(line:sub(13))
        elseif line:sub(1, 10) == "rename to " then
          cur_file.is_renamed = true
          cur_file.new_path = unquote_git_path(line:sub(11))
        elseif line:sub(1, 13) == "Binary files " or line == "GIT binary patch" then
          cur_file.is_binary = true
        elseif line:sub(1, 4) == "--- " then
          cur_file.old_path = parse_header_path(line:sub(5), "a/")
        elseif line:sub(1, 4) == "+++ " then
          cur_file.new_path = parse_header_path(line:sub(5), "b/")
        end
      end
    end
  end

  finish_current_file()
  return parsed
end

-- Validate that a proposed GitHub inline review comment targets a real hunk
-- line so POST /pulls/{n}/reviews will not fail with HTTP 422.
function M.validate_comment(parsed, path, line, side)
  if type(path) ~= "string" or path == "" then
    return false, "comment path must be a non-empty string"
  end
  local file = parsed.by_path[path]
  if not file then
    return false, string.format("file '%s' is not present in the PR diff", path)
  end
  if file.is_binary then
    return false, string.format("file '%s' is binary and cannot receive inline comments", path)
  end

  local ln = tonumber(line)
  if not ln or ln < 1 or math.floor(ln) ~= ln then
    return false, string.format("invalid line number '%s' for '%s'", tostring(line), path)
  end

  local norm_side = (side or "RIGHT"):upper()
  if norm_side ~= "RIGHT" and norm_side ~= "LEFT" then
    return false, string.format("invalid side '%s' (must be RIGHT or LEFT)", tostring(side))
  end

  local line_map = norm_side == "RIGHT" and file.right_lines or file.left_lines
  if not line_map[ln] then
    return false,
      string.format(
        "line %d (side=%s) in '%s' is not in any diff hunk; valid %s ranges: %s",
        ln,
        norm_side,
        path,
        norm_side,
        format_ranges(line_map)
      )
  end
  return true
end

function M.summary(parsed)
  local out = {}
  for i = 1, #parsed.files do
    local f = parsed.files[i]
    out[i] = {
      path = f.path,
      status = f.status,
      additions = f.additions,
      deletions = f.deletions,
      binary = f.is_binary,
    }
  end
  return out
end

-- Render a line-numbered diff suitable for LLM prompts, respecting max_bytes.
function M.format_annotated(parsed, opts)
  opts = opts or {}
  local max_bytes = opts.max_bytes or 120000
  local parts = {}
  local used = 0
  local omitted = {}

  local function push(s)
    parts[#parts + 1] = s
    used = used + #s
  end

  for i = 1, #parsed.files do
    local f = parsed.files[i]
    local header = string.format("=== %s (%s, +%d/-%d) ===\n", f.path, f.status, f.additions, f.deletions)
    if f.is_binary then
      local block = header .. "[binary file omitted]\n\n"
      if used + #block <= max_bytes then
        push(block)
      else
        omitted[#omitted + 1] = f.path
      end
    else
      local fparts = { header }
      local flen = #header
      for h = 1, #f.hunks do
        local hk = f.hunks[h]
        local hhdr =
          string.format("@@ -%d,%d +%d,%d @@%s\n", hk.old_start, hk.old_count, hk.new_start, hk.new_count, hk.header)
        fparts[#fparts + 1] = hhdr
        flen = flen + #hhdr
        for l = 1, #hk.lines do
          local entry = hk.lines[l]
          local formatted
          if entry.op == "+" then
            formatted = string.format("R:%5d | +%s\n", entry.new_line, entry.text)
          elseif entry.op == "-" then
            formatted = string.format("L:%5d | -%s\n", entry.old_line, entry.text)
          elseif entry.op == " " then
            formatted = string.format("R:%5d |  %s\n", entry.new_line, entry.text)
          else
            formatted = string.format("        | %s\n", entry.text)
          end
          fparts[#fparts + 1] = formatted
          flen = flen + #formatted
        end
      end
      fparts[#fparts + 1] = "\n"
      flen = flen + 1

      if used + flen <= max_bytes then
        push(table.concat(fparts))
      else
        omitted[#omitted + 1] = f.path
      end
    end
  end

  if #omitted > 0 then
    push(
      "... diff budget reached; omitted files (inspect with read_lines / rg if needed): "
        .. table.concat(omitted, ", ")
        .. "\n"
    )
  end

  return table.concat(parts), omitted
end

return M
