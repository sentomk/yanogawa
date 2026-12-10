#if defined(__APPLE__)
#define _DARWIN_C_SOURCE
#elif defined(__linux__)
#define _GNU_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "sandbox/posix.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if !defined(__linux__)
#include <pthread.h>
static pthread_mutex_t g_pipe_fork_mu = PTHREAD_MUTEX_INITIALIZER;
#endif

extern char **environ;

void yg_sandbox_result_free(YgSandboxResult *res) {
  if (!res) {
    return;
  }
  free(res->stdout_data);
  free(res->stderr_data);
  memset(res, 0, sizeof(*res));
}

bool yg_posix_pipe_cloexec(int fds[2]) {
  fds[0] = -1;
  fds[1] = -1;
#if defined(__linux__)
  return pipe2(fds, O_CLOEXEC) == 0;
#else
  pthread_mutex_lock(&g_pipe_fork_mu);
  if (pipe(fds) != 0) {
    pthread_mutex_unlock(&g_pipe_fork_mu);
    return false;
  }
  if (fcntl(fds[0], F_SETFD, FD_CLOEXEC) != 0 ||
      fcntl(fds[1], F_SETFD, FD_CLOEXEC) != 0) {
    int saved = errno;
    close(fds[0]);
    close(fds[1]);
    fds[0] = -1;
    fds[1] = -1;
    pthread_mutex_unlock(&g_pipe_fork_mu);
    errno = saved;
    return false;
  }
  pthread_mutex_unlock(&g_pipe_fork_mu);
  return true;
#endif
}

void yg_posix_close_pipe(int fds[2]) {
  if (fds[0] >= 0) {
    close(fds[0]);
    fds[0] = -1;
  }
  if (fds[1] >= 0) {
    close(fds[1]);
    fds[1] = -1;
  }
}

pid_t yg_posix_fork(void) {
#if defined(__linux__)
  return fork();
#else
  pthread_mutex_lock(&g_pipe_fork_mu);
  pid_t pid = fork();
  if (pid != 0) {
    pthread_mutex_unlock(&g_pipe_fork_mu);
  }
  return pid;
#endif
}

void yg_posix_dup_stdio(int out_fd, int err_fd) {
  int devnull = open("/dev/null", O_RDONLY | O_CLOEXEC);
  if (devnull >= 0) {
    if (devnull != STDIN_FILENO) {
      (void)dup2(devnull, STDIN_FILENO);
      close(devnull);
    } else {
      (void)fcntl(STDIN_FILENO, F_SETFD, 0);
    }
  }
  if (out_fd != STDOUT_FILENO) {
    (void)dup2(out_fd, STDOUT_FILENO);
  } else {
    (void)fcntl(STDOUT_FILENO, F_SETFD, 0);
  }
  if (err_fd != STDERR_FILENO) {
    (void)dup2(err_fd, STDERR_FILENO);
  } else {
    (void)fcntl(STDERR_FILENO, F_SETFD, 0);
  }
  if (out_fd > STDERR_FILENO) {
    close(out_fd);
  }
  if (err_fd > STDERR_FILENO && err_fd != out_fd) {
    close(err_fd);
  }
}

void yg_posix_apply_rlimits(uint32_t timeout_ms) {
  rlim_t cpu_secs = (rlim_t)((timeout_ms + 999u) / 1000u) + 2u;
  struct rlimit rl_cpu = {cpu_secs, cpu_secs};
  (void)setrlimit(RLIMIT_CPU, &rl_cpu);

  /* Disallow creating or growing regular files and core dumps inside sandbox.
   */
  struct rlimit rl_fsize = {0, 0};
  (void)setrlimit(RLIMIT_FSIZE, &rl_fsize);

  struct rlimit rl_core = {0, 0};
  (void)setrlimit(RLIMIT_CORE, &rl_core);

  struct rlimit rl_nofile = {64, 64};
  (void)setrlimit(RLIMIT_NOFILE, &rl_nofile);

#if defined(__linux__)
  /* Cap virtual address space (1 GiB) and per-UID tasks to blunt memory and
   * fork bombs while leaving headroom for git/rg threads on the host UID. */
  struct rlimit cur;
  rlim_t as_cap = (rlim_t)(1024ULL * 1024ULL * 1024ULL);
  if (getrlimit(RLIMIT_AS, &cur) == 0 && cur.rlim_max != RLIM_INFINITY &&
      cur.rlim_max < as_cap) {
    as_cap = cur.rlim_max;
  }
  struct rlimit rl_as = {as_cap, as_cap};
  (void)setrlimit(RLIMIT_AS, &rl_as);

  rlim_t nproc_cap = 128;
  if (getrlimit(RLIMIT_NPROC, &cur) == 0 && cur.rlim_max != RLIM_INFINITY &&
      cur.rlim_max < nproc_cap) {
    nproc_cap = cur.rlim_max;
  }
  struct rlimit rl_nproc = {nproc_cap, nproc_cap};
  (void)setrlimit(RLIMIT_NPROC, &rl_nproc);
#endif
}

