#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua_env.h"

static void print_usage(const char *prog) {
  fprintf(stderr,
          "Usage:\n"
          "  %s review --pr <owner/repo#num> [--dry-run]\n"
          "  %s review --local [base_ref] [--head <ref>] [--repo <dir>] [--dry-run]\n"
          "  %s memory list | disable <id>\n"
          "  %s --eval <lua_code>\n"
          "  %s --file <script.lua> [args...]\n",
          prog, prog, prog, prog, prog);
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
