#include "mod_db.h"

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "lauxlib.h"
#include "sqlite3.h"

#define YG_DB_MT "yanogawa.db"
#define YG_DB_DEFAULT_BUSY_TIMEOUT_MS 5000

static char yg_db_null_sentinel;

typedef struct {
  sqlite3 *db;
} YgDbConn;

static YgDbConn *check_conn(lua_State *L, int idx) {
  return (YgDbConn *)luaL_checkudata(L, idx, YG_DB_MT);
}

static int push_sqlite_err(lua_State *L, sqlite3 *db, const char *fallback) {
  lua_pushnil(L);
  const char *msg = db ? sqlite3_errmsg(db) : NULL;
  lua_pushstring(L, (msg && msg[0] != '\0') ? msg : fallback);
  return 2;
}

static bool is_null_sentinel(lua_State *L, int idx) {
  return lua_type(L, idx) == LUA_TLIGHTUSERDATA &&
         lua_touserdata(L, idx) == (void *)&yg_db_null_sentinel;
}

static bool bind_value(lua_State *L, sqlite3_stmt *stmt, int param_idx,
                       int val_idx, char *err, size_t err_cap) {
  int t = lua_type(L, val_idx);
  int rc = SQLITE_OK;

  if (t == LUA_TNIL || is_null_sentinel(L, val_idx)) {
    rc = sqlite3_bind_null(stmt, param_idx);
  } else if (t == LUA_TBOOLEAN) {
    rc = sqlite3_bind_int64(stmt, param_idx,
                            lua_toboolean(L, val_idx) ? 1 : 0);
  } else if (t == LUA_TNUMBER) {
    if (lua_isinteger(L, val_idx)) {
      rc = sqlite3_bind_int64(stmt, param_idx,
                              (sqlite3_int64)lua_tointeger(L, val_idx));
    } else {
      rc = sqlite3_bind_double(stmt, param_idx,
                               (double)lua_tonumber(L, val_idx));
    }
  } else if (t == LUA_TSTRING) {
    size_t len = 0;
    const char *s = lua_tolstring(L, val_idx, &len);
    rc = sqlite3_bind_text64(stmt, param_idx, s, (sqlite3_uint64)len,
                             SQLITE_TRANSIENT, SQLITE_UTF8);
  } else {
    snprintf(err, err_cap, "unsupported SQL parameter type '%s' at index %d",
             lua_typename(L, t), param_idx);
    return false;
  }

  if (rc != SQLITE_OK) {
    snprintf(err, err_cap, "failed to bind parameter %d: %s", param_idx,
             sqlite3_errstr(rc));
    return false;
  }
  return true;
}

static bool bind_params(lua_State *L, sqlite3_stmt *stmt, int params_idx,
                        char *err, size_t err_cap) {
  int count = sqlite3_bind_parameter_count(stmt);
  if (count == 0) {
    return true;
  }
  if (lua_isnoneornil(L, params_idx)) {
    snprintf(err, err_cap, "statement expects %d parameter(s), got none",
             count);
    return false;
  }
  if (!lua_istable(L, params_idx)) {
    snprintf(err, err_cap, "SQL parameters must be passed as a table");
    return false;
  }

  for (int i = 1; i <= count; i++) {
    const char *name = sqlite3_bind_parameter_name(stmt, i);
    bool pushed = false;

    if (name != NULL && (name[0] == ':' || name[0] == '@' || name[0] == '$') &&
        name[1] != '\0') {
      lua_getfield(L, params_idx, name + 1);
      pushed = true;
    }
    if (!pushed) {
      lua_rawgeti(L, params_idx, i);
    }

    bool ok = bind_value(L, stmt, i, lua_gettop(L), err, err_cap);
    lua_pop(L, 1);
    if (!ok) {
      return false;
    }
  }
  return true;
}

