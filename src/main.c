#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#elif !defined(_WIN32)
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua_env.h"
#include "server.h"
#include "yyjson.h"

static void print_usage(const char *prog) {
  fprintf(stderr,
          "Usage:\n"
          "  %s serve [--config <yanogawa.json>] [--listen <addr>] "
          "[--workers <n>] [--web-dir <dir>]\n"
          "  %s review --pr <owner/repo#num> [--dry-run] [--config <path>]\n"
          "  %s review --local [base_ref] [--head <ref>] [--repo <dir>]\n"
          "  %s memory list | disable <id>\n"
          "  %s --eval <lua_code>\n"
          "  %s --file <script.lua> [args...]\n",
          prog, prog, prog, prog, prog, prog);
}

static bool file_exists(const char *path) {
  if (!path || path[0] == '\0') {
    return false;
  }
  FILE *fp = fopen(path, "rb");
  if (!fp) {
    return false;
  }
  fclose(fp);
  return true;
}

static void set_env_var(const char *k, const char *v) {
  if (!k || !v) {
    return;
  }
#if defined(_WIN32)
  _putenv_s(k, v);
#else
  (void)setenv(k, v, 1);
#endif
}

static const char *json_get_str(yyjson_val *obj, const char *key) {
  if (!obj || !yyjson_is_obj(obj)) {
    return NULL;
  }
  yyjson_val *v = yyjson_obj_get(obj, key);
  return (v && yyjson_is_str(v)) ? yyjson_get_str(v) : NULL;
}

static int json_get_int(yyjson_val *obj, const char *key, int fallback) {
  if (!obj || !yyjson_is_obj(obj)) {
    return fallback;
  }
  yyjson_val *v = yyjson_obj_get(obj, key);
  return (v && yyjson_is_int(v)) ? (int)yyjson_get_sint(v) : fallback;
}

static const char *find_config_flag(int argc, char **argv) {
  for (int i = 1; i + 1 < argc; i++) {
    if (strcmp(argv[i], "--config") == 0) {
      return argv[i + 1];
    }
  }
  return NULL;
}

static int run_serve_cmd(int argc, char **argv, const char *default_lua_dir,
                         yyjson_val *cfg_root, const char *config_path) {
  const char *listen_addr = json_get_str(cfg_root, "listen_addr");
  const char *env_listen = getenv("YANOGAWA_LISTEN_ADDR");
  if (env_listen && env_listen[0] != '\0') {
    listen_addr = env_listen;
  }
  if (!listen_addr || listen_addr[0] == '\0') {
    listen_addr = "http://127.0.0.1:3000";
  }

  const char *lua_dir = default_lua_dir;
  const char *web_dir = json_get_str(cfg_root, "web_dir");
  const char *env_web = getenv("YANOGAWA_WEB_DIR");
  if (env_web && env_web[0] != '\0') {
    web_dir = env_web;
  }
  if (!web_dir || web_dir[0] == '\0') {
    web_dir = "";
  }

  int workers = json_get_int(cfg_root, "workers", 4);
  const char *workers_env = getenv("YANOGAWA_WORKERS");
  if (workers_env && workers_env[0] != '\0') {
    int v = atoi(workers_env);
    if (v > 0) {
      workers = v;
    }
  }

  for (int i = 2; i < argc; i++) {
    if (strcmp(argv[i], "--listen") == 0 && i + 1 < argc) {
      listen_addr = argv[++i];
    } else if (strcmp(argv[i], "--workers") == 0 && i + 1 < argc) {
      workers = atoi(argv[++i]);
    } else if (strcmp(argv[i], "--web-dir") == 0 && i + 1 < argc) {
      web_dir = argv[++i];
    } else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
      i++; /* already loaded */
    } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      print_usage(argv[0]);
      return 0;
    } else {
      fprintf(stderr, "yanogawa: unknown serve option '%s'\n", argv[i]);
      return 2;
    }
  }

  yyjson_val *gh_obj = cfg_root ? yyjson_obj_get(cfg_root, "github") : NULL;
  const char *secret = json_get_str(gh_obj, "webhook_secret");
  const char *env_secret = getenv("GITHUB_WEBHOOK_SECRET");
  if (env_secret && env_secret[0] != '\0') {
    secret = env_secret;
  }

  const char *ui_token = json_get_str(cfg_root, "ui_token");
  const char *env_ui_token = getenv("YANOGAWA_UI_TOKEN");
  if (env_ui_token && env_ui_token[0] != '\0') {
    ui_token = env_ui_token;
  }

  const char *allow_env = getenv("YANOGAWA_ALLOW_UNSIGNED_WEBHOOK");
  bool allow_unsigned = (allow_env && strcmp(allow_env, "1") == 0);

  YgServerOpts opts = {
      .listen_addr = listen_addr,
      .lua_dir = lua_dir,
      .web_dir = web_dir,
      .webhook_secret = secret,
      .ui_token = ui_token,
      .config_path = cfg_root ? config_path : NULL,
      .workers = workers,
      .allow_unsigned = allow_unsigned,
  };
  return yg_server_run(&opts);
}

