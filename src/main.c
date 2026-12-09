#include <stdio.h>
#include <string.h>

#include "lua_env.h"

static void print_usage(const char *prog) {
  fprintf(stderr,
          "Usage:\n"
          "  %s --eval <lua_code>\n"
          "  %s --file <script.lua>\n",
          prog, prog);
}

int main(int argc, char **argv) {
  if (argc < 3) {
    print_usage(argv[0]);
    return 2;
  }

  lua_State *L = yg_lua_new("./lua");
  if (!L) {
    fprintf(stderr, "yanogawa: failed to initialize Lua state\n");
    return 1;
  }

  int rc = 0;
  if (strcmp(argv[1], "--eval") == 0) {
    rc = yg_lua_eval_string(L, argv[2], "=(cli)");
  } else if (strcmp(argv[1], "--file") == 0) {
    rc = yg_lua_eval_file(L, argv[2]);
  } else {
    print_usage(argv[0]);
    rc = 2;
  }

  lua_close(L);
  return rc;
}
