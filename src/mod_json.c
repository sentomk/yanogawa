#include "mod_json.h"

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "lauxlib.h"
#include "yyjson.h"

#define YG_JSON_MAX_DEPTH 128
#define YG_JSON_ARRAY_MT "yanogawa.json.array"
#define YG_JSON_OBJECT_MT "yanogawa.json.object"

/* Unique address used as the lightuserdata sentinel for JSON null. */
static char k_json_null_sentinel = 0;

static void push_json_null(lua_State *L) {
  lua_pushlightuserdata(L, &k_json_null_sentinel);
}

static bool is_json_null(lua_State *L, int idx) {
  return lua_islightuserdata(L, idx) &&
         lua_touserdata(L, idx) == &k_json_null_sentinel;
}

static bool has_metatable(lua_State *L, int idx, const char *mt_name) {
  if (!lua_istable(L, idx)) {
    return false;
  }
  if (!lua_getmetatable(L, idx)) {
    return false;
  }
  luaL_getmetatable(L, mt_name);
  bool eq = lua_rawequal(L, -1, -2) != 0;
  lua_pop(L, 2);
  return eq;
}

/* -------------------------------------------------------------------------
 * Decoding: yyjson_val -> Lua value
 * ------------------------------------------------------------------------- */

static bool decode_val(lua_State *L, yyjson_val *val, int depth, char *err_buf,
                       size_t err_cap) {
  if (depth > YG_JSON_MAX_DEPTH) {
    snprintf(err_buf, err_cap, "JSON nesting exceeds max depth (%d)",
             YG_JSON_MAX_DEPTH);
    return false;
  }
  if (!lua_checkstack(L, 8)) {
    snprintf(err_buf, err_cap, "Lua stack overflow during JSON decode");
    return false;
  }

  switch (yyjson_get_type(val)) {
    case YYJSON_TYPE_NULL:
      push_json_null(L);
      return true;

    case YYJSON_TYPE_BOOL:
      lua_pushboolean(L, yyjson_get_bool(val) ? 1 : 0);
      return true;

    case YYJSON_TYPE_NUM: {
      uint8_t sub = yyjson_get_subtype(val);
      if (sub == YYJSON_SUBTYPE_SINT) {
        lua_pushinteger(L, (lua_Integer)yyjson_get_sint(val));
      } else if (sub == YYJSON_SUBTYPE_UINT) {
        uint64_t u = yyjson_get_uint(val);
        if (u <= (uint64_t)LUA_MAXINTEGER) {
          lua_pushinteger(L, (lua_Integer)u);
        } else {
          lua_pushnumber(L, (lua_Number)u);
        }
      } else {
        lua_pushnumber(L, (lua_Number)yyjson_get_real(val));
      }
      return true;
    }

    case YYJSON_TYPE_STR:
      lua_pushlstring(L, yyjson_get_str(val), yyjson_get_len(val));
      return true;

    case YYJSON_TYPE_ARR: {
      size_t len = yyjson_arr_size(val);
      lua_createtable(L, len > (size_t)INT_MAX ? INT_MAX : (int)len, 0);
      luaL_setmetatable(L, YG_JSON_ARRAY_MT);

      size_t idx = 0;
      size_t max = 0;
      yyjson_val *elem = NULL;
      yyjson_arr_foreach(val, idx, max, elem) {
        if (!decode_val(L, elem, depth + 1, err_buf, err_cap)) {
          lua_pop(L, 1); /* pop partial array */
          return false;
        }
        lua_rawseti(L, -2, (lua_Integer)(idx + 1));
      }
      return true;
    }

    case YYJSON_TYPE_OBJ: {
      size_t len = yyjson_obj_size(val);
      lua_createtable(L, 0, len > (size_t)INT_MAX ? INT_MAX : (int)len);

      size_t idx = 0;
      size_t max = 0;
      yyjson_val *key = NULL;
      yyjson_val *item = NULL;
      yyjson_obj_foreach(val, idx, max, key, item) {
        lua_pushlstring(L, yyjson_get_str(key), yyjson_get_len(key));
        if (!decode_val(L, item, depth + 1, err_buf, err_cap)) {
          lua_pop(L, 2); /* pop key and partial object */
          return false;
        }
        lua_rawset(L, -3);
      }
      return true;
    }

    default:
      snprintf(err_buf, err_cap, "unsupported JSON value type");
      return false;
  }
}

static int l_json_decode(lua_State *L) {
  size_t len = 0;
  const char *data = luaL_checklstring(L, 1, &len);

  yyjson_read_err rerr;
  yyjson_doc *doc =
      yyjson_read_opts((char *)data, len, YYJSON_READ_NOFLAG, NULL, &rerr);
  if (!doc) {
    lua_pushnil(L);
    lua_pushfstring(L, "json.decode failed at byte %d: %s", (int)rerr.pos,
                    rerr.msg ? rerr.msg : "parse error");
    return 2;
  }

  char err_buf[160];
  err_buf[0] = '\0';
  bool ok = decode_val(L, yyjson_doc_get_root(doc), 0, err_buf, sizeof(err_buf));
  yyjson_doc_free(doc);

  if (!ok) {
    lua_pushnil(L);
    lua_pushstring(L, err_buf);
    return 2;
  }
  return 1;
}

