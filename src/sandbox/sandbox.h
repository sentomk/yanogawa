#ifndef YANOGAWA_SANDBOX_H
#define YANOGAWA_SANDBOX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define YG_SANDBOX_DEFAULT_TIMEOUT_MS 10000u
#define YG_SANDBOX_DEFAULT_MAX_OUTPUT (2u * 1024u * 1024u)

typedef struct {
  const char *worktree_dir;
  const char *const *argv; /* NULL-terminated argument vector */
  uint32_t timeout_ms;
  size_t max_output_bytes;
} YgSandboxOpts;

typedef struct {
  int exit_code;   /* >= 0 on normal exit, -1 on signal or timeout */
  int term_signal; /* > 0 if terminated by signal */
  bool timed_out;
  bool stdout_truncated;
  bool stderr_truncated;
  char *stdout_data;
  size_t stdout_len;
  char *stderr_data;
  size_t stderr_len;
  char err[256]; /* non-empty on sandbox setup failure */
} YgSandboxResult;

/* Execute argv inside an isolated read-only, network-disabled sandbox rooted at
 * worktree_dir. */
bool yg_sandbox_run(const YgSandboxOpts *opts, YgSandboxResult *res);

/* Release heap buffers allocated inside res. */
void yg_sandbox_result_free(YgSandboxResult *res);

/*
 * Read 1-based inclusive line range [start_line, end_line] from rel_path inside
 * worktree_dir. Blocks absolute paths, ".." traversal, and symlinks at every
 * path component. Caller frees *out_buf with free().
 */
bool yg_fs_read_lines(const char *worktree_dir, const char *rel_path,
                      size_t start_line, size_t end_line, size_t max_bytes,
                      char **out_buf, size_t *out_len, char *err,
                      size_t err_cap);

#endif
