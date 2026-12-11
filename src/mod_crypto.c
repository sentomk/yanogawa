#include "mod_crypto.h"

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lauxlib.h"
#include "mbedtls/base64.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/entropy.h"
#include "mbedtls/error.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"
#include "psa/crypto.h"

#if defined(_WIN32)
#include <windows.h>

static INIT_ONCE g_psa_once = INIT_ONCE_STATIC_INIT;
static psa_status_t g_psa_status = PSA_ERROR_BAD_STATE;

static BOOL CALLBACK init_psa_crypto_cb(PINIT_ONCE once, PVOID param,
                                        PVOID *ctx) {
  (void)once;
  (void)param;
  (void)ctx;
  g_psa_status = psa_crypto_init();
  return TRUE;
}

static bool ensure_psa_crypto_init(void) {
  (void)InitOnceExecuteOnce(&g_psa_once, init_psa_crypto_cb, NULL, NULL);
  return g_psa_status == PSA_SUCCESS;
}
#else
#include <pthread.h>

static pthread_once_t g_psa_once = PTHREAD_ONCE_INIT;
static psa_status_t g_psa_status = PSA_ERROR_BAD_STATE;

static void init_psa_crypto_once(void) { g_psa_status = psa_crypto_init(); }

static bool ensure_psa_crypto_init(void) {
  if (pthread_once(&g_psa_once, init_psa_crypto_once) != 0) {
    return false;
  }
  return g_psa_status == PSA_SUCCESS;
}
#endif

static void free_zeroed(void *ptr, size_t len) {
  if (ptr != NULL) {
    if (len > 0) {
      mbedtls_platform_zeroize(ptr, len);
    }
    free(ptr);
  }
}

static void bytes_to_hex(const unsigned char *in, size_t len, char *out) {
  static const char hex[] = "0123456789abcdef";
  for (size_t i = 0; i < len; i++) {
    out[i * 2] = hex[(in[i] >> 4) & 0x0f];
    out[i * 2 + 1] = hex[in[i] & 0x0f];
  }
  out[len * 2] = '\0';
}

static bool ct_equal(const unsigned char *a, size_t a_len,
                     const unsigned char *b, size_t b_len) {
  if (a_len != b_len) {
    return false;
  }
  unsigned char diff = 0;
  for (size_t i = 0; i < a_len; i++) {
    diff |= (unsigned char)(a[i] ^ b[i]);
  }
  return diff == 0;
}

static bool encode_b64(const unsigned char *src, size_t src_len, bool url_safe,
                       char **out_buf, size_t *out_len) {
  size_t need = 0;
  (void)mbedtls_base64_encode(NULL, 0, &need, src, src_len);
  if (need == 0) {
    need = 1;
  }
  unsigned char *buf = malloc(need + 1);
  if (!buf) {
    return false;
  }
  size_t written = 0;
  int rc = mbedtls_base64_encode(buf, need + 1, &written, src, src_len);
  if (rc != 0) {
    free(buf);
    return false;
  }
  if (url_safe) {
    for (size_t i = 0; i < written; i++) {
      if (buf[i] == '+') {
        buf[i] = '-';
      } else if (buf[i] == '/') {
        buf[i] = '_';
      }
    }
    while (written > 0 && buf[written - 1] == '=') {
      written--;
    }
  }
  buf[written] = '\0';
  *out_buf = (char *)buf;
  *out_len = written;
  return true;
}

static int push_mbed_err(lua_State *L, const char *prefix, int rc) {
  char mbuf[128];
  mbedtls_strerror(rc, mbuf, sizeof(mbuf));
  lua_pushnil(L);
  lua_pushfstring(L, "%s: %s (-0x%x)", prefix, mbuf, (unsigned)(-rc));
  return 2;
}