static void push_column_value(lua_State *L, sqlite3_stmt *stmt, int col) {
  int col_type = sqlite3_column_type(stmt, col);
  switch (col_type) {
  case SQLITE_INTEGER:
    lua_pushinteger(L, (lua_Integer)sqlite3_column_int64(stmt, col));
    break;
  case SQLITE_FLOAT:
    lua_pushnumber(L, (lua_Number)sqlite3_column_double(stmt, col));
    break;
  case SQLITE_TEXT: {
    const unsigned char *text = sqlite3_column_text(stmt, col);
    int len = sqlite3_column_bytes(stmt, col);
    lua_pushlstring(L, text ? (const char *)text : "", (size_t)len);
    break;
  }
  case SQLITE_BLOB: {
    const void *blob = sqlite3_column_blob(stmt, col);
    int len = sqlite3_column_bytes(stmt, col);
    lua_pushlstring(L, blob ? (const char *)blob : "", (size_t)len);
    break;
  }
  case SQLITE_NULL:
  default:
    lua_pushnil(L);
    break;
  }
}

static void push_row_table(lua_State *L, sqlite3_stmt *stmt, int col_count) {
  lua_createtable(L, 0, col_count);
  for (int col = 0; col < col_count; col++) {
    const char *name = sqlite3_column_name(stmt, col);
    if (!name) {
      continue;
    }
    push_column_value(L, stmt, col);
    lua_setfield(L, -2, name);
  }
}

static bool exec_pragma(sqlite3 *db, const char *sql, char *err,
                        size_t err_cap) {
  char *errmsg = NULL;
  int rc = sqlite3_exec(db, sql, NULL, NULL, &errmsg);
  if (rc != SQLITE_OK) {
    snprintf(err, err_cap, "%s", errmsg ? errmsg : sqlite3_errmsg(db));
    sqlite3_free(errmsg);
    return false;
  }
  return true;
}

static int l_db_open(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);

  int busy_timeout_ms = YG_DB_DEFAULT_BUSY_TIMEOUT_MS;
  bool enable_wal = true;
  bool enable_fk = true;

  if (lua_istable(L, 2)) {
    lua_getfield(L, 2, "busy_timeout_ms");
    if (lua_isinteger(L, -1)) {
      lua_Integer v = lua_tointeger(L, -1);
      if (v >= 0) {
        busy_timeout_ms = (int)v;
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 2, "wal");
    if (lua_isboolean(L, -1)) {
      enable_wal = lua_toboolean(L, -1) != 0;
    }
    lua_pop(L, 1);

    lua_getfield(L, 2, "foreign_keys");
    if (lua_isboolean(L, -1)) {
      enable_fk = lua_toboolean(L, -1) != 0;
    }
    lua_pop(L, 1);
  }

  sqlite3 *db = NULL;
  int flags =
      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX;
  int rc = sqlite3_open_v2(path, &db, flags, NULL);
  if (rc != SQLITE_OK) {
    int nret = push_sqlite_err(L, db, "sqlite3_open_v2 failed");
    if (db) {
      sqlite3_close(db);
    }
    return nret;
  }

  sqlite3_busy_timeout(db, busy_timeout_ms);

  char err[256];
  if (enable_fk && !exec_pragma(db, "PRAGMA foreign_keys = ON;", err,
                                sizeof(err))) {
    sqlite3_close(db);
    lua_pushnil(L);
    lua_pushstring(L, err);
    return 2;
  }

  /* Skip WAL on in-memory databases where journal_mode stays MEMORY. */
  if (enable_wal && strcmp(path, ":memory:") != 0 && path[0] != '\0') {
    if (!exec_pragma(db, "PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL;",
                     err, sizeof(err))) {
      sqlite3_close(db);
      lua_pushnil(L);
      lua_pushstring(L, err);
      return 2;
    }
  }

  YgDbConn *conn = (YgDbConn *)lua_newuserdatauv(L, sizeof(YgDbConn), 0);
  conn->db = db;
  luaL_setmetatable(L, YG_DB_MT);
  return 1;
}

static int l_conn_close(lua_State *L) {
  YgDbConn *conn = check_conn(L, 1);
  if (conn->db != NULL) {
    sqlite3_close_v2(conn->db);
    conn->db = NULL;
  }
  lua_pushboolean(L, 1);
  return 1;
}

static int l_conn_is_open(lua_State *L) {
  YgDbConn *conn = check_conn(L, 1);
  lua_pushboolean(L, conn->db != NULL ? 1 : 0);
  return 1;
}