void yg_posix_scrub_env(const char *path_val, const char *home_val) {
  static char *empty_env[] = {NULL};
  environ = empty_env;
  (void)setenv("PATH", path_val ? path_val : "/usr/bin:/bin", 1);
  (void)setenv("HOME", home_val ? home_val : "/tmp", 1);
  (void)setenv("LC_ALL", "C", 1);
}

void yg_posix_child_fail(int err_fd, const char *msg) {
  if (err_fd >= 0 && msg) {
    size_t len = strlen(msg);
    ssize_t unused = write(err_fd, msg, len);
    (void)unused;
  }
  _exit(127);
}

typedef struct {
  char *data;
  size_t len;
  size_t cap;
  bool truncated;
} DynBuf;

static void dynbuf_append(DynBuf *b, const char *src, size_t n, size_t limit) {
  if (limit == 0 || b->len >= limit) {
    if (n > 0) {
      b->truncated = true;
    }
    return;
  }
  size_t avail = limit - b->len;
  size_t take = n <= avail ? n : avail;
  if (take < n) {
    b->truncated = true;
  }
  if (b->len + take + 1 > b->cap) {
    size_t new_cap = b->cap ? b->cap * 2 : 4096;
    while (new_cap < b->len + take + 1) {
      new_cap *= 2;
    }
    if (new_cap > limit + 1) {
      new_cap = limit + 1;
    }
    char *p = realloc(b->data, new_cap);
    if (!p) {
      b->truncated = true;
      return;
    }
    b->data = p;
    b->cap = new_cap;
  }
  memcpy(b->data + b->len, src, take);
  b->len += take;
  b->data[b->len] = '\0';
}

static uint64_t monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

bool yg_posix_collect_child(pid_t child_pid, int out_fd, int err_fd,
                            int setup_err_fd, uint32_t timeout_ms,
                            size_t max_output_bytes, YgSandboxResult *res) {
  set_nonblock(out_fd);
  set_nonblock(err_fd);
  set_nonblock(setup_err_fd);

  DynBuf out_buf = {0};
  DynBuf err_buf = {0};
  DynBuf setup_buf = {0};

  int fds[3] = {out_fd, err_fd, setup_err_fd};
  DynBuf *bufs[3] = {&out_buf, &err_buf, &setup_buf};
  size_t limits[3] = {max_output_bytes, max_output_bytes, sizeof(res->err) - 1};
  int open_count = 3;

  uint64_t deadline = monotonic_ms() + (uint64_t)timeout_ms;
  bool killed_timeout = false;

  while (open_count > 0) {
    struct pollfd pfds[3];
    int map[3];
    int nfds = 0;
    for (int i = 0; i < 3; i++) {
      if (fds[i] >= 0) {
        pfds[nfds].fd = fds[i];
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        map[nfds] = i;
        nfds++;
      }
    }

    uint64_t now = monotonic_ms();
    int wait_ms = 0;
    if (!killed_timeout) {
      if (now >= deadline) {
        wait_ms = 0;
      } else {
        uint64_t rem = deadline - now;
        wait_ms = rem > 500u ? 500 : (int)rem;
      }
    } else {
      wait_ms = 100;
    }

    int pr = poll(pfds, (nfds_t)nfds, wait_ms);
    if (pr < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }

    if (pr == 0 && !killed_timeout && monotonic_ms() >= deadline) {
      killed_timeout = true;
      (void)kill(-child_pid, SIGKILL);
      (void)kill(child_pid, SIGKILL);
      continue;
    }

    char tmp[4096];
    for (int j = 0; j < nfds; j++) {
      if (pfds[j].revents == 0) {
        continue;
      }
      int idx = map[j];
      for (;;) {
        ssize_t n = read(fds[idx], tmp, sizeof(tmp));
        if (n > 0) {
          dynbuf_append(bufs[idx], tmp, (size_t)n, limits[idx]);
        } else if (n == 0) {
          close(fds[idx]);
          fds[idx] = -1;
          open_count--;
          break;
        } else {
          if (errno == EINTR) {
            continue;
          }
          if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
          }
          close(fds[idx]);
          fds[idx] = -1;
          open_count--;
          break;
        }
      }
    }
  }

  for (int i = 0; i < 3; i++) {
    if (fds[i] >= 0) {
      close(fds[i]);
    }
  }

  int status = 0;
  while (waitpid(child_pid, &status, 0) < 0) {
    if (errno != EINTR) {
      break;
    }
  }

  res->stdout_data = out_buf.data ? out_buf.data : strdup("");
  res->stdout_len = out_buf.len;
  res->stdout_truncated = out_buf.truncated;
  res->stderr_data = err_buf.data ? err_buf.data : strdup("");
  res->stderr_len = err_buf.len;
  res->stderr_truncated = err_buf.truncated;
  res->timed_out = killed_timeout;

  if (setup_buf.len > 0 && setup_buf.data) {
    snprintf(res->err, sizeof(res->err), "%s", setup_buf.data);
    free(setup_buf.data);
    res->exit_code = -1;
    return false;
  }
  free(setup_buf.data);

  if (killed_timeout) {
    res->exit_code = -1;
    res->term_signal = SIGKILL;
  } else if (WIFEXITED(status)) {
    res->exit_code = WEXITSTATUS(status);
    res->term_signal = 0;
  } else if (WIFSIGNALED(status)) {
    res->exit_code = -1;
    res->term_signal = WTERMSIG(status);
  } else {
    res->exit_code = -1;
  }
  return true;
}

