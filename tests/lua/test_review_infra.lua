local diff = require("diff")
local worktree = require("worktree")

-- 1. Unified diff parsing and inline comment validation
do
  local sample_diff = table.concat({
    "diff --git a/src/foo.c b/src/foo.c",
    "index 1111111..2222222 100644",
    "--- a/src/foo.c",
    "+++ b/src/foo.c",
    "@@ -10,3 +10,4 @@ int foo(int x) {",
    "   int a = 1;",
    "-  return x;",
    "+  int b = x + a;",
    "+  return b;",
    " }",
    "@@ -40,2 +41,3 @@ void bar(void) {",
    "   nop();",
    "+  check();",
    " }",
    "diff --git a/lua/new.lua b/lua/new.lua",
    "new file mode 100644",
    "index 0000000..3333333",
    "--- /dev/null",
    "+++ b/lua/new.lua",
    "@@ -0,0 +1,2 @@",
    "+local M = {}",
    "+return M",
    "diff --git a/old.txt b/old.txt",
    "deleted file mode 100644",
    "index 4444444..0000000",
    "--- a/old.txt",
    "+++ /dev/null",
    "@@ -1,2 +0,0 @@",
    "-line1",
    "-line2",
    'diff --git "a/old name.c" "b/new name.c"',
    "similarity index 100%",
    "rename from old name.c",
    "rename to new name.c",
    "diff --git a/assets/logo.png b/assets/logo.png",
    "new file mode 100644",
    "Binary files /dev/null and b/assets/logo.png differ",
  }, "\n") .. "\n"

  local parsed = diff.parse(sample_diff)
  assert(#parsed.files == 5)
  assert(parsed.total_additions == 5)
  assert(parsed.total_deletions == 3)

  -- Valid RIGHT lines (context + additions in both hunks)
  assert(diff.validate_comment(parsed, "src/foo.c", 10, "RIGHT") == true)
  assert(diff.validate_comment(parsed, "src/foo.c", 11, "RIGHT") == true)
  assert(diff.validate_comment(parsed, "src/foo.c", 12, "RIGHT") == true)
  assert(diff.validate_comment(parsed, "src/foo.c", 42, "RIGHT") == true)

  -- Valid LEFT deleted line
  assert(diff.validate_comment(parsed, "src/foo.c", 11, "LEFT") == true)
  assert(diff.validate_comment(parsed, "old.txt", 2, "LEFT") == true)

  -- Invalid RIGHT line outside hunks gives actionable range hint
  local ok_out, err_out = diff.validate_comment(parsed, "src/foo.c", 25, "RIGHT")
  assert(ok_out == false and err_out:find("10-13, 41-43", 1, true) ~= nil, "unexpected err: " .. tostring(err_out))

  -- Deleted file has no RIGHT lines
  local ok_del, err_del = diff.validate_comment(parsed, "old.txt", 1, "RIGHT")
  assert(ok_del == false and err_del:find("none", 1, true) ~= nil)

  -- Binary file and unknown file rejected
  local ok_bin, err_bin = diff.validate_comment(parsed, "assets/logo.png", 1, "RIGHT")
  assert(ok_bin == false and err_bin:find("binary", 1, true) ~= nil)
  local ok_unk, err_unk = diff.validate_comment(parsed, "nope.c", 1, "RIGHT")
  assert(ok_unk == false and err_unk:find("not present", 1, true) ~= nil)

  -- Renamed path with spaces parsed properly
  assert(parsed.by_path["new name.c"] ~= nil)
  assert(parsed.by_path["new name.c"].status == "renamed")
  assert(parsed.by_path["new name.c"].old_path == "old name.c")

  -- Summary and annotated formatting
  local sum = diff.summary(parsed)
  assert(#sum == 5 and sum[1].path == "src/foo.c" and sum[1].additions == 3 and sum[1].deletions == 1)

  local full_text, full_omitted = diff.format_annotated(parsed, { max_bytes = 65536 })
  assert(#full_omitted == 0)
  assert(full_text:find("R:   11 | +  int b = x + a;", 1, true) ~= nil)
  assert(full_text:find("L:   11 | -  return x;", 1, true) ~= nil)

  local tight_text, tight_omitted = diff.format_annotated(parsed, { max_bytes = 250 })
  assert(#tight_omitted > 0)
  assert(tight_text:find("diff budget reached", 1, true) ~= nil)
end

-- A truncated hunk grants only observed lines. Keep its raw bytes alive
-- through GC and preserve whole-file omission at the exact budget boundary.
do
  local parsed = diff.parse(table.concat({
    "diff --git a/large b/large",
    "@@ -30,8 +40,9 @@ suffix",
    "-old",
    "\\ No newline at end of file",
    "+new",
    " context",
    "@@ -2 +3 @@",
    " first",
    "diff --git a/tiny b/tiny",
    "@@ -0,0 +1 @@",
    "+x",
  }, "\r\n"))
  collectgarbage("collect")
  local ok, err = diff.validate_comment(parsed, "large", 42, "RIGHT")
  assert(not ok and err:find("3, 40-41", 1, true))
  assert(diff.validate_comment(parsed, "large", 31, "LEFT"))
  local large = "=== large (modified, +1/-1) ===\n@@ -30,8 +40,9 @@ suffix\n"
    .. "L:   30 | -old\n        | \\ No newline at end of file\nR:   40 | +new\nR:   41 |  context\n"
    .. "@@ -2,1 +3,1 @@\nR:    3 |  first\n\n"
  local tiny = "=== tiny (modified, +1/-0) ===\n@@ -0,0 +1,1 @@\nR:    1 | +x\n\n"
  local both, omitted = diff.format_annotated(parsed, { max_bytes = #large + #tiny })
  assert(both == large .. tiny and #omitted == 0)
  local capped, skipped = diff.format_annotated(parsed, { max_bytes = #large - 1 })
  assert(#skipped == 1 and skipped[1] == "large")
  assert(capped == tiny .. "... diff budget reached; omitted files (inspect with read_lines / rg if needed): large\n")
end

-- 2. Host git safety guards + self-contained sandboxed checkout
do
  local bad1, berr1 = git.remove_dir("/")
  assert(bad1 == nil and berr1:find("unsafe", 1, true) ~= nil)
  local bad2, berr2 = git.remove_dir("/tmp")
  assert(bad2 == nil and berr2:find("unsafe", 1, true) ~= nil)

  local wt_root = "/tmp/yanogawa-wt-test"
  local saved_path = nil

  do
    local wt <close> = assert(worktree.prepare_local({
      repo_path = ".",
      ref = "HEAD",
      worktree_root = wt_root,
    }))
    saved_path = wt.path
    assert(git.path_exists(saved_path) == true)

    -- fs.read_lines works on the checkout
    local header = assert(fs.read_lines(wt.path, "src/lua_env.h", 1, 2))
    assert(header:find("#ifndef YANOGAWA_LUA_ENV_H", 1, true) ~= nil)

    -- Self-contained .git works inside the read-only OS sandbox
    local r_log = assert(sandbox.run(wt.path, { "git", "log", "-n", "1", "--oneline" }))
    assert(r_log.exit_code == 0, "git log inside sandbox failed: " .. r_log.stderr)
    assert(#r_log.stdout > 0)

    -- Host origin URL was stripped from the sandboxed clone
    local r_rem = assert(sandbox.run(wt.path, { "git", "remote", "-v" }))
    assert(r_rem.exit_code == 0 and r_rem.stdout == "", "origin remote should be stripped")

    -- Sandbox still blocks writes inside the checkout
    local r_wr = assert(sandbox.run(wt.path, { "sh", "-c", "echo hack > pwned.txt" }))
    assert(r_wr.exit_code ~= 0)
  end

  -- <close> automatically deleted the temporary checkout
  assert(git.path_exists(saved_path) == false, "worktree directory should be cleaned up on close")
  assert(git.remove_dir(wt_root) == true)
end

print("review infra tests ok")
