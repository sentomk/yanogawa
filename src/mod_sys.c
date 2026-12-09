#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#elif !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mod_sys.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <sys/stat.h>
#endif

#include "lauxlib.h"

#define YG_SYS_DEFAULT_MAX_READ (4u * 1024u * 1024u)
#define YG_SYS_MAX_SLEEP_MS 60000

static int l_getenv(lua_State *L) {
  const char *name = luaL_checkstring(L, 1);
  const char *val = getenv(name);
  if (!val) {
    lua_pushnil(L);
    return 1;
  }
  lua_pushstring(L, val);
  return 1;
}

static int l_read_file(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
  lua_Integer max_arg =
      luaL_optinteger(L, 2, (lua_Integer)YG_SYS_DEFAULT_MAX_READ);
  if (max_arg <= 0) {
    lua_pushnil(L);
    lua_pushliteral(L, "max_bytes must be positive");
    return 2;
  }
  size_t max_bytes = (size_t)max_arg;

  FILE *fp = fopen(path, "rb");
  if (!fp) {
    lua_pushnil(L);
    lua_pushfstring(L, "cannot open '%s': %s", path, strerror(errno));
    return 2;
  }

#if !defined(_WIN32)
  struct stat st;
  if (fstat(fileno(fp), &st) == 0 && !S_ISREG(st.st_mode)) {
    fclose(fp);
    lua_pushnil(L);
    lua_pushfstring(L, "'%s' is not a regular file", path);
    return 2;
  }
#endif

  size_t cap = 4096;
  if (cap > max_bytes) {
    cap = max_bytes;
  }
  char *buf = malloc(cap + 1);
  if (!buf) {
    fclose(fp);
    lua_pushnil(L);
    lua_pushliteral(L, "out of memory");
    return 2;
  }

  size_t len = 0;
  char chunk[4096];
  while (len < max_bytes) {
    size_t want = max_bytes - len;
    if (want > sizeof(chunk)) {
      want = sizeof(chunk);
    }
    size_t n = fread(chunk, 1, want, fp);
    if (n > 0) {
      if (len + n > cap) {
        size_t ncap = cap * 2;
        while (ncap < len + n) {
          ncap *= 2;
        }
        if (ncap > max_bytes) {
          ncap = max_bytes;
        }
        char *p = realloc(buf, ncap + 1);
        if (!p) {
          free(buf);
          fclose(fp);
          lua_pushnil(L);
          lua_pushliteral(L, "out of memory");
          return 2;
        }
        buf = p;
        cap = ncap;
      }
      memcpy(buf + len, chunk, n);
      len += n;
    }
    if (n < want) {
      if (ferror(fp)) {
        int saved = errno;
        free(buf);
        fclose(fp);
        lua_pushnil(L);
        lua_pushfstring(L, "read error on '%s': %s", path, strerror(saved));
        return 2;
      }
      break;
    }
  }

  fclose(fp);
  buf[len] = '\0';
  lua_pushlstring(L, buf, len);
  free(buf);
  return 1;
}

static int l_log(lua_State *L) {
  const char *level = luaL_checkstring(L, 1);
  size_t msg_len = 0;
  const char *msg = luaL_checklstring(L, 2, &msg_len);

  time_t now = time(NULL);
  struct tm utc;
#if defined(_WIN32)
  gmtime_s(&utc, &now);
#else
  gmtime_r(&now, &utc);
#endif

  char ts[32];
  if (strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &utc) == 0) {
    strcpy(ts, "0000-00-00T00:00:00Z");
  }

  fprintf(stderr, "[%s] [%s] %.*s\n", ts, level, (int)msg_len, msg);
  fflush(stderr);
  return 0;
}

static int l_sleep_ms(lua_State *L) {
  lua_Integer ms = luaL_checkinteger(L, 1);
  if (ms <= 0) {
    return 0;
  }
  if (ms > YG_SYS_MAX_SLEEP_MS) {
    ms = YG_SYS_MAX_SLEEP_MS;
  }
#if defined(_WIN32)
  Sleep((DWORD)ms);
#else
  struct timespec req;
  req.tv_sec = (time_t)(ms / 1000);
  req.tv_nsec = (long)((ms % 1000) * 1000000L);
  while (nanosleep(&req, &req) != 0 && errno == EINTR) {
  }
#endif
  return 0;
}

static int l_monotonic_ms(lua_State *L) {
#if defined(_WIN32)
  lua_pushinteger(L, (lua_Integer)GetTickCount64());
#else
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    lua_pushinteger(L, 0);
    return 1;
  }
  uint64_t ms =
      (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
  lua_pushinteger(L, (lua_Integer)ms);
#endif
  return 1;
}

int yg_luaopen_sys(lua_State *L) {
  static const luaL_Reg funcs[] = {
      {"getenv", l_getenv},
      {"read_file", l_read_file},
      {"log", l_log},
      {"sleep_ms", l_sleep_ms},
      {"monotonic_ms", l_monotonic_ms},
      {NULL, NULL},
  };
  luaL_newlib(L, funcs);
  return 1;
}
