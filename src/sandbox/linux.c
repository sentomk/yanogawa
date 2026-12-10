#ifdef __linux__

#define _GNU_SOURCE

#include "sandbox/posix.h"
#include "sandbox/sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static bool write_text_file(const char *path, const char *text) {
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  size_t len = strlen(text);
  ssize_t n = write(fd, text, len);
  close(fd);
  return n == (ssize_t)len;
}

static unsigned long preserve_vfs_flags(const char *path) {
  struct statvfs sv;
  if (statvfs(path, &sv) != 0) {
    return 0;
  }
  unsigned long flags = 0;
  if (sv.f_flag & ST_NOSUID)
    flags |= MS_NOSUID;
  if (sv.f_flag & ST_NODEV)
    flags |= MS_NODEV;
  if (sv.f_flag & ST_NOEXEC)
    flags |= MS_NOEXEC;
#ifdef ST_NOATIME
  if (sv.f_flag & ST_NOATIME)
    flags |= MS_NOATIME;
#endif
  return flags;
}

static bool bind_mount_ro(const char *src, const char *dst, bool noexec) {
  if (mount(src, dst, NULL, MS_BIND | MS_REC, NULL) != 0) {
    return false;
  }
  unsigned long flags =
      MS_BIND | MS_REMOUNT | MS_RDONLY | MS_REC | preserve_vfs_flags(dst);
  if (noexec) {
    flags |= MS_NOSUID | MS_NODEV | MS_NOEXEC;
  }
  if (mount(NULL, dst, NULL, flags, NULL) != 0) {
    return false;
  }
  return true;
}

/* Install a minimal seccomp-bpf filter denying high-risk kernel interfaces
 * that read-only code inspection tools (git, rg) never need. */
static bool install_seccomp_filter(char *err, size_t err_cap) {
#if defined(__x86_64__)
  const uint32_t expected_arch = AUDIT_ARCH_X86_64;
#elif defined(__aarch64__)
  const uint32_t expected_arch = AUDIT_ARCH_AARCH64;
#else
  (void)err;
  (void)err_cap;
  return true;
#endif

#if defined(__x86_64__) || defined(__aarch64__)
  static const uint32_t denied_syscalls[] = {
      SYS_bpf,
      SYS_ptrace,
      SYS_process_vm_readv,
      SYS_process_vm_writev,
      SYS_keyctl,
      SYS_add_key,
      SYS_request_key,
      SYS_userfaultfd,
      SYS_perf_event_open,
      SYS_kexec_load,
      SYS_unshare,
      SYS_setns,
      SYS_mount,
      SYS_umount2,
      SYS_pivot_root,
      SYS_open_by_handle_at,
      SYS_init_module,
      SYS_finit_module,
      SYS_delete_module,
#ifdef SYS_io_uring_setup
      SYS_io_uring_setup,
#endif
#ifdef SYS_io_uring_enter
      SYS_io_uring_enter,
#endif
#ifdef SYS_io_uring_register
      SYS_io_uring_register,
#endif
  };

  enum {
    DENY_COUNT = sizeof(denied_syscalls) / sizeof(denied_syscalls[0]),
    MAX_INSNS = 6 + DENY_COUNT * 2,
  };
  struct sock_filter filter[MAX_INSNS];
  size_t n = 0;

  /* 1. Verify syscall architecture to prevent compat ABI bypass. */
  filter[n++] = (struct sock_filter)BPF_STMT(
      BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, arch));
  filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
                                             expected_arch, 1, 0);
  filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K,
                                             SECCOMP_RET_KILL_PROCESS);

  /* 2. Load syscall number and reject blocked syscalls with EPERM. */
  filter[n++] = (struct sock_filter)BPF_STMT(
      BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, nr));
  for (size_t i = 0; i < DENY_COUNT; i++) {
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K,
                                               denied_syscalls[i], 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(
        BPF_RET | BPF_K, SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA));
  }

  /* 3. Allow remaining syscalls inside the already-isolated namespaces. */
  filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);

  struct sock_fprog prog;
  prog.len = (unsigned short)n;
  prog.filter = filter;

  if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) != 0) {
    snprintf(err, err_cap, "prctl(PR_SET_SECCOMP) failed: %s", strerror(errno));
    return false;
  }
  return true;
#endif
}

