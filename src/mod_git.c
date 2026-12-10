#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#elif !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mod_git.h"

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "sandbox/sandbox.h"

#if !defined(_WIN32)
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include "sandbox/posix.h"
#endif

#define YG_GIT_DEFAULT_TIMEOUT_MS 120000u
#define YG_GIT_DEFAULT_MAX_OUTPUT (2u * 1024u * 1024u)

#if !defined(_WIN32)

static bool mkdir_p_impl(const char *path, char *err, size_t err_cap) {
  if (!path || path[0] == '\0') {
    snprintf(err, err_cap, "empty directory path");
    return false;
  }
  size_t len = strlen(path);
  if (len >= PATH_MAX) {
    snprintf(err, err_cap, "directory path too long");
    return false;
  }

  char buf[PATH_MAX];
  memcpy(buf, path, len + 1);
  while (len > 1 && buf[len - 1] == '/') {
    buf[--len] = '\0';
  }

  for (char *p = buf + 1; *p != '\0'; p++) {
    if (*p == '/') {
      *p = '\0';
      if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
        snprintf(err, err_cap, "mkdir('%s') failed: %s", buf, strerror(errno));
        return false;
      }
      *p = '/';
    }
  }
  if (mkdir(buf, 0755) != 0 && errno != EEXIST) {
    snprintf(err, err_cap, "mkdir('%s') failed: %s", buf, strerror(errno));
    return false;
  }
  return true;
}

