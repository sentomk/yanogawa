#ifndef YANOGAWA_LUA_ENV_H
#define YANOGAWA_LUA_ENV_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>

#include "lua.h"

/* Default per-state Lua VM memory cap (64 MiB). */
#define YG_LUA_DEFAULT_MEM_LIMIT (64u * 1024u * 1024u)

/*
 * Create a restricted Lua 5.5 state:
 * - Loads base, package (Lua-only), coroutine, table, string, math, and utf8.
 * - Omits io, os, debug, dofile, loadfile, and dynamic library loaders.
 * - Limits require() search paths to lua_dir (defaults to "./lua" when NULL).
 * - Enforces a per-state hard memory cap (default 64 MiB, overridable via
 *   YANOGAWA_LUA_MEM_LIMIT_BYTES).
 */
lua_State *yg_lua_new(const char *lua_dir);
lua_State *yg_lua_new_with_limit(const char *lua_dir, size_t max_bytes);

/* Close a Lua state created by yg_lua_new* and free its allocator budget. */
void yg_lua_close(lua_State *L);

/* Query current allocated bytes and configured hard limit for a Lua state. */
size_t yg_lua_mem_used(lua_State *L);
size_t yg_lua_mem_limit(lua_State *L);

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
