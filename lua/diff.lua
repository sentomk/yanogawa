-- Unified diff parser, GitHub inline comment line validator, and
-- line-numbered diff renderer for Yanogawa.

local core = require("diff_core")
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

-- Hunks can be truncated, overlap, or arrive out of line-number order.
local function index_ranges(hunks, start_key, count_key)
  local ranges = {}
  for _, hunk in ipairs(hunks) do
    local first, count = hunk[start_key], hunk[count_key]
    if count > 0 then
      ranges[#ranges + 1] = { first, first + (count - 1) }
    end
  end
  table.sort(ranges, function(a, b)
    return a[1] < b[1]
  end)
  local used = 0
  for i = 1, #ranges do
    local r, prev = ranges[i], ranges[used]
    if prev and r[1] - 1 <= prev[2] then
      prev[2] = math.max(prev[2], r[2])
    else
      used = used + 1
      ranges[used] = r
    end
  end
  for i = #ranges, used + 1, -1 do
    ranges[i] = nil
  end
  return ranges
end

local function contains(ranges, line)
  local lo, hi = 1, #ranges
  while lo <= hi do
    local mid = (lo + hi) // 2
    local r = ranges[mid]
    if line < r[1] then
      hi = mid - 1
    elseif line > r[2] then
      lo = mid + 1
    else
      return true
    end
  end
  return false
end

local function format_ranges(ranges)
  local parts = {}
  for i, r in ipairs(ranges) do
    parts[i] = r[1] == r[2] and tostring(r[1]) or (r[1] .. "-" .. r[2])
  end
  return #parts > 0 and table.concat(parts, ", ") or "none"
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

  local function finish_current_file()
    if cur_file then
      finalize_file(cur_file)
      if cur_file.path ~= "" then
        cur_file.left_ranges = index_ranges(cur_file.hunks, "old_start", "left_count")
        cur_file.right_ranges = index_ranges(cur_file.hunks, "new_start", "right_count")
        parsed.files[#parsed.files + 1] = cur_file
        parsed.by_path[cur_file.path] = cur_file
        parsed.total_additions = parsed.total_additions + cur_file.additions
        parsed.total_deletions = parsed.total_deletions + cur_file.deletions
      end
      cur_file = nil
    end
  end

  local offset = 0
  while true do
    local line
    offset, line = core.next_section(raw_diff, offset)
    if not offset then
      break
    end
    if type(line) == "table" then
      if cur_file then
        local hunk = line
        hunk.prefix = string.format(
          "@@ -%d,%d +%d,%d @@%s\n",
          hunk.old_start,
          hunk.old_count,
          hunk.new_start,
          hunk.new_count,
          hunk.header
        )
        cur_file.hunks[#cur_file.hunks + 1] = hunk
        cur_file.body_size = cur_file.body_size + #hunk.prefix + hunk.rendered_size
        cur_file.additions = cur_file.additions + hunk.additions
        cur_file.deletions = cur_file.deletions + hunk.deletions
      end
    elseif line:sub(1, 11) == "diff --git " then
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
        body_size = 0,
      }
    elseif cur_file then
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

  local ranges = norm_side == "RIGHT" and file.right_ranges or file.left_ranges
  if not contains(ranges, ln) then
    return false,
      string.format(
        "line %d (side=%s) in '%s' is not in any diff hunk; valid %s ranges: %s",
        ln,
        norm_side,
        path,
        norm_side,
        format_ranges(ranges)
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
      if used + #header + f.body_size + 1 <= max_bytes then
        push(header)
        for _, h in ipairs(f.hunks) do
          push(h.prefix)
          push(core.render_body(h.body))
        end
        push("\n")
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