int main(int argc, char **argv) {
  if (argc < 2) {
    print_usage(argv[0]);
    return 2;
  }

  const char *config_path = find_config_flag(argc, argv);
  bool config_explicit = (config_path != NULL);
  if (!config_path) {
    const char *env_cfg = getenv("YANOGAWA_CONFIG");
    if (env_cfg && env_cfg[0] != '\0') {
      config_path = env_cfg;
      config_explicit = true;
    } else if (file_exists("./yanogawa.json")) {
      config_path = "./yanogawa.json";
    }
  }

  yyjson_doc *cfg_doc = NULL;
  yyjson_val *cfg_root = NULL;
  if (config_path) {
    yyjson_read_err jerr;
    cfg_doc = yyjson_read_file(config_path, 0, NULL, &jerr);
    if (!cfg_doc) {
      if (config_explicit) {
        fprintf(stderr, "yanogawa: failed to read config '%s': %s\n",
                config_path, jerr.msg ? jerr.msg : "parse error");
        return 1;
      }
    } else {
      cfg_root = yyjson_doc_get_root(cfg_doc);
      if (!yyjson_is_obj(cfg_root)) {
        fprintf(stderr, "yanogawa: config '%s' must be a JSON object\n",
                config_path);
        yyjson_doc_free(cfg_doc);
        return 1;
      }
      set_env_var("YANOGAWA_CONFIG", config_path);
    }
  }

  const char *lua_dir = json_get_str(cfg_root, "lua_dir");
  const char *env_lua = getenv("YANOGAWA_LUA_DIR");
  if (env_lua && env_lua[0] != '\0') {
    lua_dir = env_lua;
  }
  if (!lua_dir || lua_dir[0] == '\0') {
    lua_dir = "./lua";
  }

  if (strcmp(argv[1], "serve") == 0) {
    int rc = run_serve_cmd(argc, argv, lua_dir, cfg_root, config_path);
    yyjson_doc_free(cfg_doc);
    return rc;
  }

  lua_State *L = yg_lua_new(lua_dir);
  if (!L) {
    fprintf(stderr, "yanogawa: failed to initialize Lua state\n");
    yyjson_doc_free(cfg_doc);
    return 1;
  }

  int rc = 0;
  if (strcmp(argv[1], "--eval") == 0) {
    if (argc < 3) {
      print_usage(argv[0]);
      yg_lua_close(L);
      yyjson_doc_free(cfg_doc);
      return 2;
    }
    yg_lua_set_args(L, argc, argv);
    rc = yg_lua_eval_string(L, argv[2], "=(cli)");
  } else if (strcmp(argv[1], "--file") == 0) {
    if (argc < 3) {
      print_usage(argv[0]);
      yg_lua_close(L);
      yyjson_doc_free(cfg_doc);
      return 2;
    }
    yg_lua_set_args(L, argc - 2, argv + 2);
    rc = yg_lua_eval_file(L, argv[2]);
  } else {
    yg_lua_set_args(L, argc, argv);
    char cli_path[1024];
    int n = snprintf(cli_path, sizeof(cli_path), "%s/cli.lua", lua_dir);
    if (n <= 0 || (size_t)n >= sizeof(cli_path)) {
      fprintf(stderr, "yanogawa: YANOGAWA_LUA_DIR path too long\n");
      yg_lua_close(L);
      yyjson_doc_free(cfg_doc);
      return 1;
    }
    if (file_exists(cli_path)) {
      rc = yg_lua_eval_file(L, cli_path);
    } else {
      rc = yg_lua_eval_string(L, "require('cli')", "=(cli)");
    }
  }

  yg_lua_close(L);
  yyjson_doc_free(cfg_doc);
  return rc;
}