/*
 * Traversal-proof, symlink-proof file reader inside worktree_dir
 */

bool yg_fs_read_lines(const char *worktree_dir, const char *rel_path,
                      size_t start_line, size_t end_line, size_t max_bytes,
                      char **out_buf, size_t *out_len, char *err,
                      size_t err_cap) {
  *out_buf = NULL;
  *out_len = 0;

  if (!worktree_dir || !rel_path || rel_path[0] == '\0') {
    snprintf(err, err_cap, "invalid worktree_dir or rel_path");
    return false;
  }
  if (rel_path[0] == '/') {
    snprintf(err, err_cap, "path must be relative to worktree");
    return false;
  }
  if (start_line == 0) {
    start_line = 1;
  }
  if (end_line != 0 && end_line < start_line) {
    snprintf(err, err_cap, "end_line must be >= start_line");
    return false;
  }

  int dir_fd = open(worktree_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dir_fd < 0) {
    snprintf(err, err_cap, "cannot open worktree: %s", strerror(errno));
    return false;
  }

  const char *p = rel_path;
  int file_fd = -1;

  while (*p != '\0') {
    while (*p == '/') {
      p++;
    }
    if (*p == '\0') {
      break;
    }
    const char *slash = strchr(p, '/');
    size_t seg_len = slash ? (size_t)(slash - p) : strlen(p);
    if (seg_len == 0 || seg_len >= 256) {
      snprintf(err, err_cap, "invalid path segment");
      close(dir_fd);
      return false;
    }
    char seg[256];
    memcpy(seg, p, seg_len);
    seg[seg_len] = '\0';

    if (strcmp(seg, ".") == 0 || strcmp(seg, "..") == 0) {
      snprintf(err, err_cap, "path traversal is not allowed");
      close(dir_fd);
      return false;
    }

    bool is_last = (slash == NULL);
    if (!is_last) {
      const char *rest = slash + 1;
      while (*rest == '/') {
        rest++;
      }
      if (*rest == '\0') {
        snprintf(err, err_cap, "target path cannot be a directory");
        close(dir_fd);
        return false;
      }
      int next_fd =
          openat(dir_fd, seg, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      close(dir_fd);
      if (next_fd < 0) {
        snprintf(err, err_cap, "cannot traverse '%s': %s", seg,
                 strerror(errno));
        return false;
      }
      dir_fd = next_fd;
      p = rest;
    } else {
      file_fd = openat(dir_fd, seg, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      close(dir_fd);
      dir_fd = -1;
      if (file_fd < 0) {
        snprintf(err, err_cap, "cannot open '%s': %s", rel_path,
                 strerror(errno));
        return false;
      }
      break;
    }
  }

  if (dir_fd >= 0) {
    close(dir_fd);
  }
  if (file_fd < 0) {
    snprintf(err, err_cap, "empty target path");
    return false;
  }

  struct stat st;
  if (fstat(file_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(file_fd);
    snprintf(err, err_cap, "target is not a regular file");
    return false;
  }

  DynBuf out = {0};
  size_t cur_line = 1;
  char chunk[4096];
  ssize_t nread = 0;

  while ((nread = read(file_fd, chunk, sizeof(chunk))) > 0) {
    for (ssize_t i = 0; i < nread; i++) {
      char c = chunk[i];
      bool in_range =
          (cur_line >= start_line) && (end_line == 0 || cur_line <= end_line);
      if (in_range) {
        if (out.len >= max_bytes) {
          close(file_fd);
          *out_buf = out.data ? out.data : strdup("");
          *out_len = out.len;
          return true;
        }
        dynbuf_append(&out, &c, 1, max_bytes);
      }
      if (c == '\n') {
        cur_line++;
        if (end_line != 0 && cur_line > end_line) {
          close(file_fd);
          *out_buf = out.data ? out.data : strdup("");
          *out_len = out.len;
          return true;
        }
      }
    }
  }

  if (nread < 0) {
    int saved = errno;
    close(file_fd);
    free(out.data);
    snprintf(err, err_cap, "read failed: %s", strerror(saved));
    return false;
  }

  close(file_fd);
  *out_buf = out.data ? out.data : strdup("");
  *out_len = out.len;
  return true;
}