static int sign_rs256_raw(const char *pem, size_t pem_len,
                          const unsigned char *msg, size_t msg_len,
                          unsigned char *sig_out, size_t sig_cap,
                          size_t *sig_len_out, char *err, size_t err_cap) {
  if (!ensure_psa_crypto_init()) {
    snprintf(err, err_cap, "psa_crypto_init failed");
    return -1;
  }

  mbedtls_pk_context pk;
  mbedtls_entropy_context entropy;
  mbedtls_ctr_drbg_context drbg;
  mbedtls_pk_init(&pk);
  mbedtls_entropy_init(&entropy);
  mbedtls_ctr_drbg_init(&drbg);

  unsigned char hash[32];
  memset(hash, 0, sizeof(hash));

  const char *pers = "yanogawa-rs256";
  int rc = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                                 (const unsigned char *)pers, strlen(pers));
  if (rc != 0) {
    char mbuf[128];
    mbedtls_strerror(rc, mbuf, sizeof(mbuf));
    snprintf(err, err_cap, "ctr_drbg_seed failed: %s", mbuf);
    goto cleanup;
  }

  /* Mbed TLS requires NUL-terminated PEM length including the NUL byte. */
  rc = mbedtls_pk_parse_key(&pk, (const unsigned char *)pem, pem_len + 1, NULL,
                            0, mbedtls_ctr_drbg_random, &drbg);
  if (rc != 0) {
    char mbuf[128];
    mbedtls_strerror(rc, mbuf, sizeof(mbuf));
    snprintf(err, err_cap, "parse private key failed: %s", mbuf);
    goto cleanup;
  }

  rc = mbedtls_sha256(msg, msg_len, hash, 0);
  if (rc != 0) {
    snprintf(err, err_cap, "sha256 failed");
    goto cleanup;
  }

  rc = mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash), sig_out,
                       sig_cap, sig_len_out, mbedtls_ctr_drbg_random, &drbg);
  if (rc != 0) {
    char mbuf[128];
    mbedtls_strerror(rc, mbuf, sizeof(mbuf));
    snprintf(err, err_cap, "RS256 sign failed: %s", mbuf);
    goto cleanup;
  }

cleanup:
  mbedtls_platform_zeroize(hash, sizeof(hash));
  mbedtls_pk_free(&pk);
  mbedtls_ctr_drbg_free(&drbg);
  mbedtls_entropy_free(&entropy);
  return rc;
}

static int l_now(lua_State *L) {
  lua_pushinteger(L, (lua_Integer)time(NULL));
  return 1;
}

static int l_sha256_hex(lua_State *L) {
  size_t len = 0;
  const char *data = luaL_checklstring(L, 1, &len);
  unsigned char digest[32];
  int rc = mbedtls_sha256((const unsigned char *)data, len, digest, 0);
  if (rc != 0) {
    return push_mbed_err(L, "sha256 failed", rc);
  }
  char hex[65];
  bytes_to_hex(digest, sizeof(digest), hex);
  lua_pushlstring(L, hex, 64);
  return 1;
}

static int l_hmac_sha256_hex(lua_State *L) {
  size_t key_len = 0;
  size_t data_len = 0;
  const char *key = luaL_checklstring(L, 1, &key_len);
  const char *data = luaL_checklstring(L, 2, &data_len);

  const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (!md) {
    lua_pushnil(L);
    lua_pushliteral(L, "SHA-256 MD info unavailable");
    return 2;
  }

  unsigned char mac[32];
  int rc = mbedtls_md_hmac(md, (const unsigned char *)key, key_len,
                           (const unsigned char *)data, data_len, mac);
  if (rc != 0) {
    return push_mbed_err(L, "hmac_sha256 failed", rc);
  }
  char hex[65];
  bytes_to_hex(mac, sizeof(mac), hex);
  mbedtls_platform_zeroize(mac, sizeof(mac));
  lua_pushlstring(L, hex, 64);
  mbedtls_platform_zeroize(hex, sizeof(hex));
  return 1;
}

static int l_constant_time_eq(lua_State *L) {
  size_t a_len = 0;
  size_t b_len = 0;
  const char *a = luaL_checklstring(L, 1, &a_len);
  const char *b = luaL_checklstring(L, 2, &b_len);
  lua_pushboolean(L, ct_equal((const unsigned char *)a, a_len,
                              (const unsigned char *)b, b_len)
                         ? 1
                         : 0);
  return 1;
}

static int l_verify_github_sig(lua_State *L) {
  size_t secret_len = 0;
  size_t body_len = 0;
  size_t sig_len = 0;
  const char *secret = luaL_checklstring(L, 1, &secret_len);
  const char *body = luaL_checklstring(L, 2, &body_len);
  const char *sig = luaL_checklstring(L, 3, &sig_len);

  /* Expected format: "sha256=" + 64 hex chars = 71 bytes. */
  if (sig_len != 71 || memcmp(sig, "sha256=", 7) != 0) {
    lua_pushboolean(L, 0);
    return 1;
  }

  const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (!md) {
    lua_pushboolean(L, 0);
    return 1;
  }

  unsigned char mac[32];
  if (mbedtls_md_hmac(md, (const unsigned char *)secret, secret_len,
                      (const unsigned char *)body, body_len, mac) != 0) {
    lua_pushboolean(L, 0);
    return 1;
  }

  char expected[65];
  bytes_to_hex(mac, sizeof(mac), expected);

  /* Normalize provided hex digest to lowercase before constant-time compare. */
  char provided[64];
  for (size_t i = 0; i < 64; i++) {
    provided[i] = (char)tolower((unsigned char)sig[7 + i]);
  }

  bool match = ct_equal((const unsigned char *)expected, 64,
                        (const unsigned char *)provided, 64);
  mbedtls_platform_zeroize(mac, sizeof(mac));
  mbedtls_platform_zeroize(expected, sizeof(expected));
  mbedtls_platform_zeroize(provided, sizeof(provided));
  lua_pushboolean(L, match ? 1 : 0);
  return 1;
}

