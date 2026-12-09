#ifdef __APPLE__

#define _DARWIN_C_SOURCE

#include "sandbox/posix.h"
#include "sandbox/sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Apple libSystem Seatbelt entry points (declared directly to avoid macOS 10.8
 * deprecation warnings from <sandbox.h>). */
extern int sandbox_init(const char *profile, uint64_t flags, char **errorbuf);
extern void sandbox_free_error(char *errorbuf);

/* Escape '"' and '\\' for SBPL string literals to prevent profile injection. */
static bool escape_sbpl_path(const char *src, char *dst, size_t dst_cap) {
  size_t j = 0;
  for (size_t i = 0; src[i] != '\0'; i++) {
    char c = src[i];
    if (c == '"' || c == '\\') {
      if (j + 2 >= dst_cap)
        return false;
      dst[j++] = '\\';
      dst[j++] = c;
    } else {
      if (j + 1 >= dst_cap)
        return false;
      dst[j++] = c;
    }
  }
  dst[j] = '\0';
  return true;
}

static bool build_seatbelt_profile(const char *worktree_real, char *out,
                                   size_t out_cap) {
  char escaped[PATH_MAX * 2];
  if (!escape_sbpl_path(worktree_real, escaped, sizeof(escaped))) {
    return false;
  }
  int n = snprintf(out, out_cap,
                   "(version 1)\n"
                   "(deny default)\n"
                   "(allow process-exec)\n"
                   "(allow process-fork)\n"
                   "(allow signal (target self))\n"
                   "(allow process-info* (target self))\n"
                   "(allow sysctl-read)\n"
                   "(allow file-read-metadata)\n"
                   "(allow file-map-executable\n"
                   "  (subpath \"/usr/lib\")\n"
                   "  (subpath \"/usr/bin\")\n"
                   "  (subpath \"/bin\")\n"
                   "  (subpath \"/System\")\n"
                   "  (subpath \"/Library/Apple\")\n"
                   "  (subpath \"/Library/Developer/CommandLineTools\")\n"
                   "  (subpath \"/Applications/Xcode.app/Contents/Developer\")\n"
                   "  (subpath \"/opt/homebrew\")\n"
                   "  (subpath \"/usr/local\"))\n"
                   "(allow file-read*\n"
                   "  (literal \"/\")\n"
                   "  (subpath \"/usr/lib\")\n"
                   "  (subpath \"/usr/bin\")\n"
                   "  (subpath \"/bin\")\n"
                   "  (subpath \"/System\")\n"
                   "  (subpath \"/Library/Apple\")\n"
                   "  (subpath \"/Library/Developer/CommandLineTools\")\n"
                   "  (subpath \"/Applications/Xcode.app/Contents/Developer\")\n"
                   "  (subpath \"/opt/homebrew\")\n"
                   "  (subpath \"/usr/local\")\n"
                   "  (subpath \"%s\")\n"
                   "  (literal \"/dev/null\")\n"
                   "  (literal \"/dev/urandom\")\n"
                   "  (literal \"/dev/random\"))\n"
                   "(allow file-write* (literal \"/dev/null\"))\n",
                   escaped);
  return n > 0 && (size_t)n < out_cap;
}

bool yg_sandbox_run(const YgSandboxOpts *opts, YgSandboxResult *res) {
  memset(res, 0, sizeof(*res));
  res->exit_code = -1;

  if (!opts || !opts->worktree_dir || !opts->argv || !opts->argv[0]) {
    snprintf(res->err, sizeof(res->err), "invalid sandbox options");
    return false;
  }

  char worktree_real[PATH_MAX];
  if (!realpath(opts->worktree_dir, worktree_real)) {
    snprintf(res->err, sizeof(res->err), "invalid worktree_dir: %s",
             strerror(errno));
    return false;
  }

  char profile[PATH_MAX * 2 + 2048];
  if (!build_seatbelt_profile(worktree_real, profile, sizeof(profile))) {
    snprintf(res->err, sizeof(res->err), "worktree path too long for SBPL");
    return false;
  }

  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  int setup_pipe[2] = {-1, -1};

  if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0 || pipe(setup_pipe) != 0) {
    snprintf(res->err, sizeof(res->err), "pipe failed: %s", strerror(errno));
    if (out_pipe[0] >= 0) {
      close(out_pipe[0]);
      close(out_pipe[1]);
    }
    if (err_pipe[0] >= 0) {
      close(err_pipe[0]);
      close(err_pipe[1]);
    }
    if (setup_pipe[0] >= 0) {
      close(setup_pipe[0]);
      close(setup_pipe[1]);
    }
    return false;
  }
  (void)fcntl(setup_pipe[1], F_SETFD, FD_CLOEXEC);

  uint32_t timeout_ms =
      opts->timeout_ms ? opts->timeout_ms : YG_SANDBOX_DEFAULT_TIMEOUT_MS;
  size_t max_output = opts->max_output_bytes ? opts->max_output_bytes
                                             : YG_SANDBOX_DEFAULT_MAX_OUTPUT;

  pid_t pid = fork();
  if (pid < 0) {
    snprintf(res->err, sizeof(res->err), "fork failed: %s", strerror(errno));
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(err_pipe[0]);
    close(err_pipe[1]);
    close(setup_pipe[0]);
    close(setup_pipe[1]);
    return false;
  }

  if (pid == 0) {
    (void)setpgid(0, 0);

    close(out_pipe[0]);
    close(err_pipe[0]);
    close(setup_pipe[0]);

    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      (void)dup2(devnull, STDIN_FILENO);
      if (devnull > STDERR_FILENO)
        close(devnull);
    }
    (void)dup2(out_pipe[1], STDOUT_FILENO);
    (void)dup2(err_pipe[1], STDERR_FILENO);
    if (out_pipe[1] > STDERR_FILENO)
      close(out_pipe[1]);
    if (err_pipe[1] > STDERR_FILENO)
      close(err_pipe[1]);

    if (chdir(worktree_real) != 0) {
      yg_posix_child_fail(setup_pipe[1], "chdir(worktree) failed");
    }

    char *sb_err = NULL;
    if (sandbox_init(profile, 0, &sb_err) != 0) {
      char emsg[256];
      snprintf(emsg, sizeof(emsg), "sandbox_init failed: %s",
               sb_err ? sb_err : "unknown");
      if (sb_err)
        sandbox_free_error(sb_err);
      yg_posix_child_fail(setup_pipe[1], emsg);
    }

    yg_posix_apply_rlimits(timeout_ms);
    yg_posix_scrub_env(
        "/opt/homebrew/bin:/usr/local/bin:"
        "/Library/Developer/CommandLineTools/usr/bin:"
        "/Applications/Xcode.app/Contents/Developer/usr/bin:/usr/bin:/bin",
        worktree_real);

    execvp(opts->argv[0], (char *const *)opts->argv);
    char emsg[256];
    snprintf(emsg, sizeof(emsg), "execvp('%s') failed: %s", opts->argv[0],
             strerror(errno));
    yg_posix_child_fail(setup_pipe[1], emsg);
  }

  close(out_pipe[1]);
  close(err_pipe[1]);
  close(setup_pipe[1]);

  return yg_posix_collect_child(pid, out_pipe[0], err_pipe[0], setup_pipe[0],
                                timeout_ms, max_output, res);
}

#else
typedef int yanogawa_sandbox_darwin_placeholder;
#endif
