#ifndef YANOGAWA_MOD_SYS_H
#define YANOGAWA_MOD_SYS_H

#include "lua.h"

/*
 * Open the `sys` Lua module (allowlisted runtime helpers without exposing
 * Lua's unrestricted `os` or `io` libraries):
 * - sys.getenv(name) -> string | nil
 * - sys.read_file(path [, max_bytes]) -> string | nil, err
 * - sys.log(level, msg)
 * - sys.sleep_ms(ms)
 * - sys.monotonic_ms() -> integer
 */
int yg_luaopen_sys(lua_State *L);

#endif
