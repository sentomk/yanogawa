#include "mod_sandbox.h"

#include <stdlib.h>

#include "lauxlib.h"
#include "sandbox/sandbox.h"

#define YG_FS_DEFAULT_MAX_BYTES (256u * 1024u)

static int l_sandbox_run(lua_State *L) {
  const char *worktree_dir = luaL_checkstring(L, 1);
  luaL_checktype(L, 2, LUA_TTABLE);

  lua_Integer argc = (lua_Integer)lua_rawlen(L, 2);
  if (argc <= 0 || argc > 128) {
    lua_pushnil(L);
    lua_pushliteral(L, "argv must contain between 1 and 128 strings");
    return 2;
  }

  const char **argv = calloc((size_t)argc + 1, sizeof(char *));
  if (!argv) {
    lua_pushnil(L);
    lua_pushliteral(L, "out of memory allocating argv");
    return 2;
  }

  for (lua_Integer i = 1; i <= argc; i++) {
    lua_rawgeti(L, 2, i);
    if (lua_type(L, -1) != LUA_TSTRING) {
      lua_pop(L, 1);
      free(argv);
      lua_pushnil(L);
      lua_pushliteral(L, "all argv entries must be strings");
      return 2;
    }
    argv[i - 1] = lua_tostring(L, -1);
    lua_pop(L, 1);
  }
  argv[argc] = NULL;

  YgSandboxOpts opts = {
      .worktree_dir = worktree_dir,
      .argv = argv,
      .timeout_ms = YG_SANDBOX_DEFAULT_TIMEOUT_MS,
      .max_output_bytes = YG_SANDBOX_DEFAULT_MAX_OUTPUT,
  };

  if (lua_istable(L, 3)) {
    lua_getfield(L, 3, "timeout_ms");
    if (lua_isinteger(L, -1)) {
      lua_Integer v = lua_tointeger(L, -1);
      if (v > 0)
        opts.timeout_ms = (uint32_t)v;
    }
    lua_pop(L, 1);

    lua_getfield(L, 3, "max_output_bytes");
    if (lua_isinteger(L, -1)) {
      lua_Integer v = lua_tointeger(L, -1);
      if (v > 0)
        opts.max_output_bytes = (size_t)v;
    }
    lua_pop(L, 1);
  }

  YgSandboxResult res;
  bool ok = yg_sandbox_run(&opts, &res);
  free(argv);

  if (!ok) {
    lua_pushnil(L);
    lua_pushstring(L, res.err[0] ? res.err : "sandbox execution failed");
    yg_sandbox_result_free(&res);
    return 2;
  }

  lua_createtable(L, 0, 7);
  lua_pushinteger(L, res.exit_code);
  lua_setfield(L, -2, "exit_code");
  lua_pushinteger(L, res.term_signal);
  lua_setfield(L, -2, "term_signal");
  lua_pushboolean(L, res.timed_out ? 1 : 0);
  lua_setfield(L, -2, "timed_out");
  lua_pushlstring(L, res.stdout_data ? res.stdout_data : "", res.stdout_len);
  lua_setfield(L, -2, "stdout");
  lua_pushlstring(L, res.stderr_data ? res.stderr_data : "", res.stderr_len);
  lua_setfield(L, -2, "stderr");
  lua_pushboolean(L, res.stdout_truncated ? 1 : 0);
  lua_setfield(L, -2, "stdout_truncated");
  lua_pushboolean(L, res.stderr_truncated ? 1 : 0);
  lua_setfield(L, -2, "stderr_truncated");

  yg_sandbox_result_free(&res);
  return 1;
}

static int l_fs_read_lines(lua_State *L) {
  const char *worktree_dir = luaL_checkstring(L, 1);
  const char *rel_path = luaL_checkstring(L, 2);
  lua_Integer start_line = luaL_optinteger(L, 3, 1);
  lua_Integer end_line = luaL_optinteger(L, 4, 0);
  lua_Integer max_bytes =
      luaL_optinteger(L, 5, (lua_Integer)YG_FS_DEFAULT_MAX_BYTES);

  if (start_line < 1 || end_line < 0 || max_bytes <= 0) {
    lua_pushnil(L);
    lua_pushliteral(L, "invalid line range or max_bytes");
    return 2;
  }

  char *buf = NULL;
  size_t len = 0;
  char err[256];
  err[0] = '\0';

  if (!yg_fs_read_lines(worktree_dir, rel_path, (size_t)start_line,
                        (size_t)end_line, (size_t)max_bytes, &buf, &len, err,
                        sizeof(err))) {
    lua_pushnil(L);
    lua_pushstring(L, err[0] ? err : "fs.read_lines failed");
    return 2;
  }

  lua_pushlstring(L, buf ? buf : "", len);
  free(buf);
  return 1;
}

int yg_luaopen_sandbox(lua_State *L) {
  static const luaL_Reg funcs[] = {
      {"run", l_sandbox_run},
      {NULL, NULL},
  };
  luaL_newlib(L, funcs);
  return 1;
}

int yg_luaopen_fs(lua_State *L) {
  static const luaL_Reg funcs[] = {
      {"read_lines", l_fs_read_lines},
      {NULL, NULL},
  };
  luaL_newlib(L, funcs);
  return 1;
}