static int l_conn_exec(lua_State *L) {
  YgDbConn *conn = check_conn(L, 1);
  const char *sql = luaL_checkstring(L, 2);
  if (!conn->db) {
    lua_pushnil(L);
    lua_pushliteral(L, "database connection is closed");
    return 2;
  }

  char *errmsg = NULL;
  int rc = sqlite3_exec(conn->db, sql, NULL, NULL, &errmsg);
  if (rc != SQLITE_OK) {
    lua_pushnil(L);
    lua_pushstring(L, errmsg ? errmsg : sqlite3_errmsg(conn->db));
    sqlite3_free(errmsg);
    return 2;
  }

  lua_pushboolean(L, 1);
  return 1;
}

static int l_conn_execute(lua_State *L) {
  YgDbConn *conn = check_conn(L, 1);
  size_t sql_len = 0;
  const char *sql = luaL_checklstring(L, 2, &sql_len);
  if (!conn->db) {
    lua_pushnil(L);
    lua_pushliteral(L, "database connection is closed");
    return 2;
  }
  if (sql_len > (size_t)INT_MAX) {
    lua_pushnil(L);
    lua_pushliteral(L, "SQL statement too large");
    return 2;
  }

  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(conn->db, sql, (int)sql_len, &stmt, NULL);
  if (rc != SQLITE_OK) {
    return push_sqlite_err(L, conn->db, "sqlite3_prepare_v2 failed");
  }
  if (!stmt) {
    lua_pushinteger(L, 0);
    lua_pushinteger(L, (lua_Integer)sqlite3_last_insert_rowid(conn->db));
    return 2;
  }

  char err[256];
  if (!bind_params(L, stmt, 3, err, sizeof(err))) {
    sqlite3_finalize(stmt);
    lua_pushnil(L);
    lua_pushstring(L, err);
    return 2;
  }

  do {
    rc = sqlite3_step(stmt);
  } while (rc == SQLITE_ROW);

  if (rc != SQLITE_DONE) {
    sqlite3_finalize(stmt);
    return push_sqlite_err(L, conn->db, "sqlite3_step failed");
  }

  sqlite3_finalize(stmt);
  lua_pushinteger(L, (lua_Integer)sqlite3_changes64(conn->db));
  lua_pushinteger(L, (lua_Integer)sqlite3_last_insert_rowid(conn->db));
  return 2;
}

static int run_query(lua_State *L, bool single_row) {
  YgDbConn *conn = check_conn(L, 1);
  size_t sql_len = 0;
  const char *sql = luaL_checklstring(L, 2, &sql_len);
  if (!conn->db) {
    lua_pushnil(L);
    lua_pushliteral(L, "database connection is closed");
    return 2;
  }
  if (sql_len > (size_t)INT_MAX) {
    lua_pushnil(L);
    lua_pushliteral(L, "SQL statement too large");
    return 2;
  }

  sqlite3_stmt *stmt = NULL;
  int rc = sqlite3_prepare_v2(conn->db, sql, (int)sql_len, &stmt, NULL);
  if (rc != SQLITE_OK) {
    return push_sqlite_err(L, conn->db, "sqlite3_prepare_v2 failed");
  }
  if (!stmt) {
    if (single_row) {
      lua_pushnil(L);
    } else {
      lua_newtable(L);
    }
    return 1;
  }

  char err[256];
  if (!bind_params(L, stmt, 3, err, sizeof(err))) {
    sqlite3_finalize(stmt);
    lua_pushnil(L);
    lua_pushstring(L, err);
    return 2;
  }

  int col_count = sqlite3_column_count(stmt);
  if (single_row) {
    rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
      push_row_table(L, stmt, col_count);
      sqlite3_finalize(stmt);
      return 1;
    }
    if (rc == SQLITE_DONE) {
      sqlite3_finalize(stmt);
      lua_pushnil(L);
      return 1;
    }
    sqlite3_finalize(stmt);
    return push_sqlite_err(L, conn->db, "sqlite3_step failed");
  }

  lua_newtable(L);
  lua_Integer row_idx = 1;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    push_row_table(L, stmt, col_count);
    lua_rawseti(L, -2, row_idx++);
  }

  if (rc != SQLITE_DONE) {
    lua_pop(L, 1); /* rows table */
    sqlite3_finalize(stmt);
    return push_sqlite_err(L, conn->db, "sqlite3_step failed");
  }

  sqlite3_finalize(stmt);
  return 1;
}

