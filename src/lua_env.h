#ifndef YANOGAWA_LUA_ENV_H
#define YANOGAWA_LUA_ENV_H

#ifdef __cplusplus
extern "C" {
#endif

#include "lua.h"

/*
 * Create a restricted Lua 5.5 state:
 * - Loads base, package (Lua-only), coroutine, table, string, math, and utf8.
 * - Omits io, os, debug, dofile, loadfile, and dynamic library loaders.
 * - Limits require() search paths to lua_dir (defaults to "./lua" when NULL).
 */
lua_State *yg_lua_new(const char *lua_dir);

/* Populate the global `arg` table (arg[0] = prog, arg[1..argc-1] = args). */
void yg_lua_set_args(lua_State *L, int argc, char **argv);

/* Evaluate a Lua chunk or file with traceback reporting. Returns 0 on success.
 */
int yg_lua_eval_string(lua_State *L, const char *code, const char *chunk_name);
int yg_lua_eval_file(lua_State *L, const char *path);

#ifdef __cplusplus
}
#endif

#endif
