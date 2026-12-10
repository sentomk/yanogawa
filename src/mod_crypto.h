#ifndef YANOGAWA_MOD_CRYPTO_H
#define YANOGAWA_MOD_CRYPTO_H

#include "lua.h"

/*
 * Open the `crypto` Lua module:
 * - crypto.now() -> unix_epoch_seconds
 * - crypto.sha256_hex(data) -> hex_str
 * - crypto.hmac_sha256_hex(key, data) -> hex_str
 * - crypto.constant_time_eq(a, b) -> boolean
 * - crypto.verify_github_sig(secret, body, sig_header) -> boolean
 * - crypto.base64_encode(data) -> str
 * - crypto.base64url_encode(data) -> str
 * - crypto.sign_rs256(pem_private_key, message) -> raw_sig | nil, err
 * - crypto.verify_rs256(pem_key, message, raw_sig) -> boolean | nil, err
 * - crypto.github_app_jwt(app_id, pem_private_key [, now_unix]) -> jwt | nil,
 * err
 */
int yg_luaopen_crypto(lua_State *L);

#endif
