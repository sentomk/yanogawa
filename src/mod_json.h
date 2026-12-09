#ifndef YANOGAWA_MOD_JSON_H
#define YANOGAWA_MOD_JSON_H

#include "lua.h"

/*
 * Open the `json` Lua module:
 * - json.decode(str) -> value | nil, err
 * - json.encode(val [, opts]) -> str | nil, err  (opts.pretty = true)
 * - json.array([tbl]) -> tbl tagged to always encode as a JSON array
 * - json.object([tbl]) -> tbl tagged to always encode as a JSON object
 * - json.is_array(val) -> bool
 * - json.null -> sentinel lightuserdata for JSON null
 */
int yg_luaopen_json(lua_State *L);

#endif
