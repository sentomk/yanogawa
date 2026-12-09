#ifndef YANOGAWA_MOD_SANDBOX_H
#define YANOGAWA_MOD_SANDBOX_H

#include "lua.h"

/*
 * Open the `sandbox` Lua module:
 * - sandbox.run(worktree_dir, argv [, opts]) -> result_table | nil, err
 *   opts: { timeout_ms = 10000, max_output_bytes = 2097152 }
 *   result_table: { exit_code, term_signal, timed_out, stdout, stderr,
 *                   stdout_truncated, stderr_truncated }
 */
int yg_luaopen_sandbox(lua_State *L);

/*
 * Open the `fs` Lua module:
 * - fs.read_lines(worktree_dir, rel_path [, start_line [, end_line [,
 * max_bytes]]])
 *   -> content_str | nil, err
 */
int yg_luaopen_fs(lua_State *L);

#endif
