-- yanogawa --file bench/diff.lua <patch> <parse|render|once> [byte-budget]
-- "once" runs the review's diff stages once for an external peak RSS sampler.
local diff = require("diff")
local path = assert(arg[1], "expected patch path")
local raw = assert(sys.read_file(path))
local phase = arg[2]
local opts = { max_bytes = tonumber(arg[3]) or 120000 }

local function review()
  local parsed = diff.parse(raw)
  local files = diff.summary(parsed)
  local text, omitted = diff.format_annotated(parsed, opts)
  return #files, #text, #omitted
end

if phase == "once" then
  print(review())
  return
end

local run
if phase == "parse" then
  run = function()
    return diff.parse(raw)
  end
elseif phase == "render" then
  local parsed = diff.parse(raw)
  run = function()
    return diff.format_annotated(parsed, opts)
  end
else
  error("expected parse, render, or once")
end

run()
collectgarbage("collect")
local start = sys.monotonic_ms()
local n, elapsed = 0, 0
repeat
  run()
  n = n + 1
  elapsed = sys.monotonic_ms() - start
until elapsed >= 200
print(string.format("%.6f", elapsed / n))