static int l_conn_query(lua_State *L) { return run_query(L, false); }

static int l_conn_query_one(lua_State *L) { return run_query(L, true); }

static int l_conn_transaction(lua_State *L) {
  YgDbConn *conn = check_conn(L, 1);
  luaL_checktype(L, 2, LUA_TFUNCTION);
  if (!conn->db) {
    lua_pushnil(L);
    lua_pushliteral(L, "database connection is closed");
    return 2;
  }

  char err[256];
  if (!exec_pragma(conn->db, "BEGIN IMMEDIATE;", err, sizeof(err))) {
    lua_pushnil(L);
    lua_pushstring(L, err);
    return 2;
  }

  int base = lua_gettop(L);
  lua_pushvalue(L, 2);
  lua_pushvalue(L, 1);
  int status = lua_pcall(L, 1, LUA_MULTRET, 0);
  if (status != LUA_OK) {
    (void)sqlite3_exec(conn->db, "ROLLBACK;", NULL, NULL, NULL);
    const char *msg = lua_tostring(L, -1);
    lua_pushnil(L);
    lua_pushstring(L, msg ? msg : "transaction callback failed");
    return 2;
  }

  if (!exec_pragma(conn->db, "COMMIT;", err, sizeof(err))) {
    (void)sqlite3_exec(conn->db, "ROLLBACK;", NULL, NULL, NULL);
    lua_pushnil(L);
    lua_pushstring(L, err);
    return 2;
  }

  int nresults = lua_gettop(L) - base;
  if (nresults == 0) {
    lua_pushboolean(L, 1);
    return 1;
  }
  return nresults;
}

static int l_conn_last_insert_rowid(lua_State *L) {
  YgDbConn *conn = check_conn(L, 1);
  if (!conn->db) {
    lua_pushnil(L);
    lua_pushliteral(L, "database connection is closed");
    return 2;
  }
  lua_pushinteger(L, (lua_Integer)sqlite3_last_insert_rowid(conn->db));
  return 1;
}

static int l_conn_changes(lua_State *L) {
  YgDbConn *conn = check_conn(L, 1);
  if (!conn->db) {
    lua_pushnil(L);
    lua_pushliteral(L, "database connection is closed");
    return 2;
  }
  lua_pushinteger(L, (lua_Integer)sqlite3_changes64(conn->db));
  return 1;
}

static int l_conn_tostring(lua_State *L) {
  YgDbConn *conn = check_conn(L, 1);
  lua_pushfstring(L, "yanogawa.db(%s)", conn->db ? "open" : "closed");
  return 1;
}

int yg_luaopen_db(lua_State *L) {
  if (luaL_newmetatable(L, YG_DB_MT)) {
    static const luaL_Reg methods[] = {
        {"exec", l_conn_exec},
        {"execute", l_conn_execute},
        {"query", l_conn_query},
        {"query_one", l_conn_query_one},
        {"transaction", l_conn_transaction},
        {"last_insert_rowid", l_conn_last_insert_rowid},
        {"changes", l_conn_changes},
        {"is_open", l_conn_is_open},
        {"close", l_conn_close},
        {NULL, NULL},
    };
    luaL_newlib(L, methods);
    lua_setfield(L, -2, "__index");

    lua_pushcfunction(L, l_conn_close);
    lua_setfield(L, -2, "__gc");
    lua_pushcfunction(L, l_conn_close);
    lua_setfield(L, -2, "__close");
    lua_pushcfunction(L, l_conn_tostring);
    lua_setfield(L, -2, "__tostring");
  }
  lua_pop(L, 1);

  static const luaL_Reg funcs[] = {
      {"open", l_db_open},
      {NULL, NULL},
  };
  luaL_newlib(L, funcs);

  lua_pushlightuserdata(L, (void *)&yg_db_null_sentinel);
  lua_setfield(L, -2, "null");

  lua_pushstring(L, sqlite3_libversion());
  lua_setfield(L, -2, "version");

  return 1;
}