/* -------------------------------------------------------------------------
 * Encoding: Lua value -> yyjson_mut_val
 * ------------------------------------------------------------------------- */

typedef enum {
  TBL_OBJECT = 0,
  TBL_ARRAY = 1,
  TBL_ERROR = 2
} TableKind;

static TableKind classify_table(lua_State *L, int idx, lua_Integer *out_len,
                                char *err_buf, size_t err_cap) {
  if (has_metatable(L, idx, YG_JSON_ARRAY_MT)) {
    *out_len = (lua_Integer)lua_rawlen(L, idx);
    return TBL_ARRAY;
  }
  if (has_metatable(L, idx, YG_JSON_OBJECT_MT)) {
    return TBL_OBJECT;
  }

  lua_Integer count = 0;
  lua_Integer max_int = 0;
  bool all_pos_int = true;
  bool all_string = true;

  lua_pushnil(L);
  while (lua_next(L, idx) != 0) {
    int ktype = lua_type(L, -2);
    if (ktype == LUA_TNUMBER && lua_isinteger(L, -2)) {
      lua_Integer k = lua_tointeger(L, -2);
      if (k >= 1) {
        if (k > max_int) {
          max_int = k;
        }
      } else {
        all_pos_int = false;
      }
      all_string = false;
    } else if (ktype == LUA_TSTRING) {
      all_pos_int = false;
    } else {
      lua_pop(L, 2);
      snprintf(err_buf, err_cap, "unsupported table key type: %s",
               lua_typename(L, ktype));
      return TBL_ERROR;
    }
    count++;
    lua_pop(L, 1); /* pop value, keep key */
  }

  /* Empty plain table {} encodes as a JSON object; use json.array() for []. */
  if (count == 0) {
    return TBL_OBJECT;
  }
  if (all_pos_int && max_int == count) {
    *out_len = count;
    return TBL_ARRAY;
  }
  if (all_string) {
    return TBL_OBJECT;
  }

  snprintf(err_buf, err_cap,
           "table must have either contiguous 1..N integer keys or string keys");
  return TBL_ERROR;
}

static yyjson_mut_val *encode_val(lua_State *L, yyjson_mut_doc *doc, int idx,
                                  int depth, char *err_buf, size_t err_cap) {
  if (depth > YG_JSON_MAX_DEPTH) {
    snprintf(err_buf, err_cap, "table nesting exceeds max depth (%d)",
             YG_JSON_MAX_DEPTH);
    return NULL;
  }
  if (!lua_checkstack(L, 6)) {
    snprintf(err_buf, err_cap, "Lua stack overflow during JSON encode");
    return NULL;
  }

  int abs_idx = lua_absindex(L, idx);
  int t = lua_type(L, abs_idx);

  switch (t) {
    case LUA_TNIL:
      return yyjson_mut_null(doc);

    case LUA_TLIGHTUSERDATA:
      if (is_json_null(L, abs_idx)) {
        return yyjson_mut_null(doc);
      }
      snprintf(err_buf, err_cap, "cannot encode arbitrary lightuserdata");
      return NULL;

    case LUA_TBOOLEAN:
      return yyjson_mut_bool(doc, lua_toboolean(L, abs_idx) != 0);

    case LUA_TNUMBER:
      if (lua_isinteger(L, abs_idx)) {
        return yyjson_mut_sint(doc, (int64_t)lua_tointeger(L, abs_idx));
      } else {
        double d = (double)lua_tonumber(L, abs_idx);
        if (!isfinite(d)) {
          snprintf(err_buf, err_cap, "cannot encode non-finite number (NaN/Inf)");
          return NULL;
        }
        return yyjson_mut_real(doc, d);
      }

    case LUA_TSTRING: {
      size_t slen = 0;
      const char *s = lua_tolstring(L, abs_idx, &slen);
      yyjson_mut_val *sv = yyjson_mut_strncpy(doc, s, slen);
      if (!sv) {
        snprintf(err_buf, err_cap, "out of memory encoding string");
      }
      return sv;
    }

    case LUA_TTABLE: {
      lua_Integer arr_len = 0;
      TableKind kind =
          classify_table(L, abs_idx, &arr_len, err_buf, err_cap);
      if (kind == TBL_ERROR) {
        return NULL;
      }

      if (kind == TBL_ARRAY) {
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        if (!arr) {
          snprintf(err_buf, err_cap, "out of memory creating JSON array");
          return NULL;
        }
        for (lua_Integer i = 1; i <= arr_len; i++) {
          lua_rawgeti(L, abs_idx, i);
          yyjson_mut_val *ev =
              encode_val(L, doc, -1, depth + 1, err_buf, err_cap);
          lua_pop(L, 1);
          if (!ev) {
            return NULL;
          }
          if (!yyjson_mut_arr_append(arr, ev)) {
            snprintf(err_buf, err_cap, "out of memory appending JSON array");
            return NULL;
          }
        }
        return arr;
      }

      yyjson_mut_val *obj = yyjson_mut_obj(doc);
      if (!obj) {
        snprintf(err_buf, err_cap, "out of memory creating JSON object");
        return NULL;
      }
      lua_pushnil(L);
      while (lua_next(L, abs_idx) != 0) {
        if (lua_type(L, -2) != LUA_TSTRING) {
          lua_pop(L, 2);
          snprintf(err_buf, err_cap, "JSON object keys must be strings");
          return NULL;
        }
        size_t klen = 0;
        const char *kstr = lua_tolstring(L, -2, &klen);
        yyjson_mut_val *kval = yyjson_mut_strncpy(doc, kstr, klen);
        yyjson_mut_val *vval =
            encode_val(L, doc, -1, depth + 1, err_buf, err_cap);
        lua_pop(L, 1); /* pop value, keep key for lua_next */
        if (!kval || !vval) {
          lua_pop(L, 1); /* pop key */
          if (err_buf[0] == '\0') {
            snprintf(err_buf, err_cap, "out of memory encoding JSON object");
          }
          return NULL;
        }
        if (!yyjson_mut_obj_add(obj, kval, vval)) {
          lua_pop(L, 1);
          snprintf(err_buf, err_cap, "out of memory adding JSON object field");
          return NULL;
        }
      }
      return obj;
    }

    default:
      snprintf(err_buf, err_cap, "cannot encode Lua type: %s",
               lua_typename(L, t));
      return NULL;
  }
}

