#ifndef YANOGAWA_SANDBOX_POSIX_H
#define YANOGAWA_SANDBOX_POSIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "sandbox/sandbox.h"

/* Create a pipe with FD_CLOEXEC set on both ends (atomic pipe2 on Linux). */
bool yg_posix_pipe_cloexec(int fds[2]);

/* Close both pipe ends if open and reset descriptors to -1. */
void yg_posix_close_pipe(int fds[2]);

/* Fork helper serialized with pipe creation on platforms lacking pipe2(). */
pid_t yg_posix_fork(void);

/* Redirect stdin to /dev/null and stdout/stderr to the given pipe write ends.
 */
void yg_posix_dup_stdio(int out_fd, int err_fd);

/* Apply common resource limits (CPU seconds, no file writes, open fd cap). */
void yg_posix_apply_rlimits(uint32_t timeout_ms);

/* Reset environment to a minimal safe set so host secrets never leak to
 * children. */
void yg_posix_scrub_env(const char *path_val, const char *home_val);

/* Write a setup error message to err_fd and terminate the child immediately. */
void yg_posix_child_fail(int err_fd, const char *msg);

/*
 * Collect stdout, stderr, and optional setup error from child_pid with timeout
 * and output caps. Closes out_fd, err_fd, and setup_err_fd before returning.
 */
bool yg_posix_collect_child(pid_t child_pid, int out_fd, int err_fd,
                            int setup_err_fd, uint32_t timeout_ms,
                            size_t max_output_bytes, YgSandboxResult *res);

#endif
