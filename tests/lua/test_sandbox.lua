local sb = require("sandbox")
local fs_mod = require("fs")
assert(sb == sandbox and fs_mod == fs)

-- Expects current repo root as worktree for basic read-only tests.
local wt = "."

-- 1. Allowed: reading files inside worktree via fs.read_lines
local content = assert(fs.read_lines(wt, "tests/lua/smoke.lua", 1, 2))
assert(content:find("assert(os == nil", 1, true) ~= nil, "expected line 1 of tests/lua/smoke.lua")

-- 2. Blocked: path traversal and absolute paths in fs.read_lines
local v1, e1 = fs.read_lines(wt, "../etc/passwd")
assert(v1 == nil and type(e1) == "string", "traversal must fail")

local v2, e2 = fs.read_lines(wt, "/etc/passwd")
assert(v2 == nil and type(e2) == "string", "absolute path must fail")

-- 3. Allowed: read-only command inside sandbox
local r_ok = assert(sandbox.run(wt, { "cat", "tests/lua/smoke.lua" }))
assert(r_ok.exit_code == 0, "cat inside worktree should succeed: " .. r_ok.stderr)
assert(r_ok.stdout:find("yanogawa runtime ok", 1, true) ~= nil)

-- 4. Blocked: reading host secret outside worktree
local r_esc = assert(sandbox.run(wt, { "cat", "/etc/hosts" }))
assert(r_esc.exit_code ~= 0, "reading /etc/hosts outside worktree must be blocked")

-- 5. Blocked: writing inside worktree
local r_wr = assert(sandbox.run(wt, { "sh", "-c", "echo hack > pwned.txt" }))
assert(r_wr.exit_code ~= 0, "writing to worktree must be blocked")

-- 6. Enforced: timeout kills sleeping process
local r_to = assert(sandbox.run(wt, { "sleep", "5" }, { timeout_ms = 200 }))
assert(r_to.timed_out == true, "sleep 5 with 200ms timeout must time out")

print("sandbox tests ok")
