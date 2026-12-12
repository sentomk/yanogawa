#include "lua_env.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lualib.h"
#include "mod_crypto.h"
#include "mod_db.h"
#include "mod_diff.h"
#include "mod_git.h"
#include "mod_http.h"
#include "mod_json.h"
#include "mod_sandbox.h"
#include "mod_sys.h"

#if defined(YG_HAS_EMBEDDED_LUA)
#include "embedded_lua.h"

static int embedded_lua_searcher(lua_State *L) {
  const char *name = luaL_checkstring(L, 1);
  for (size_t i = 0; i < YG_EMBEDDED_LUA_COUNT; i++) {
    if (strcmp(yg_embedded_lua_mods[i].name, name) == 0) {
      int rc = luaL_loadbuffer(L, (const char *)yg_embedded_lua_mods[i].data,
                               yg_embedded_lua_mods[i].len,
                               yg_embedded_lua_mods[i].chunk_name);
      if (rc != LUA_OK) {
        return luaL_error(L, "error loading embedded module '%s':\n\t%s", name,
                          lua_tostring(L, -1));
      }
      lua_pushstring(L, yg_embedded_lua_mods[i].chunk_name);
      return 2;
    }
  }
  lua_pushfstring(L, "no embedded module '%s'", name);
  return 1;
}
#endif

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

    /* Replace C library searchers (indices 3 and 4): install embedded Lua
     * fallback at index 3 (after disk lua_dir searcher at index 2) and drop
     * index 4 so dynamic C modules can never be loaded. */
    lua_getfield(L, -1, "searchers");
    if (lua_istable(L, -1)) {
#if defined(YG_HAS_EMBEDDED_LUA)
      lua_pushcfunction(L, embedded_lua_searcher);
#else
      lua_pushnil(L);
#endif
      lua_rawseti(L, -2, 3);
      lua_pushnil(L);
      lua_rawseti(L, -2, 4);
    }
    lua_pop(L, 1); /* searchers */
  }
  lua_pop(L, 1); /* package */
}

typedef struct {
  size_t used;
  size_t limit;
} YgLuaMemBudget;

static void *capped_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
  YgLuaMemBudget *budget = (YgLuaMemBudget *)ud;
  /* When ptr == NULL, Lua passes an object type tag in osize, not byte size. */
  size_t old_bytes = (ptr == NULL) ? 0u : osize;

  if (nsize == 0) {
    if (ptr != NULL) {
      free(ptr);
      if (budget) {
        budget->used =
            (budget->used >= old_bytes) ? (budget->used - old_bytes) : 0u;
      }
    }
    return NULL;
  }

  if (budget && budget->limit > 0 && nsize > old_bytes) {
    size_t delta = nsize - old_bytes;
    if (delta > budget->limit || budget->used > budget->limit - delta) {
      return NULL;
    }
  }

  void *np = realloc(ptr, nsize);
  if (np == NULL) {
    return NULL;
  }

  if (budget) {
    if (nsize >= old_bytes) {
      budget->used += (nsize - old_bytes);
    } else {
      size_t shrunk = old_bytes - nsize;
      budget->used = (budget->used >= shrunk) ? (budget->used - shrunk) : 0u;
    }
  }
  return np;
}

static int lua_panic_handler(lua_State *L) {
  const char *msg = (lua_type(L, -1) == LUA_TSTRING)
                        ? lua_tostring(L, -1)
                        : "error object is not a string";
  fprintf(stderr, "PANIC: unprotected error in call to Lua API (%s)\n", msg);
  fflush(stderr);
  return 0;
}

static size_t resolve_default_mem_limit(void) {
  const char *env = getenv("YANOGAWA_LUA_MEM_LIMIT_BYTES");
  if (env && env[0] != '\0') {
    errno = 0;
    char *endp = NULL;
    unsigned long long v = strtoull(env, &endp, 10);
    if (errno == 0 && endp != env && *endp == '\0' && v >= 256u * 1024u &&
        v <= (unsigned long long)SIZE_MAX) {
      return (size_t)v;
    }
  }
  return YG_LUA_DEFAULT_MEM_LIMIT;
}

lua_State *yg_lua_new_with_limit(const char *lua_dir, size_t max_bytes) {
  YgLuaMemBudget *budget = calloc(1, sizeof(YgLuaMemBudget));
  if (!budget) {
    return NULL;
  }
  budget->used = 0;
  budget->limit = max_bytes;

  lua_State *L = lua_newstate(capped_alloc, budget, luaL_makeseed(NULL));
  if (!L) {
    free(budget);
    return NULL;
  }
  lua_atpanic(L, lua_panic_handler);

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
  luaL_requiref(L, "diff_core", yg_luaopen_diff_core, 0);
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

lua_State *yg_lua_new(const char *lua_dir) {
  return yg_lua_new_with_limit(lua_dir, resolve_default_mem_limit());
}

void yg_lua_close(lua_State *L) {
  if (!L) {
    return;
  }
  void *ud = NULL;
  lua_Alloc allocf = lua_getallocf(L, &ud);
  lua_close(L);
  if (allocf == capped_alloc && ud != NULL) {
    free(ud);
  }
}

size_t yg_lua_mem_used(lua_State *L) {
  if (!L) {
    return 0;
  }
  void *ud = NULL;
  if (lua_getallocf(L, &ud) == capped_alloc && ud != NULL) {
    return ((const YgLuaMemBudget *)ud)->used;
  }
  return 0;
}

size_t yg_lua_mem_limit(lua_State *L) {
  if (!L) {
    return 0;
  }
  void *ud = NULL;
  if (lua_getallocf(L, &ud) == capped_alloc && ud != NULL) {
    return ((const YgLuaMemBudget *)ud)->limit;
  }
  return 0;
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
