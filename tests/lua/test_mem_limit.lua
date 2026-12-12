-- Verify per-state Lua VM hard memory cap (launched with YANOGAWA_LUA_MEM_LIMIT_BYTES=2097152).
local ok, err = pcall(function()
  local chunks = {}
  for i = 1, 20000 do
    chunks[i] = string.rep("A", 4096) .. tostring(i)
  end
  return #chunks
end)

assert(ok == false, "unbounded allocation must fail under hard Lua VM memory cap")
assert(
  type(err) == "string" and err:find("not enough memory", 1, true) ~= nil,
  "expected 'not enough memory' error, got: " .. tostring(err)
)

-- After GC reclaims the failed table, normal allocations must succeed again.
collectgarbage("collect")
local recovered = {}
for i = 1, 64 do
  recovered[i] = "ok-" .. tostring(i)
end
assert(#recovered == 64 and recovered[64] == "ok-64")

-- Native hunk descriptors share the same VM budget. The input itself fits.
local diff = require("diff")
local raw = "diff --git a/x b/x\n" .. ("@@ -1 +1 @@\n x\n"):rep(10000)
collectgarbage("collect")
local indexed, index_err = pcall(diff.parse, raw)
assert(not indexed and tostring(index_err):find("not enough memory", 1, true))
collectgarbage("collect")
local small = diff.parse("diff --git a/x b/x\n@@ -0,0 +1 @@\n+ok")
assert(diff.validate_comment(small, "x", 1, "RIGHT"))

print("lua memory limit tests ok")
