#ifdef _WIN32

#include "sandbox/sandbox.h"

#include <stdio.h>
#include <string.h>

void yg_sandbox_result_free(YgSandboxResult *res) {
  if (res) {
    memset(res, 0, sizeof(*res));
  }
}

bool yg_sandbox_run(const YgSandboxOpts *opts, YgSandboxResult *res) {
  (void)opts;
  memset(res, 0, sizeof(*res));
  res->exit_code = -1;
  snprintf(res->err, sizeof(res->err),
           "Windows AppContainer sandbox is not implemented yet");
  return false;
}

bool yg_fs_read_lines(const char *worktree_dir, const char *rel_path,
                      size_t start_line, size_t end_line, size_t max_bytes,
                      char **out_buf, size_t *out_len, char *err,
                      size_t err_cap) {
  (void)worktree_dir;
  (void)rel_path;
  (void)start_line;
  (void)end_line;
  (void)max_bytes;
  *out_buf = NULL;
  *out_len = 0;
  snprintf(err, err_cap, "Windows fs.read_lines is not implemented yet");
  return false;
}

#else
typedef int yanogawa_sandbox_windows_placeholder;
#endif