static int l_base64_encode(lua_State *L) {
  size_t len = 0;
  const char *data = luaL_checklstring(L, 1, &len);
  char *out = NULL;
  size_t out_len = 0;
  if (!encode_b64((const unsigned char *)data, len, false, &out, &out_len)) {
    lua_pushnil(L);
    lua_pushliteral(L, "base64 encode failed");
    return 2;
  }
  lua_pushlstring(L, out, out_len);
  free_zeroed(out, out_len);
  return 1;
}

static int l_base64url_encode(lua_State *L) {
  size_t len = 0;
  const char *data = luaL_checklstring(L, 1, &len);
  char *out = NULL;
  size_t out_len = 0;
  if (!encode_b64((const unsigned char *)data, len, true, &out, &out_len)) {
    lua_pushnil(L);
    lua_pushliteral(L, "base64url encode failed");
    return 2;
  }
  lua_pushlstring(L, out, out_len);
  free_zeroed(out, out_len);
  return 1;
}

static int l_sign_rs256(lua_State *L) {
  size_t pem_len = 0;
  size_t msg_len = 0;
  const char *pem = luaL_checklstring(L, 1, &pem_len);
  const char *msg = luaL_checklstring(L, 2, &msg_len);

  unsigned char sig[MBEDTLS_PK_SIGNATURE_MAX_SIZE];
  size_t sig_len = 0;
  char err[256];
  err[0] = '\0';

  if (sign_rs256_raw(pem, pem_len, (const unsigned char *)msg, msg_len, sig,
                     sizeof(sig), &sig_len, err, sizeof(err)) != 0) {
    mbedtls_platform_zeroize(sig, sizeof(sig));
    lua_pushnil(L);
    lua_pushstring(L, err[0] ? err : "RS256 sign failed");
    return 2;
  }

  lua_pushlstring(L, (const char *)sig, sig_len);
  mbedtls_platform_zeroize(sig, sizeof(sig));
  return 1;
}

static int l_verify_rs256(lua_State *L) {
  size_t pem_len = 0;
  size_t msg_len = 0;
  size_t sig_len = 0;
  const char *pem = luaL_checklstring(L, 1, &pem_len);
  const char *msg = luaL_checklstring(L, 2, &msg_len);
  const char *sig = luaL_checklstring(L, 3, &sig_len);

  if (!ensure_psa_crypto_init()) {
    lua_pushnil(L);
    lua_pushliteral(L, "psa_crypto_init failed");
    return 2;
  }

  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);

  int rc =
      mbedtls_pk_parse_public_key(&pk, (const unsigned char *)pem, pem_len + 1);
  if (rc != 0) {
    /* Fall back to parsing a private key PEM (contains the public key too). */
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    const char *pers = "yanogawa-verify";
    rc = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                               (const unsigned char *)pers, strlen(pers));
    if (rc == 0) {
      rc = mbedtls_pk_parse_key(&pk, (const unsigned char *)pem, pem_len + 1,
                                NULL, 0, mbedtls_ctr_drbg_random, &drbg);
    }
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
  }
  if (rc != 0) {
    mbedtls_pk_free(&pk);
    return push_mbed_err(L, "parse key failed", rc);
  }

  unsigned char hash[32];
  rc = mbedtls_sha256((const unsigned char *)msg, msg_len, hash, 0);
  if (rc != 0) {
    mbedtls_pk_free(&pk);
    return push_mbed_err(L, "sha256 failed", rc);
  }

  rc = mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash),
                         (const unsigned char *)sig, sig_len);
  mbedtls_pk_free(&pk);
  lua_pushboolean(L, rc == 0 ? 1 : 0);
  return 1;
}

