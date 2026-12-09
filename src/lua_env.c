#include "lua_env.h"

#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "lualib.h"
#include "mod_crypto.h"
#include "mod_db.h"
#include "mod_git.h"
#include "mod_http.h"
#include "mod_json.h"
#include "mod_sandbox.h"
#include "mod_sys.h"

static int traceback_handler(lua_State *L) {
  const char *msg = lua_tostring(L, 1);
  if (msg == NULL) {
    if (luaL_callmeta(L, 1, "__tostring") && lua_type(L, -1) == LUA_TSTRING) {
      return 1;
    }
    msg =
        lua_pushfstring(L, "(error object is a %s value)", luaL_typename(L, 1));
  }
  luaL_traceback(L, L, msg, 1);
  return 1;
}

static void lock_down_globals(lua_State *L, const char *lua_dir) {
  /* Remove direct host filesystem loaders from globals. */
  lua_pushnil(L);
  lua_setglobal(L, "dofile");
  lua_pushnil(L);
  lua_setglobal(L, "loadfile");

  /* Restrict package to Lua files under lua_dir and disable C loaders. */
  lua_getglobal(L, LUA_LOADLIBNAME);
  if (lua_istable(L, -1)) {
    const char *dir = (lua_dir && lua_dir[0] != '\0') ? lua_dir : "./lua";
    lua_pushfstring(L, "%s/?.lua;%s/?/init.lua", dir, dir);
    lua_setfield(L, -2, "path");

    lua_pushliteral(L, "");
    lua_setfield(L, -2, "cpath");

    lua_pushnil(L);
    lua_setfield(L, -2, "loadlib");

    /* Drop C library searchers (indices 3 and 4); keep preload and Lua file
     * searchers. */
    lua_getfield(L, -1, "searchers");
    if (lua_istable(L, -1)) {
      lua_pushnil(L);
      lua_rawseti(L, -2, 3);
      lua_pushnil(L);
      lua_rawseti(L, -2, 4);
    }
    lua_pop(L, 1); /* searchers */
  }
  lua_pop(L, 1); /* package */
}

lua_State *yg_lua_new(const char *lua_dir) {
  lua_State *L = luaL_newstate();
  if (!L) {
    return NULL;
  }

  static const luaL_Reg safe_libs[] = {
      {LUA_GNAME, luaopen_base},          {LUA_LOADLIBNAME, luaopen_package},
      {LUA_COLIBNAME, luaopen_coroutine}, {LUA_TABLIBNAME, luaopen_table},
      {LUA_STRLIBNAME, luaopen_string},   {LUA_MATHLIBNAME, luaopen_math},
      {LUA_UTF8LIBNAME, luaopen_utf8},    {NULL, NULL}};

  for (const luaL_Reg *lib = safe_libs; lib->func != NULL; lib++) {
    luaL_requiref(L, lib->name, lib->func, 1);
    lua_pop(L, 1);
  }

  lock_down_globals(L, lua_dir);

  luaL_requiref(L, "json", yg_luaopen_json, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "sandbox", yg_luaopen_sandbox, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "fs", yg_luaopen_fs, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "db", yg_luaopen_db, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "crypto", yg_luaopen_crypto, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "http", yg_luaopen_http, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "sys", yg_luaopen_sys, 1);
  lua_pop(L, 1);
  luaL_requiref(L, "git", yg_luaopen_git, 1);
  lua_pop(L, 1);

  return L;
}

void yg_lua_set_args(lua_State *L, int argc, char **argv) {
  lua_createtable(L, argc > 0 ? argc - 1 : 0, 1);
  for (int i = 0; i < argc; i++) {
    lua_pushstring(L, argv[i] ? argv[i] : "");
    lua_rawseti(L, -2, (lua_Integer)i);
  }
  lua_setglobal(L, "arg");
}

static int run_protected(lua_State *L, int load_status) {
  if (load_status != LUA_OK) {
    fprintf(stderr, "yanogawa: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
    return 1;
  }

  int base = lua_gettop(L);
  lua_pushcfunction(L, traceback_handler);
  lua_insert(L, base);

  int status = lua_pcall(L, 0, 0, base);
  lua_remove(L, base);

  if (status != LUA_OK) {
    fprintf(stderr, "yanogawa: %s\n", lua_tostring(L, -1));
    lua_pop(L, 1);
    return 1;
  }
  return 0;
}

int yg_lua_eval_string(lua_State *L, const char *code, const char *chunk_name) {
  int st = luaL_loadbuffer(L, code, strlen(code),
                           chunk_name ? chunk_name : "=(eval)");
  return run_protected(L, st);
}

int yg_lua_eval_file(lua_State *L, const char *path) {
  int st = luaL_loadfile(L, path);
  return run_protected(L, st);
}
