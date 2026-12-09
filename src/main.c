#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua_env.h"
#include "server.h"

static void print_usage(const char *prog) {
  fprintf(stderr,
          "Usage:\n"
          "  %s serve [--listen <addr>] [--workers <n>]\n"
          "  %s review --pr <owner/repo#num> [--dry-run]\n"
          "  %s review --local [base_ref] [--head <ref>] [--repo <dir>]\n"
          "  %s memory list | disable <id>\n"
          "  %s --eval <lua_code>\n"
          "  %s --file <script.lua> [args...]\n",
          prog, prog, prog, prog, prog, prog);
}

static int run_serve_cmd(int argc, char **argv, const char *lua_dir) {
  const char *listen_addr = getenv("YANOGAWA_LISTEN_ADDR");
  if (!listen_addr || listen_addr[0] == '\0') {
    listen_addr = "http://127.0.0.1:3000";
  }

  int workers = 4;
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
    } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      print_usage(argv[0]);
      return 0;
    } else {
      fprintf(stderr, "yanogawa: unknown serve option '%s'\n", argv[i]);
      return 2;
    }
  }

  const char *secret = getenv("GITHUB_WEBHOOK_SECRET");
  const char *allow_env = getenv("YANOGAWA_ALLOW_UNSIGNED_WEBHOOK");
  bool allow_unsigned = (allow_env && strcmp(allow_env, "1") == 0);

  YgServerOpts opts = {
      .listen_addr = listen_addr,
      .lua_dir = lua_dir,
      .webhook_secret = secret,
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

  const char *lua_dir = getenv("YANOGAWA_LUA_DIR");
  if (!lua_dir || lua_dir[0] == '\0') {
    lua_dir = "./lua";
  }

  if (strcmp(argv[1], "serve") == 0) {
    return run_serve_cmd(argc, argv, lua_dir);
  }

  lua_State *L = yg_lua_new(lua_dir);
  if (!L) {
    fprintf(stderr, "yanogawa: failed to initialize Lua state\n");
    return 1;
  }

  int rc = 0;
  if (strcmp(argv[1], "--eval") == 0) {
    if (argc < 3) {
      print_usage(argv[0]);
      lua_close(L);
      return 2;
    }
    yg_lua_set_args(L, argc, argv);
    rc = yg_lua_eval_string(L, argv[2], "=(cli)");
  } else if (strcmp(argv[1], "--file") == 0) {
    if (argc < 3) {
      print_usage(argv[0]);
      lua_close(L);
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
      lua_close(L);
      return 1;
    }
    rc = yg_lua_eval_file(L, cli_path);
  }

  lua_close(L);
  return rc;
}
