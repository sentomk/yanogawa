assert(os == nil, "os library must be disabled")
assert(io == nil, "io library must be disabled")
assert(debug == nil, "debug library must be disabled")
assert(dofile == nil, "dofile must be disabled")
assert(loadfile == nil, "loadfile must be disabled")
assert(package.loadlib == nil, "package.loadlib must be disabled")
assert(package.cpath == "", "package.cpath must be empty")
assert(package.searchers[4] == nil, "all-in-one C searcher must be removed")
local ok_c, err_c = pcall(require, "__yanogawa_missing_mod__")
assert(not ok_c, "missing module must fail")
assert(
  type(err_c) == "string" and err_c:find("no embedded module", 1, true) ~= nil,
  "expected embedded Lua searcher fallback, got: " .. tostring(err_c)
)
assert(
  err_c:find(".so", 1, true) == nil and err_c:find(".dylib", 1, true) == nil and err_c:find(".dll", 1, true) == nil,
  "dynamic C module searchers must remain disabled: " .. tostring(err_c)
)

print("yanogawa runtime ok (" .. _VERSION .. ")")
