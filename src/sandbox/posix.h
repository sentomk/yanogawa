#ifndef YANOGAWA_SANDBOX_POSIX_H
#define YANOGAWA_SANDBOX_POSIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "sandbox/sandbox.h"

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
