#ifndef YANOGAWA_MOD_HTTP_H
#define YANOGAWA_MOD_HTTP_H

#ifdef __cplusplus
extern "C" {
#endif

#include "lua.h"

/*
 * Open the `http` Lua module:
 * - http.request(opts) -> resp | nil, err
 *   opts:
 *     url                  (string, required, http:// or https://)
 *     method               (string, default "GET")
 *     headers              (table<string, string>, optional)
 *     body                 (string, optional)
 *     timeout_ms           (integer, default 30000)
 *     max_body_bytes       (integer, default 4194304)
 *     body_mode            ("head" | "tail", default "head")
 *     follow_redirects     (boolean, default true, up to 5 hops)
 *     ca_file              (string, optional custom CA bundle path)
 *     insecure_skip_verify (boolean, default false)
 *     allow_private        (boolean, default false; allow loopback/private IPs)
 *   resp:
 *     status    (integer)
 *     headers   (table<lowercase_key, string>)
 *     body      (string)
 *     truncated (boolean)
 *     final_url (string)
 */
int yg_luaopen_http(lua_State *L);

#ifdef __cplusplus
}
#endif

#endif
