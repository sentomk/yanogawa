#ifndef YANOGAWA_MOD_GIT_H
#define YANOGAWA_MOD_GIT_H

#include "lua.h"

/*
 * Open the `git` Lua module for trusted host-side repository/worktree setup:
 * - git.exec(cwd, args [, opts]) -> result_table | nil, err
 *   Executes the `git` binary directly (no shell), optionally injecting an
 *   ephemeral HTTP header via GIT_CONFIG_COUNT env vars (never written to disk).
 *   opts: { timeout_ms = 120000, max_output_bytes = 2097152,
 *           http_host = "https://github.com/", extra_header = "Authorization: ..." }
 *   result_table: { exit_code, term_signal, timed_out, stdout, stderr,
 *                   stdout_truncated, stderr_truncated }
 * - git.mkdir_p(path) -> true | nil, err
 * - git.remove_dir(path) -> true | nil, err
 * - git.path_exists(path) -> boolean
 */
int yg_luaopen_git(lua_State *L);

#endif
