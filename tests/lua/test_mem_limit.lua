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

print("lua memory limit tests ok")