static bool setup_linux_root(const char *newroot, const char *worktree_real,
                             uid_t uid, gid_t gid, char *err, size_t err_cap) {
  if (unshare(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWNET | CLONE_NEWPID |
              CLONE_NEWIPC | CLONE_NEWUTS) != 0) {
    snprintf(err, err_cap, "unshare failed: %s", strerror(errno));
    return false;
  }

  /* Required before writing gid_map in unprivileged user namespaces. */
  (void)write_text_file("/proc/self/setgroups", "deny\n");

  char map_buf[64];
  snprintf(map_buf, sizeof(map_buf), "0 %u 1\n", (unsigned)uid);
  if (!write_text_file("/proc/self/uid_map", map_buf)) {
    snprintf(err, err_cap, "failed to write uid_map: %s", strerror(errno));
    return false;
  }
  snprintf(map_buf, sizeof(map_buf), "0 %u 1\n", (unsigned)gid);
  if (!write_text_file("/proc/self/gid_map", map_buf)) {
    snprintf(err, err_cap, "failed to write gid_map: %s", strerror(errno));
    return false;
  }

  if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
    snprintf(err, err_cap, "mount MS_PRIVATE failed: %s", strerror(errno));
    return false;
  }

  if (mount("tmpfs", newroot, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC,
            "size=16m,mode=0755") != 0) {
    snprintf(err, err_cap, "mount tmpfs newroot failed: %s", strerror(errno));
    return false;
  }

  char p_usr[PATH_MAX];
  char p_work[PATH_MAX];
  char p_tmp[PATH_MAX];
  char p_dev[PATH_MAX];
  char p_devnull[PATH_MAX];
  char p_old[PATH_MAX];
  char p_link[PATH_MAX];

  snprintf(p_usr, sizeof(p_usr), "%s/usr", newroot);
  snprintf(p_work, sizeof(p_work), "%s/work", newroot);
  snprintf(p_tmp, sizeof(p_tmp), "%s/tmp", newroot);
  snprintf(p_dev, sizeof(p_dev), "%s/dev", newroot);
  snprintf(p_devnull, sizeof(p_devnull), "%s/dev/null", newroot);
  snprintf(p_old, sizeof(p_old), "%s/oldroot", newroot);

  if (mkdir(p_usr, 0755) != 0 || mkdir(p_work, 0755) != 0 ||
      mkdir(p_tmp, 01777) != 0 || mkdir(p_dev, 0755) != 0 ||
      mkdir(p_old, 0755) != 0) {
    snprintf(err, err_cap, "mkdir inside newroot failed: %s", strerror(errno));
    return false;
  }

  /* Debian 12 usr-merged layout: /bin, /lib, /lib64 symlink into /usr. */
  snprintf(p_link, sizeof(p_link), "%s/bin", newroot);
  if (symlink("usr/bin", p_link) != 0)
    return false;
  snprintf(p_link, sizeof(p_link), "%s/lib", newroot);
  if (symlink("usr/lib", p_link) != 0)
    return false;
  snprintf(p_link, sizeof(p_link), "%s/lib64", newroot);
  if (symlink("usr/lib64", p_link) != 0)
    return false;

  if (!bind_mount_ro("/usr", p_usr, false)) {
    snprintf(err, err_cap, "ro bind /usr failed: %s", strerror(errno));
    return false;
  }
  if (!bind_mount_ro(worktree_real, p_work, true)) {
    snprintf(err, err_cap, "ro bind worktree failed: %s", strerror(errno));
    return false;
  }

  int null_fd = open(p_devnull, O_CREAT | O_WRONLY | O_CLOEXEC, 0666);
  if (null_fd < 0) {
    snprintf(err, err_cap, "create /dev/null mountpoint failed: %s",
             strerror(errno));
    return false;
  }
  close(null_fd);
  if (mount("/dev/null", p_devnull, NULL, MS_BIND, NULL) != 0) {
    snprintf(err, err_cap, "bind /dev/null failed: %s", strerror(errno));
    return false;
  }

  if (syscall(SYS_pivot_root, newroot, p_old) != 0) {
    snprintf(err, err_cap, "pivot_root failed: %s", strerror(errno));
    return false;
  }
  if (chdir("/") != 0) {
    snprintf(err, err_cap, "chdir('/') failed: %s", strerror(errno));
    return false;
  }
  if (umount2("/oldroot", MNT_DETACH) != 0) {
    snprintf(err, err_cap, "umount2(/oldroot) failed: %s", strerror(errno));
    return false;
  }
  (void)rmdir("/oldroot");

  if (chdir("/work") != 0) {
    snprintf(err, err_cap, "chdir('/work') failed: %s", strerror(errno));
    return false;
  }
  return true;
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

  char newroot_tmpl[] = "/tmp/yg-sb-XXXXXX";
  if (!mkdtemp(newroot_tmpl)) {
    snprintf(res->err, sizeof(res->err), "mkdtemp failed: %s", strerror(errno));
    return false;
  }

  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  int setup_pipe[2] = {-1, -1};

  if (!yg_posix_pipe_cloexec(out_pipe) || !yg_posix_pipe_cloexec(err_pipe) ||
      !yg_posix_pipe_cloexec(setup_pipe)) {
    snprintf(res->err, sizeof(res->err), "pipe failed: %s", strerror(errno));
    yg_posix_close_pipe(out_pipe);
    yg_posix_close_pipe(err_pipe);
    yg_posix_close_pipe(setup_pipe);
    rmdir(newroot_tmpl);
    return false;
  }

  uint32_t timeout_ms =
      opts->timeout_ms ? opts->timeout_ms : YG_SANDBOX_DEFAULT_TIMEOUT_MS;
  size_t max_output = opts->max_output_bytes ? opts->max_output_bytes
                                             : YG_SANDBOX_DEFAULT_MAX_OUTPUT;
  uid_t uid = getuid();
  gid_t gid = getgid();

  pid_t pid = yg_posix_fork();
  if (pid < 0) {
    snprintf(res->err, sizeof(res->err), "fork failed: %s", strerror(errno));
    yg_posix_close_pipe(out_pipe);
    yg_posix_close_pipe(err_pipe);
    yg_posix_close_pipe(setup_pipe);
    rmdir(newroot_tmpl);
    return false;
  }

  if (pid == 0) {
    (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
    (void)setpgid(0, 0);

    close(out_pipe[0]);
    close(err_pipe[0]);
    close(setup_pipe[0]);

    char s_err[256];
    s_err[0] = '\0';
    if (!setup_linux_root(newroot_tmpl, worktree_real, uid, gid, s_err,
                          sizeof(s_err))) {
      yg_posix_child_fail(setup_pipe[1],
                          s_err[0] ? s_err : "linux sandbox setup failed");
    }

    /* Fork grandchild so CLONE_NEWPID takes effect as PID 1. */
    pid_t grand = fork();
    if (grand < 0) {
      yg_posix_child_fail(setup_pipe[1], "grandchild fork failed");
    }
    if (grand == 0) {
      (void)prctl(PR_SET_PDEATHSIG, SIGKILL);

      yg_posix_dup_stdio(out_pipe[1], err_pipe[1]);

      if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
        yg_posix_child_fail(setup_pipe[1], "prctl(PR_SET_NO_NEW_PRIVS) failed");
      }
      yg_posix_apply_rlimits(timeout_ms);
      char sec_err[256];
      sec_err[0] = '\0';
      if (!install_seccomp_filter(sec_err, sizeof(sec_err))) {
        yg_posix_child_fail(setup_pipe[1],
                            sec_err[0] ? sec_err : "seccomp setup failed");
      }
      yg_posix_scrub_env("/usr/bin:/bin", "/tmp");

      execvp(opts->argv[0], (char *const *)opts->argv);
      char emsg[256];
      snprintf(emsg, sizeof(emsg), "execvp('%s') failed: %s", opts->argv[0],
               strerror(errno));
      yg_posix_child_fail(setup_pipe[1], emsg);
    }

    close(out_pipe[1]);
    close(err_pipe[1]);
    close(setup_pipe[1]);

    int gstatus = 0;
    while (waitpid(grand, &gstatus, 0) < 0) {
      if (errno != EINTR)
        break;
    }
    if (WIFEXITED(gstatus)) {
      _exit(WEXITSTATUS(gstatus));
    }
    if (WIFSIGNALED(gstatus)) {
      _exit(128 + WTERMSIG(gstatus));
    }
    _exit(1);
  }

  close(out_pipe[1]);
  close(err_pipe[1]);
  close(setup_pipe[1]);

  bool ok = yg_posix_collect_child(pid, out_pipe[0], err_pipe[0], setup_pipe[0],
                                   timeout_ms, max_output, res);
  (void)rmdir(newroot_tmpl);
  return ok;
}

#else
typedef int yanogawa_sandbox_linux_placeholder;
#endif