static bool remove_dir_fd(int dir_fd, int depth, char *err, size_t err_cap) {
  if (depth > 64) {
    close(dir_fd);
    snprintf(err, err_cap, "directory recursion depth exceeded");
    return false;
  }

  /* Ensure the directory is writable/searchable via its already-opened fd so
   * read-only git object dirs can be unlinked without path races. */
  (void)fchmod(dir_fd, 0700);

  DIR *dir = fdopendir(dir_fd);
  if (!dir) {
    int saved = errno;
    close(dir_fd);
    snprintf(err, err_cap, "fdopendir failed: %s", strerror(saved));
    return false;
  }

  struct dirent *ent = NULL;
  while ((ent = readdir(dir)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) {
      continue;
    }
    struct stat st;
    if (fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
      if (errno == ENOENT) {
        continue;
      }
      int saved = errno;
      closedir(dir);
      snprintf(err, err_cap, "fstatat('%s') failed: %s", ent->d_name,
               strerror(saved));
      return false;
    }

    if (S_ISDIR(st.st_mode)) {
      int sub_fd = openat(dir_fd, ent->d_name,
                          O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (sub_fd < 0) {
        if (errno == ENOENT) {
          continue;
        }
        int saved = errno;
        closedir(dir);
        snprintf(err, err_cap, "openat('%s') failed: %s", ent->d_name,
                 strerror(saved));
        return false;
      }
      if (!remove_dir_fd(sub_fd, depth + 1, err, err_cap)) {
        closedir(dir);
        return false;
      }
      if (unlinkat(dir_fd, ent->d_name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
        int saved = errno;
        closedir(dir);
        snprintf(err, err_cap, "unlinkat dir('%s') failed: %s", ent->d_name,
                 strerror(saved));
        return false;
      }
    } else {
      if (unlinkat(dir_fd, ent->d_name, 0) != 0 && errno != ENOENT) {
        int saved = errno;
        closedir(dir);
        snprintf(err, err_cap, "unlinkat('%s') failed: %s", ent->d_name,
                 strerror(saved));
        return false;
      }
    }
  }

  closedir(dir);
  return true;
}

static bool remove_tree_rec(const char *path, int depth, char *err,
                            size_t err_cap) {
  struct stat st;
  if (lstat(path, &st) != 0) {
    if (errno == ENOENT) {
      return true;
    }
    snprintf(err, err_cap, "lstat('%s') failed: %s", path, strerror(errno));
    return false;
  }

  if (!S_ISDIR(st.st_mode)) {
    if (unlink(path) != 0 && errno != ENOENT) {
      snprintf(err, err_cap, "unlink('%s') failed: %s", path, strerror(errno));
      return false;
    }
    return true;
  }

  int dir_fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dir_fd < 0) {
    if (errno == ENOENT) {
      return true;
    }
    snprintf(err, err_cap, "open('%s') failed: %s", path, strerror(errno));
    return false;
  }

  if (!remove_dir_fd(dir_fd, depth, err, err_cap)) {
    return false;
  }

  if (rmdir(path) != 0 && errno != ENOENT) {
    snprintf(err, err_cap, "rmdir('%s') failed: %s", path, strerror(errno));
    return false;
  }
  return true;
}

/* Guard against accidentally deleting "/" or top-level system directories. */
static bool is_safe_remove_target(const char *path) {
  if (!path || path[0] != '/') {
    return false;
  }
  if (strstr(path, "/..") != NULL) {
    return false;
  }
  int slash_count = 0;
  for (const char *p = path; *p != '\0'; p++) {
    if (*p == '/' && p[1] != '\0' && p[1] != '/') {
      slash_count++;
    }
  }
  /* Require at least two path components, e.g. /tmp/foo or /var/lib/foo. */
  return slash_count >= 2;
}

static bool run_git_exec(const char *cwd, const char *const *argv,
                         uint32_t timeout_ms, size_t max_output,
                         const char *http_host, const char *extra_header,
                         YgSandboxResult *res) {
  memset(res, 0, sizeof(*res));
  res->exit_code = -1;

  /* Snapshot allowlisted host env vars before fork so host secrets (API keys,
   * webhook secrets, UI tokens) are never inherited by git subprocesses. */
  static const char *const passthrough_keys[] = {
      "TMPDIR",      "SSL_CERT_FILE", "SSL_CERT_DIR", "GIT_SSL_CAINFO",
      "HTTP_PROXY",  "HTTPS_PROXY",   "NO_PROXY",     "http_proxy",
      "https_proxy", "no_proxy",
  };
  enum {
    PASSTHROUGH_COUNT = sizeof(passthrough_keys) / sizeof(passthrough_keys[0])
  };
  const char *saved_path = getenv("PATH");
  const char *saved_home = getenv("HOME");
  const char *saved_vals[PASSTHROUGH_COUNT];
  for (size_t i = 0; i < PASSTHROUGH_COUNT; i++) {
    saved_vals[i] = getenv(passthrough_keys[i]);
  }

  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  int setup_pipe[2] = {-1, -1};

  if (!yg_posix_pipe_cloexec(out_pipe) || !yg_posix_pipe_cloexec(err_pipe) ||
      !yg_posix_pipe_cloexec(setup_pipe)) {
    snprintf(res->err, sizeof(res->err), "pipe failed: %s", strerror(errno));
    yg_posix_close_pipe(out_pipe);
    yg_posix_close_pipe(err_pipe);
    yg_posix_close_pipe(setup_pipe);
    return false;
  }

  pid_t pid = yg_posix_fork();
  if (pid < 0) {
    snprintf(res->err, sizeof(res->err), "fork failed: %s", strerror(errno));
    yg_posix_close_pipe(out_pipe);
    yg_posix_close_pipe(err_pipe);
    yg_posix_close_pipe(setup_pipe);
    return false;
  }

  if (pid == 0) {
    (void)setpgid(0, 0);
    close(out_pipe[0]);
    close(err_pipe[0]);
    close(setup_pipe[0]);

    yg_posix_dup_stdio(out_pipe[1], err_pipe[1]);

    if (cwd && cwd[0] != '\0' && chdir(cwd) != 0) {
      char emsg[256];
      snprintf(emsg, sizeof(emsg), "chdir('%s') failed: %s", cwd,
               strerror(errno));
      yg_posix_child_fail(setup_pipe[1], emsg);
    }

    yg_posix_scrub_env(
        (saved_path && saved_path[0] != '\0') ? saved_path
                                              : "/usr/local/bin:/usr/bin:/bin",
        (saved_home && saved_home[0] != '\0') ? saved_home : "/tmp");
    for (size_t i = 0; i < PASSTHROUGH_COUNT; i++) {
      if (saved_vals[i] && saved_vals[i][0] != '\0') {
        (void)setenv(passthrough_keys[i], saved_vals[i], 1);
      }
    }

    (void)setenv("GIT_TERMINAL_PROMPT", "0", 1);
    (void)setenv("GIT_CONFIG_NOSYSTEM", "1", 1);
    (void)setenv("GIT_CONFIG_GLOBAL", "/dev/null", 1);

    /* Enforce safe git defaults via GIT_CONFIG_* so untrusted PR repositories
     * cannot execute hooks, fsmonitors, ext:// helpers, or checkout symlinks.
     */
    static const char *const hard_keys[] = {
        "core.hooksPath",     "core.fsmonitor",    "core.symlinks",
        "protocol.ext.allow", "submodule.recurse", "credential.helper",
    };
    static const char *const hard_vals[] = {
        "/dev/null", "false", "false", "never", "false", "",
    };
    size_t cfg_count = sizeof(hard_keys) / sizeof(hard_keys[0]);
    for (size_t i = 0; i < cfg_count; i++) {
      char kname[32];
      char vname[32];
      snprintf(kname, sizeof(kname), "GIT_CONFIG_KEY_%zu", i);
      snprintf(vname, sizeof(vname), "GIT_CONFIG_VALUE_%zu", i);
      (void)setenv(kname, hard_keys[i], 1);
      (void)setenv(vname, hard_vals[i], 1);
    }

    if (extra_header && extra_header[0] != '\0') {
      const char *host = (http_host && http_host[0] != '\0')
                             ? http_host
                             : "https://github.com/";
      char key[256];
      int kn = snprintf(key, sizeof(key), "http.%s.extraHeader", host);
      if (kn <= 0 || (size_t)kn >= sizeof(key)) {
        yg_posix_child_fail(setup_pipe[1], "http_host too long");
      }
      char kname[32];
      char vname[32];
      snprintf(kname, sizeof(kname), "GIT_CONFIG_KEY_%zu", cfg_count);
      snprintf(vname, sizeof(vname), "GIT_CONFIG_VALUE_%zu", cfg_count);
      (void)setenv(kname, key, 1);
      (void)setenv(vname, extra_header, 1);
      cfg_count++;
    }

    char count_buf[16];
    snprintf(count_buf, sizeof(count_buf), "%zu", cfg_count);
    (void)setenv("GIT_CONFIG_COUNT", count_buf, 1);

    execvp("git", (char *const *)argv);
    char emsg[256];
    snprintf(emsg, sizeof(emsg), "execvp('git') failed: %s", strerror(errno));
    yg_posix_child_fail(setup_pipe[1], emsg);
  }

  close(out_pipe[1]);
  close(err_pipe[1]);
  close(setup_pipe[1]);

  return yg_posix_collect_child(pid, out_pipe[0], err_pipe[0], setup_pipe[0],
                                timeout_ms, max_output, res);
}

#endif /* !defined(_WIN32) */

static int l_git_exec(lua_State *L) {
  const char *cwd = lua_isnoneornil(L, 1) ? NULL : luaL_checkstring(L, 1);
  luaL_checktype(L, 2, LUA_TTABLE);

#if defined(_WIN32)
  (void)cwd;
  lua_pushnil(L);
  lua_pushliteral(L, "Windows git.exec is not implemented yet");
  return 2;
#else
  lua_Integer argc = (lua_Integer)lua_rawlen(L, 2);
  if (argc <= 0 || argc > 128) {
    lua_pushnil(L);
    lua_pushliteral(L, "git args must contain between 1 and 128 strings");
    return 2;
  }

  /* Prepend "git" as argv[0] so only the git binary can ever be invoked. */
  const char **argv = calloc((size_t)argc + 2, sizeof(char *));
  if (!argv) {
    lua_pushnil(L);
    lua_pushliteral(L, "out of memory allocating git argv");
    return 2;
  }
  argv[0] = "git";
  for (lua_Integer i = 1; i <= argc; i++) {
    lua_rawgeti(L, 2, i);
    if (lua_type(L, -1) != LUA_TSTRING) {
      lua_pop(L, 1);
      free(argv);
      lua_pushnil(L);
      lua_pushliteral(L, "all git args must be strings");
      return 2;
    }
    argv[i] = lua_tostring(L, -1);
    lua_pop(L, 1);
  }
  argv[argc + 1] = NULL;

  uint32_t timeout_ms = YG_GIT_DEFAULT_TIMEOUT_MS;
  size_t max_output = YG_GIT_DEFAULT_MAX_OUTPUT;
  const char *http_host = NULL;
  const char *extra_header = NULL;

  if (lua_istable(L, 3)) {
    lua_getfield(L, 3, "timeout_ms");
    if (lua_isinteger(L, -1)) {
      lua_Integer v = lua_tointeger(L, -1);
      if (v > 0) {
        timeout_ms = (uint32_t)v;
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 3, "max_output_bytes");
    if (lua_isinteger(L, -1)) {
      lua_Integer v = lua_tointeger(L, -1);
      if (v > 0) {
        max_output = (size_t)v;
      }
    }
    lua_pop(L, 1);

    lua_getfield(L, 3, "http_host");
    if (lua_type(L, -1) == LUA_TSTRING) {
      http_host = lua_tostring(L, -1);
    }
    lua_pop(L, 1);

    lua_getfield(L, 3, "extra_header");
    if (lua_type(L, -1) == LUA_TSTRING) {
      extra_header = lua_tostring(L, -1);
    }
    lua_pop(L, 1);
  }

  YgSandboxResult res;
  bool ok = run_git_exec(cwd, argv, timeout_ms, max_output, http_host,
                         extra_header, &res);
  free(argv);

  if (!ok) {
    lua_pushnil(L);
    lua_pushstring(L, res.err[0] ? res.err : "git execution failed");
    yg_sandbox_result_free(&res);
    return 2;
  }

  lua_createtable(L, 0, 7);
  lua_pushinteger(L, res.exit_code);
  lua_setfield(L, -2, "exit_code");
  lua_pushinteger(L, res.term_signal);
  lua_setfield(L, -2, "term_signal");
  lua_pushboolean(L, res.timed_out ? 1 : 0);
  lua_setfield(L, -2, "timed_out");
  lua_pushlstring(L, res.stdout_data ? res.stdout_data : "", res.stdout_len);
  lua_setfield(L, -2, "stdout");
  lua_pushlstring(L, res.stderr_data ? res.stderr_data : "", res.stderr_len);
  lua_setfield(L, -2, "stderr");
  lua_pushboolean(L, res.stdout_truncated ? 1 : 0);
  lua_setfield(L, -2, "stdout_truncated");
  lua_pushboolean(L, res.stderr_truncated ? 1 : 0);
  lua_setfield(L, -2, "stderr_truncated");

  yg_sandbox_result_free(&res);
  return 1;
#endif
}

static int l_git_mkdir_p(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
#if defined(_WIN32)
  (void)path;
  lua_pushnil(L);
  lua_pushliteral(L, "Windows git.mkdir_p is not implemented yet");
  return 2;
#else
  char err[256];
  err[0] = '\0';
  if (!mkdir_p_impl(path, err, sizeof(err))) {
    lua_pushnil(L);
    lua_pushstring(L, err[0] ? err : "mkdir_p failed");
    return 2;
  }
  lua_pushboolean(L, 1);
  return 1;
#endif
}

static int l_git_remove_dir(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
#if defined(_WIN32)
  (void)path;
  lua_pushnil(L);
  lua_pushliteral(L, "Windows git.remove_dir is not implemented yet");
  return 2;
#else
  if (!is_safe_remove_target(path)) {
    lua_pushnil(L);
    lua_pushliteral(L, "refusing to remove unsafe path");
    return 2;
  }
  char err[256];
  err[0] = '\0';
  if (!remove_tree_rec(path, 0, err, sizeof(err))) {
    lua_pushnil(L);
    lua_pushstring(L, err[0] ? err : "remove_dir failed");
    return 2;
  }
  lua_pushboolean(L, 1);
  return 1;
#endif
}

static int l_git_path_exists(lua_State *L) {
  const char *path = luaL_checkstring(L, 1);
#if defined(_WIN32)
  (void)path;
  lua_pushboolean(L, 0);
  return 1;
#else
  struct stat st;
  lua_pushboolean(L, lstat(path, &st) == 0 ? 1 : 0);
  return 1;
#endif
}

int yg_luaopen_git(lua_State *L) {
  static const luaL_Reg funcs[] = {
      {"exec", l_git_exec},
      {"mkdir_p", l_git_mkdir_p},
      {"remove_dir", l_git_remove_dir},
      {"path_exists", l_git_path_exists},
      {NULL, NULL},
  };
  luaL_newlib(L, funcs);
  return 1;
}