static int l_json_encode(lua_State *L) {
  luaL_checkany(L, 1);

  yyjson_write_flag wflags = YYJSON_WRITE_NOFLAG;
  if (lua_istable(L, 2)) {
    lua_getfield(L, 2, "pretty");
    if (lua_toboolean(L, -1)) {
      wflags |= YYJSON_WRITE_PRETTY_TWO_SPACES;
    }
    lua_pop(L, 1);
  }

  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  if (!doc) {
    lua_pushnil(L);
    lua_pushliteral(L, "out of memory creating JSON document");
    return 2;
  }

  char err_buf[160];
  err_buf[0] = '\0';
  yyjson_mut_val *root = encode_val(L, doc, 1, 0, err_buf, sizeof(err_buf));
  if (!root) {
    yyjson_mut_doc_free(doc);
    lua_pushnil(L);
    lua_pushstring(L, err_buf[0] != '\0' ? err_buf : "JSON encode failed");
    return 2;
  }

  yyjson_mut_doc_set_root(doc, root);
  yyjson_write_err werr;
  size_t out_len = 0;
  char *out = yyjson_mut_write_opts(doc, wflags, NULL, &out_len, &werr);
  yyjson_mut_doc_free(doc);

  if (!out) {
    lua_pushnil(L);
    lua_pushstring(L, werr.msg ? werr.msg : "JSON write failed");
    return 2;
  }

  lua_pushlstring(L, out, out_len);
  free(out);
  return 1;
}

/* -------------------------------------------------------------------------
 * Constructors & predicates
 * ------------------------------------------------------------------------- */

static int l_json_array(lua_State *L) {
  if (lua_isnoneornil(L, 1)) {
    lua_newtable(L);
  } else {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_settop(L, 1);
  }
  luaL_setmetatable(L, YG_JSON_ARRAY_MT);
  return 1;
}

static int l_json_object(lua_State *L) {
  if (lua_isnoneornil(L, 1)) {
    lua_newtable(L);
  } else {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_settop(L, 1);
  }
  luaL_setmetatable(L, YG_JSON_OBJECT_MT);
  return 1;
}

static int l_json_is_array(lua_State *L) {
  lua_pushboolean(L, has_metatable(L, 1, YG_JSON_ARRAY_MT) ? 1 : 0);
  return 1;
}

int yg_luaopen_json(lua_State *L) {
  luaL_newmetatable(L, YG_JSON_ARRAY_MT);
  lua_pop(L, 1);
  luaL_newmetatable(L, YG_JSON_OBJECT_MT);
  lua_pop(L, 1);

  static const luaL_Reg funcs[] = {
      {"decode", l_json_decode},
      {"encode", l_json_encode},
      {"array", l_json_array},
      {"object", l_json_object},
      {"is_array", l_json_is_array},
      {NULL, NULL},
  };

  luaL_newlib(L, funcs);
  push_json_null(L);
  lua_setfield(L, -2, "null");
  return 1;
}