static int l_github_app_jwt(lua_State *L) {
  const char *app_id = luaL_checkstring(L, 1);
  size_t pem_len = 0;
  const char *pem = luaL_checklstring(L, 2, &pem_len);
  lua_Integer now_val =
      lua_isnoneornil(L, 3) ? (lua_Integer)time(NULL) : luaL_checkinteger(L, 3);

  /* Reject control characters or quotes in app_id to keep JSON valid. */
  for (const char *p = app_id; *p != '\0'; p++) {
    if (*p == '"' || *p == '\\' || (unsigned char)*p < 0x20) {
      lua_pushnil(L);
      lua_pushliteral(L, "invalid characters in app_id");
      return 2;
    }
  }

  static const char header_json[] = "{\"alg\":\"RS256\",\"typ\":\"JWT\"}";
  char payload_json[256];
  long long iat = (long long)now_val - 60;
  long long exp = (long long)now_val + 540;
  int pn =
      snprintf(payload_json, sizeof(payload_json),
               "{\"iat\":%lld,\"exp\":%lld,\"iss\":\"%s\"}", iat, exp, app_id);
  if (pn <= 0 || (size_t)pn >= sizeof(payload_json)) {
    lua_pushnil(L);
    lua_pushliteral(L, "JWT payload too large");
    return 2;
  }

  char *h_b64 = NULL;
  char *p_b64 = NULL;
  char *s_b64 = NULL;
  size_t h_len = 0;
  size_t p_len = 0;
  size_t s_len = 0;

  if (!encode_b64((const unsigned char *)header_json, sizeof(header_json) - 1,
                  true, &h_b64, &h_len) ||
      !encode_b64((const unsigned char *)payload_json, (size_t)pn, true, &p_b64,
                  &p_len)) {
    free(h_b64);
    free(p_b64);
    lua_pushnil(L);
    lua_pushliteral(L, "base64url encode failed");
    return 2;
  }

  size_t signing_len = h_len + 1 + p_len;
  char *signing_input = malloc(signing_len + 1);
  if (!signing_input) {
    free(h_b64);
    free(p_b64);
    lua_pushnil(L);
    lua_pushliteral(L, "out of memory");
    return 2;
  }
  memcpy(signing_input, h_b64, h_len);
  signing_input[h_len] = '.';
  memcpy(signing_input + h_len + 1, p_b64, p_len);
  signing_input[signing_len] = '\0';

  unsigned char sig[MBEDTLS_PK_SIGNATURE_MAX_SIZE];
  size_t sig_len = 0;
  char err[256];
  err[0] = '\0';

  int rc =
      sign_rs256_raw(pem, pem_len, (const unsigned char *)signing_input,
                     signing_len, sig, sizeof(sig), &sig_len, err, sizeof(err));
  if (rc != 0) {
    mbedtls_platform_zeroize(sig, sizeof(sig));
    free_zeroed(signing_input, signing_len);
    free_zeroed(h_b64, h_len);
    free_zeroed(p_b64, p_len);
    lua_pushnil(L);
    lua_pushstring(L, err[0] ? err : "JWT signing failed");
    return 2;
  }

  if (!encode_b64(sig, sig_len, true, &s_b64, &s_len)) {
    mbedtls_platform_zeroize(sig, sizeof(sig));
    free_zeroed(signing_input, signing_len);
    free_zeroed(h_b64, h_len);
    free_zeroed(p_b64, p_len);
    lua_pushnil(L);
    lua_pushliteral(L, "signature base64url encode failed");
    return 2;
  }
  mbedtls_platform_zeroize(sig, sizeof(sig));

  size_t jwt_len = signing_len + 1 + s_len;
  char *jwt = malloc(jwt_len + 1);
  if (!jwt) {
    free_zeroed(s_b64, s_len);
    free_zeroed(signing_input, signing_len);
    free_zeroed(h_b64, h_len);
    free_zeroed(p_b64, p_len);
    lua_pushnil(L);
    lua_pushliteral(L, "out of memory");
    return 2;
  }
  memcpy(jwt, signing_input, signing_len);
  jwt[signing_len] = '.';
  memcpy(jwt + signing_len + 1, s_b64, s_len);
  jwt[jwt_len] = '\0';

  lua_pushlstring(L, jwt, jwt_len);
  free_zeroed(jwt, jwt_len);
  free_zeroed(s_b64, s_len);
  free_zeroed(signing_input, signing_len);
  free_zeroed(h_b64, h_len);
  free_zeroed(p_b64, p_len);
  return 1;
}

int yg_luaopen_crypto(lua_State *L) {
  static const luaL_Reg funcs[] = {
      {"now", l_now},
      {"sha256_hex", l_sha256_hex},
      {"hmac_sha256_hex", l_hmac_sha256_hex},
      {"constant_time_eq", l_constant_time_eq},
      {"verify_github_sig", l_verify_github_sig},
      {"base64_encode", l_base64_encode},
      {"base64url_encode", l_base64url_encode},
      {"sign_rs256", l_sign_rs256},
      {"verify_rs256", l_verify_rs256},
      {"github_app_jwt", l_github_app_jwt},
      {NULL, NULL},
  };
  luaL_newlib(L, funcs);
  return 1;
}
