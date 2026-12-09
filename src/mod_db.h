#ifndef YANOGAWA_MOD_DB_H
#define YANOGAWA_MOD_DB_H

#include "lua.h"

/*
 * Open the `db` Lua module:
 * - db.open(path [, opts]) -> conn | nil, err
 *   opts: { busy_timeout_ms = 5000, wal = true, foreign_keys = true }
 * - db.null    : sentinel lightuserdata for explicit SQL NULL parameters
 * - db.version : SQLite library version string
 *
 * Connection methods:
 * - conn:exec(sql) -> true | nil, err
 * - conn:execute(sql [, params]) -> changes, last_insert_rowid | nil, err
 * - conn:query(sql [, params]) -> rows | nil, err
 * - conn:query_one(sql [, params]) -> row | nil [, err]
 * - conn:transaction(fn) -> ... | nil, err
 * - conn:last_insert_rowid() -> integer
 * - conn:changes() -> integer
 * - conn:is_open() -> boolean
 * - conn:close() -> true
 */
int yg_luaopen_db(lua_State *L);

#endif
