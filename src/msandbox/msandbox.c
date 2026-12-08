/*
 * msandbox — ModernWM Zero-Dependency Linux Sandbox Runner
 *
 * Isolates applications inside a per-workspace sandbox using native Linux
 * kernel primitives (zero external dependencies — no bubblewrap/podman/flatpak):
 *   1. User, mount, PID, IPC, UTS, and optional network namespaces (unshare)
 *   2. Minimal tmpfs newroot + pivot_root hiding real $HOME and host /run/user
 *   3. Private /proc, isolated /tmp, per-workspace vault HOME (tmpfs for ephemeral)
 *   4. Landlock LSM (ABI v1–v6+) strict filesystem, net, ioctl_dev & scope policy
 *   5. PID-1 init/reaper loop, close_range() FD scrub, allowlisted clearenv()
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "../common/mwm_sandbox_policy.h"
#include "../common/modernwm-common.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* Portable Landlock LSM ABI v1–v6+ definitions without coupling to host header version */
struct mwm_ll_ruleset_attr {
  uint64_t handled_access_fs;
  uint64_t handled_access_net;
  uint64_t scoped;
};

struct mwm_ll_path_beneath_attr {
  uint64_t allowed_access;
  int32_t parent_fd;
} __attribute__((packed));

#define MWM_LL_RULE_PATH_BENEATH        1
#define MWM_LL_CREATE_RULESET_VERSION   (1U << 0)

#define MWM_LL_FS_EXECUTE               (1ULL << 0)
#define MWM_LL_FS_WRITE_FILE            (1ULL << 1)
#define MWM_LL_FS_READ_FILE             (1ULL << 2)
#define MWM_LL_FS_READ_DIR              (1ULL << 3)
#define MWM_LL_FS_REMOVE_DIR            (1ULL << 4)
#define MWM_LL_FS_REMOVE_FILE           (1ULL << 5)
#define MWM_LL_FS_MAKE_CHAR             (1ULL << 6)
#define MWM_LL_FS_MAKE_DIR              (1ULL << 7)
#define MWM_LL_FS_MAKE_REG              (1ULL << 8)
#define MWM_LL_FS_MAKE_SOCK             (1ULL << 9)
#define MWM_LL_FS_MAKE_FIFO             (1ULL << 10)
#define MWM_LL_FS_MAKE_BLOCK            (1ULL << 11)
#define MWM_LL_FS_MAKE_SYM              (1ULL << 12)
#define MWM_LL_FS_REFER                 (1ULL << 13) /* ABI v2 */
#define MWM_LL_FS_TRUNCATE              (1ULL << 14) /* ABI v3 */
#define MWM_LL_FS_IOCTL_DEV             (1ULL << 15) /* ABI v5 */

#define MWM_LL_NET_BIND_TCP             (1ULL << 0)  /* ABI v4 */
#define MWM_LL_NET_CONNECT_TCP          (1ULL << 1)  /* ABI v4 */

#define MWM_LL_SCOPE_ABSTRACT_UNIX      (1ULL << 0)  /* ABI v6 */
#define MWM_LL_SCOPE_SIGNAL             (1ULL << 1)  /* ABI v6 */

#ifndef SYS_landlock_create_ruleset
#  if defined(__x86_64__) || defined(__aarch64__) || defined(__riscv)
#    define SYS_landlock_create_ruleset 444
#    define SYS_landlock_add_rule       445
#    define SYS_landlock_restrict_self  446
#  endif
#endif

#ifndef SYS_close_range
#  if defined(__x86_64__) || defined(__aarch64__) || defined(__riscv)
#    define SYS_close_range 436
#  endif
#endif

static int ll_create_ruleset(const struct mwm_ll_ruleset_attr *attr, size_t size, uint32_t flags) {
#ifdef SYS_landlock_create_ruleset
  return (int)syscall(SYS_landlock_create_ruleset, attr, size, flags);
#else
  (void)attr; (void)size; (void)flags;
  errno = ENOSYS;
  return -1;
#endif
}

static int ll_add_rule(int ruleset_fd, uint32_t type, const void *rule_attr, uint32_t flags) {
#ifdef SYS_landlock_add_rule
  return (int)syscall(SYS_landlock_add_rule, ruleset_fd, type, rule_attr, flags);
#else
  (void)ruleset_fd; (void)type; (void)rule_attr; (void)flags;
  errno = ENOSYS;
  return -1;
#endif
}

static int ll_restrict_self(int ruleset_fd, uint32_t flags) {
#ifdef SYS_landlock_restrict_self
  return (int)syscall(SYS_landlock_restrict_self, ruleset_fd, flags);
#else
  (void)ruleset_fd; (void)flags;
  errno = ENOSYS;
  return -1;
#endif
}

/* --- kernel keyring scrub (F3) ------------------------------------------
 * The env allowlist does not cover kernel keyrings: the session keyring
 * inherited across fork() can hold PAM/systemd/Kerberos credential keys
 * reachable by the sandboxed app under the same kuid. Replace the session
 * keyring with a fresh empty one and clear the thread keyring before exec.
 * Raw keyctl syscall — no libkeyutils link dependency.
 * Failure policy: warn-and-continue. keyctl is ancient (2.6.10+) and
 * unblocked inside the sandbox, but failing closed here would break
 * otherwise-working sandboxes on kernels/LSMs that refuse keyring joins;
 * the warning is loud and the remaining isolation (namespaces + Landlock)
 * is unaffected. The user credential keyring (@us, e.g. GNOME Keyring's
 * derived keys) is deliberately NOT touched — it is shared with the host
 * session under the same kuid and clearing it would corrupt the login. */
#ifndef SYS_keyctl
#  if defined(__x86_64__)
#    define SYS_keyctl 250
#  elif defined(__aarch64__)
#    define SYS_keyctl 251
#  endif
#endif

#define MS_KEYCTL_GET_KEYRING_ID        0
#define MS_KEYCTL_JOIN_SESSION_KEYRING  1
#define MS_KEYCTL_CLEAR                 7
#define MS_KEY_SPEC_THREAD_KEYRING      (-1L)
#define MS_KEY_SPEC_SESSION_KEYRING     (-3L)

static long mwm_keyctl(int op, unsigned long arg2, unsigned long arg3,
                       unsigned long arg4, unsigned long arg5) {
#ifdef SYS_keyctl
  return syscall(SYS_keyctl, op, arg2, arg3, arg4, arg5);
#else
  (void)op; (void)arg2; (void)arg3; (void)arg4; (void)arg5;
  errno = ENOSYS;
  return -1;
#endif
}

static void scrub_kernel_keyrings(void) {
  int saved_errno = 0;
  /* (1) Replace the session keyring. JOIN creates (or joins) a named,
   * empty session keyring and points only this process at it — unlike
   * CLEAR on the inherited ID, this leaves the parent supervisor's /
   * host session keyring object untouched. A per-launch unique name
   * (realtime ns timestamp) guarantees the joined keyring starts empty
   * even across concurrent sandboxes, not just sequentially. */
  char sr_name[80];
  struct timespec ts;
  if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
    ts.tv_sec = 0;
    ts.tv_nsec = 0;
  }
  snprintf(sr_name, sizeof(sr_name), "msandbox-%ld-%ld.%09ld",
           (long)getpid(), (long)ts.tv_sec, (long)ts.tv_nsec);
  if (mwm_keyctl(MS_KEYCTL_JOIN_SESSION_KEYRING,
                 (unsigned long)(uintptr_t)sr_name, 0, 0, 0) < 0) {
    if (!saved_errno) saved_errno = errno;
  } else {
    /* Defence in depth: clear whatever we just joined (empty unless the
     * astronomically unlikely name collision found a populated keyring). */
    long sid = mwm_keyctl(MS_KEYCTL_GET_KEYRING_ID,
                          (unsigned long)MS_KEY_SPEC_SESSION_KEYRING, 0, 0, 0);
    if (sid < 0) {
      if (!saved_errno) saved_errno = errno;
    } else if (mwm_keyctl(MS_KEYCTL_CLEAR, (unsigned long)sid, 0, 0, 0) < 0) {
      if (!saved_errno) saved_errno = errno;
    }
  }
  /* (2) Clear the thread keyring's contents if one exists. It is this
   * thread's own keyring (created lazily; fork does not share the
   * parent's), so clearing cannot affect the host session. ESRCH simply
   * means no thread keyring exists — nothing to scrub, not a failure. */
  long tid = mwm_keyctl(MS_KEYCTL_GET_KEYRING_ID,
                        (unsigned long)MS_KEY_SPEC_THREAD_KEYRING, 0, 0, 0);
  if (tid < 0) {
    if (errno != ESRCH && !saved_errno) saved_errno = errno;
  } else if (mwm_keyctl(MS_KEYCTL_CLEAR, (unsigned long)tid, 0, 0, 0) < 0) {
    if (!saved_errno) saved_errno = errno;
  }
  if (saved_errno) {
    fprintf(stderr,
            "[msandbox] WARNING: kernel keyring scrub incomplete "
            "(%s); continuing — inherited session/thread keys may remain "
            "reachable in this sandbox.\n", strerror(saved_errno));
  }
}

/* Resource limits for the exec-bound child (F4). Only RLIMIT_NOFILE is
 * capped: the soft limit is set to min(hard, 65536), which needs no
 * privilege, keeps the hard limit untouched, and cannot break ordinary
 * applications (they rarely approach 64k open files, and a process that
 * needs more can still raise its own soft limit up to the hard limit).
 * Deliberately NOT set, judged unsafe or misleading for arbitrary apps:
 *  - RLIMIT_FSIZE: a byte cap (even 1 GiB) breaks downloads, caches and
 *    media writes with SIGXFSZ; the tmpfs vault//tmp sizes already bound
 *    sandbox-local storage, and host files are Landlock-gated.
 *  - RLIMIT_NPROC: counted per real uid across the whole host, so it can
 *    spuriously refuse forks when the user is busy elsewhere and gives a
 *    false sense of per-sandbox isolation.
 *  - RLIMIT_AS/CPU/DATA: browsers and JITs reserve huge virtual address
 *    space and bursty CPU; caps tuned without per-app profiles break them.
 * Seccomp likewise installs no filter here: an allowlist calibrated for
 * one app breaks the next (new syscalls, io_uring, arch variants), and no
 * minimal blocklist is reliable enough to be worth the false confidence.
 * Failure is warn-and-continue: namespaces + Landlock remain enforced. */
static void apply_resource_limits(void) {
  struct rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
    fprintf(stderr, "[msandbox] WARNING: getrlimit(NOFILE) failed: %s; "
                    "continuing without an fd cap.\n", strerror(errno));
    return;
  }
  rlim_t target = (rl.rlim_max == RLIM_INFINITY || rl.rlim_max > 65536)
                      ? (rlim_t)65536
                      : rl.rlim_max;
  if (target == 0 || rl.rlim_cur == target) return;
  struct rlimit wanted = rl;
  wanted.rlim_cur = target;
  if (setrlimit(RLIMIT_NOFILE, &wanted) != 0) {
    fprintf(stderr, "[msandbox] WARNING: setrlimit(NOFILE soft=%llu) failed: "
                    "%s; continuing with soft=%llu.\n",
            (unsigned long long)target, strerror(errno),
            (unsigned long long)rl.rlim_cur);
  }
}

static void close_inherited_fds(void) {
#ifdef SYS_close_range
  if (syscall(SYS_close_range, 3U, ~0U, 0U) == 0) {
    return;
  }
#endif
  DIR *d = opendir("/proc/self/fd");
  if (!d) {
    /* final fallback: bounded loop up to sysconf(_SC_OPEN_MAX), capped reasonably */
    long maxfd = sysconf(_SC_OPEN_MAX);
    if (maxfd < 0) maxfd = 1024;
    if (maxfd > 1048576L) maxfd = 1048576L;
    for (long fd = 3; fd < maxfd; fd++) (void)close((int)fd);
    return;
  }
  int dfd = dirfd(d);
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (de->d_name[0] == '.') continue;
    char *endp = NULL;
    long fd = strtol(de->d_name, &endp, 10);
    if (endp && *endp == '\0' && fd >= 3 && fd != dfd && fd <= INT_MAX) {
      close((int)fd);
    }
  }
  closedir(d);
}

static long long now_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* snprintf() that fails on truncation (n < 0 || n >= cap); aborts sandbox setup caller. */
static int snprintf_checked(char *buf, size_t cap, const char *fmt, ...) {
  if (!buf || cap == 0) return -1;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, cap, fmt, ap);
  va_end(ap);
  if (n < 0 || (size_t)n >= cap) {
    errno = ENAMETOOLONG;
    return -1;
  }
  return 0;
}

/* --- ephemeral vault reference counting (flock) -------------------------
   Wipe the shared ephemeral vault only when the LAST sandboxed process in
   the workspace exits, not the first. */
#define MSANDBOX_VAULT_LOCK_NAME ".msandbox.lock"

static int vault_lock_open(const char *vault_dir, char *lockpath_out, size_t cap) {
  if (snprintf_checked(lockpath_out, cap, "%s/%s", vault_dir, MSANDBOX_VAULT_LOCK_NAME) != 0) return -1;
  return open(lockpath_out, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
}

static long vault_ref_read(int fd) {
  char buf[32];
  ssize_t n = pread(fd, buf, sizeof(buf) - 1, 0);
  if (n <= 0) return 0;
  buf[n] = '\0';
  long v = strtol(buf, NULL, 10);
  return v < 0 ? 0 : v;
}

static void vault_ref_write(int fd, long v) {
  char buf[32];
  int len = snprintf(buf, sizeof(buf), "%ld", v);
  if (len < 0) return;
  if (ftruncate(fd, 0) == 0) { ssize_t w = pwrite(fd, buf, (size_t)len, 0); (void)w; }
}

/* increment refcount under exclusive flock; returns lock fd or -1 */
static int vault_ref_acquire(const char *vault_dir) {
  char lockpath[PATH_MAX];
  int fd = vault_lock_open(vault_dir, lockpath, sizeof(lockpath));
  if (fd < 0) return -1;
  if (flock(fd, LOCK_EX) != 0) { close(fd); return -1; }
  long count = vault_ref_read(fd);
  count++;
  vault_ref_write(fd, count);
  (void)flock(fd, LOCK_UN);
  return fd;
}

/* Wipe vault contents while PRESERVING the ref-lock file name/inode (F8b).
 * The shared policy wipe (mwm_sandbox_wipe_vault_dir) deletes every entry
 * incl. .msandbox.lock and then rmdir's the vault leaf; doing that while
 * the releaser holds LOCK_EX on the lock inode lets a concurrent acquirer
 * O_CREAT a NEW lock inode, flock it successfully (different inode), and
 * race the wipe / lose its refcount when the releaser unlinks the name.
 * This local traversal mirrors the policy wipe's symlink discipline
 * (fstatat AT_SYMLINK_NOFOLLOW + openat O_NOFOLLOW recursion via a dup'ed
 * DIR fd) but skips the lock name at the top level and leaves the vault
 * directory itself in place, so the lock name always denotes the inode
 * flocked by every participant. External wipes via the policy lib
 * (compositor / --wipe) still remove the whole vault incl. lock, which
 * resets the refcount exactly as before. */
static int wipe_contents_except_lock_fd(int dirfd, int depth) {
  if (depth > 32) return -1;
  int dup_fd = dup(dirfd);
  if (dup_fd < 0) return -1;
  DIR *d = fdopendir(dup_fd);
  if (!d) {
    close(dup_fd);
    return -1;
  }
  int rc = 0;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    if (depth == 0 && strcmp(de->d_name, MSANDBOX_VAULT_LOCK_NAME) == 0) continue;
    struct stat st;
    if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
      if (errno != ENOENT) rc = -1;
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      int sub = openat(dirfd, de->d_name,
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (sub >= 0) {
        if (wipe_contents_except_lock_fd(sub, depth + 1) != 0) rc = -1;
        close(sub);
      } else if (errno != ENOENT) {
        rc = -1;
      }
      if (unlinkat(dirfd, de->d_name, AT_REMOVEDIR) != 0 && errno != ENOENT) rc = -1;
    } else {
      if (unlinkat(dirfd, de->d_name, 0) != 0 && errno != ENOENT) rc = -1;
    }
  }
  closedir(d);
  return rc;
}

static int wipe_vault_except_lock(const char *vault_dir) {
  int fd = open(vault_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  int rc = wipe_contents_except_lock_fd(fd, 0);
  close(fd);
  return rc;
}

/* decrement refcount under exclusive flock; if now last (count<=0), wipe vault
   contents while still holding LOCK_EX — but never unlink the lock file
   itself, so its name/inode stay stable for concurrent acquirers (F8b). */
static void vault_ref_release_and_wipe(int fd, const char *vault_dir) {
  if (fd < 0) return;
  if (flock(fd, LOCK_EX) != 0) return;
  long count = vault_ref_read(fd);
  count--;
  if (count < 0) count = 0;
  vault_ref_write(fd, count);
  if (count <= 0) {
    if (vault_dir && vault_dir[0]) (void)wipe_vault_except_lock(vault_dir);
  }
  (void)flock(fd, LOCK_UN);
}

/* Symlink-safe mkdir -p using openat(O_NOFOLLOW | O_DIRECTORY) + mkdirat */
static int ensure_dir_p_nofollow(const char *path, mode_t mode) {
  if (!path || path[0] != '/') return -1;
  int cur = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (cur < 0) return -1;

  char buf[512];
  size_t len = strlen(path);
  if (len >= sizeof(buf)) {
    close(cur);
    errno = ENAMETOOLONG;
    return -1;
  }
  memcpy(buf, path, len + 1);

  char *p = buf + 1;
  while (*p) {
    while (*p == '/') p++;
    if (!*p) break;
    char *slash = strchr(p, '/');
    if (slash) *slash = '\0';

    if (strcmp(p, "..") == 0) {
      close(cur);
      errno = EPERM;
      return -1;
    }
    if (strcmp(p, ".") != 0) {
      if (mkdirat(cur, p, mode) < 0 && errno != EEXIST) {
        int saved = errno;
        close(cur);
        errno = saved;
        return -1;
      }
      int next = openat(cur, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (next < 0) {
        int saved = errno;
        close(cur);
        errno = saved;
        return -1;
      }
      close(cur);
      cur = next;
    }
    if (!slash) break;
    p = slash + 1;
  }

  close(cur);
  return 0;
}

/* Pre-existing vault verification (F8a): ownership/mode must be rechecked
 * on the opened dirfd, not trusted from creation time. A vault owned by
 * another uid is refused outright (fail closed — it could be a planted
 * directory whose contents the sandbox would read/write as euid); a vault
 * with any group/other permission bits is tightened in place to 0700 via
 * fchmod on the same O_NOFOLLOW dirfd and re-fstat'ed before acceptance.
 * Only the vault leaf itself is judged: intermediate state dirs (e.g.
 * ~/.local/state) are legitimately traversable by others and untouched. */
static int verify_vault_dir_owner_mode(const char *path) {
  int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return -1;
  struct stat st;
  if (fstat(fd, &st) != 0) {
    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
  }
  if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
    close(fd);
    errno = EPERM;
    return -1;
  }
  if ((st.st_mode & 0077) != 0) {
    if (fchmod(fd, 0700) != 0) {
      int saved = errno;
      close(fd);
      errno = saved;
      return -1;
    }
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0077) != 0) {
      close(fd);
      errno = EPERM;
      return -1;
    }
  }
  close(fd);
  return 0;
}

static int touch_file_nofollow(const char *path, mode_t mode) {
  int fd = open(path, O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, mode);
  if (fd < 0) return -1;
  close(fd);
  return 0;
}

static int write_proc_file(const char *path, const char *data) {
  int fd = open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  size_t n = strlen(data);
  ssize_t w = write(fd, data, n);
  int saved = errno;
  close(fd);
  if (w < 0 || (size_t)w != n) {
    errno = saved;
    return -1;
  }
  return 0;
}

static int probe_landlock_abi(void) {
  return ll_create_ruleset(NULL, 0, MWM_LL_CREATE_RULESET_VERSION);
}

static unsigned long statvfs_to_mount_flags(const char *path) {
  struct statvfs sv;
  if (statvfs(path, &sv) != 0) return 0;
  unsigned long mf = 0;
  if (sv.f_flag & ST_RDONLY)      mf |= MS_RDONLY;
  if (sv.f_flag & ST_NOSUID)      mf |= MS_NOSUID;
  if (sv.f_flag & ST_NODEV)       mf |= MS_NODEV;
  if (sv.f_flag & ST_NOEXEC)      mf |= MS_NOEXEC;
  if (sv.f_flag & ST_SYNCHRONOUS) mf |= MS_SYNCHRONOUS;
  if (sv.f_flag & ST_NOATIME)     mf |= MS_NOATIME;
  if (sv.f_flag & ST_NODIRATIME)  mf |= MS_NODIRATIME;
  if (sv.f_flag & ST_RELATIME)    mf |= MS_RELATIME;
  return mf;
}

/* Returns 1 mounted, 0 optional-absent, -1 error.
   When nofollow_src is true (runtime sockets), reject symlinks and re-verify
   lstat identity before mount to prevent symlink TOCTOU. Static host OS paths
   (e.g. usrmerge /bin, /lib, /lib64, /etc/resolv.conf) pass nofollow_src=false. */
static int bind_mount_path(const char *src, const char *dst, bool readonly, bool nofollow_src) {
  struct stat st;
  struct stat lst;
  if (nofollow_src) {
    if (lstat(src, &lst) != 0) return 0; /* Optional host path absent */
    if (S_ISLNK(lst.st_mode)) { errno = ELOOP; return -1; }
  }
  if (stat(src, &st) != 0) return 0; /* Optional host path absent */

  if (S_ISDIR(st.st_mode)) {
    if (ensure_dir_p_nofollow(dst, 0755) < 0) return -1;
  } else {
    char parent[512];
    if (snprintf_checked(parent, sizeof(parent), "%s", dst) != 0) return -1;
    char *slash = strrchr(parent, '/');
    if (slash && slash > parent) {
      *slash = '\0';
      if (ensure_dir_p_nofollow(parent, 0755) < 0) return -1;
    }
    if (touch_file_nofollow(dst, 0600) < 0 && errno != EEXIST) return -1;
  }

  if (nofollow_src) {
    /* re-verify source not swapped for a symlink & identity unchanged (TOCTOU) */
    struct stat lst2;
    if (lstat(src, &lst2) != 0) { errno = ENOENT; return -1; }
    if (S_ISLNK(lst2.st_mode)) { errno = ELOOP; return -1; }
    if (lst2.st_dev != lst.st_dev || lst2.st_ino != lst.st_ino) { errno = EAGAIN; return -1; }
  }

  unsigned long bflags = MS_BIND | (S_ISDIR(st.st_mode) ? MS_REC : 0);
  if (mount(src, dst, NULL, bflags, NULL) != 0) return -1;

  if (readonly) {
    unsigned long cur_flags = statvfs_to_mount_flags(dst);
    unsigned long ro_flags = cur_flags | MS_BIND | MS_REMOUNT | MS_RDONLY;
    if (mount(NULL, dst, NULL, ro_flags, NULL) != 0) {
      /* Fallback preserving nodev/nosuid if kernel enforces locked flags */
      if (mount(NULL, dst, NULL, ro_flags | MS_NOSUID | MS_NODEV, NULL) != 0) {
        /* requested read-only remount failed: abort sandbox setup (not return 1) */
        fprintf(stderr, "[msandbox] read-only remount of '%s' failed: %s\n",
                dst, strerror(errno));
        return -1;
      }
    }
  }
  return 1;
}

static int add_ll_path_rule(int ruleset_fd, int abi, const char *path,
                            uint64_t allowed, bool nofollow) {
  int oflags = O_PATH | O_CLOEXEC | (nofollow ? O_NOFOLLOW : 0);
  int pfd = open(path, oflags);
  if (pfd < 0) {
    if (errno == ENOENT) return 0;
    return -1;
  }
  struct stat st;
  if (fstat(pfd, &st) < 0) {
    close(pfd);
    return -1;
  }

  if (!S_ISDIR(st.st_mode)) {
    uint64_t file_mask = MWM_LL_FS_EXECUTE |
                         MWM_LL_FS_READ_FILE |
                         MWM_LL_FS_WRITE_FILE |
                         (abi >= 3 ? MWM_LL_FS_TRUNCATE : 0) |
                         (abi >= 5 ? MWM_LL_FS_IOCTL_DEV : 0);
    allowed &= file_mask;
  }

  struct mwm_ll_path_beneath_attr rule_attr;
  memset(&rule_attr, 0, sizeof(rule_attr));
  rule_attr.allowed_access = allowed;
  rule_attr.parent_fd = pfd;
  int rc = ll_add_rule(ruleset_fd, MWM_LL_RULE_PATH_BENEATH, &rule_attr, 0);
  int saved = errno;
  close(pfd);
  if (rc < 0) {
    errno = saved;
    return -1;
  }
  return 1;
}

/* Returns 1 if Landlock was enforced, -1 on any failure (including
 * abi < 1). Fail closed (F1): the caller aborts the launch unless the
 * user explicitly opted in with --allow-no-landlock. gpu_node is the
 * pre-selected /dev/dri/renderD<N> path (or NULL when GPU is off), chosen
 * before pivot_root via mwm_sandbox_pick_render_node() so the Landlock
 * rule covers exactly the one device node that was bind-mounted. */
static int apply_landlock(const MwmSandboxPolicy *pol, const char *sandbox_home,
                          const char *sandbox_runtime_dir, bool has_wayland_sock,
                          bool has_audio_sock, const char *gpu_node) {
  int abi = probe_landlock_abi();
  if (abi < 1) {
    fprintf(stderr,
            "[msandbox] ERROR: Landlock is not available on this kernel "
            "(abi=%d); refusing to launch without Landlock filesystem "
            "restrictions (pass --allow-no-landlock to opt in).\n", abi);
    return -1;
  }

  uint64_t fs_ro = MWM_LL_FS_EXECUTE |
                   MWM_LL_FS_READ_FILE |
                   MWM_LL_FS_READ_DIR;
  uint64_t fs_rw = fs_ro |
                   MWM_LL_FS_WRITE_FILE |
                   MWM_LL_FS_REMOVE_DIR |
                   MWM_LL_FS_REMOVE_FILE |
                   MWM_LL_FS_MAKE_CHAR |
                   MWM_LL_FS_MAKE_DIR |
                   MWM_LL_FS_MAKE_REG |
                   MWM_LL_FS_MAKE_SOCK |
                   MWM_LL_FS_MAKE_FIFO |
                   MWM_LL_FS_MAKE_BLOCK |
                   MWM_LL_FS_MAKE_SYM;
  if (abi >= 2) fs_rw |= MWM_LL_FS_REFER;
  if (abi >= 3) fs_rw |= MWM_LL_FS_TRUNCATE;

  uint64_t fs_handled = fs_rw;
  if (abi >= 5) fs_handled |= MWM_LL_FS_IOCTL_DEV;

  struct mwm_ll_ruleset_attr attr;
  memset(&attr, 0, sizeof(attr));
  attr.handled_access_fs = fs_handled;
  if (abi >= 4 && !pol->net_enabled) {
    attr.handled_access_net = MWM_LL_NET_BIND_TCP | MWM_LL_NET_CONNECT_TCP;
  }
  if (abi >= 6) {
    attr.scoped = MWM_LL_SCOPE_ABSTRACT_UNIX | MWM_LL_SCOPE_SIGNAL;
  }

  size_t attr_size = (abi <= 3) ? 8U : ((abi <= 5) ? 16U : 24U);
  int ruleset_fd = ll_create_ruleset(&attr, attr_size, 0);
  if (ruleset_fd < 0) {
    fprintf(stderr, "[msandbox] landlock_create_ruleset(abi=%d) failed: %s\n",
            abi, strerror(errno));
    return -1;
  }

  /* Static read-only OS trees */
  static const char *const k_ro_paths[] = {
      "/usr", "/lib", "/lib64", "/bin", "/sbin",
      "/etc/ld.so.cache", "/etc/fonts", "/etc/ssl", "/etc/pki",
      "/proc",
      NULL,
  };
  for (int i = 0; k_ro_paths[i] != NULL; i++) {
    if (add_ll_path_rule(ruleset_fd, abi, k_ro_paths[i], fs_ro, false) < 0) {
      fprintf(stderr, "[msandbox] landlock add_rule(%s) failed: %s\n",
              k_ro_paths[i], strerror(errno));
      close(ruleset_fd);
      return -1;
    }
  }
  if (pol->net_enabled) {
    /* log non-ENOENT errors consistently (add_ll_path_rule returns 0 on ENOENT) */
    if (add_ll_path_rule(ruleset_fd, abi, "/etc/resolv.conf", fs_ro, false) < 0)
      fprintf(stderr, "[msandbox] landlock add_rule(/etc/resolv.conf) failed: %s\n", strerror(errno));
    if (add_ll_path_rule(ruleset_fd, abi, "/etc/hosts", fs_ro, false) < 0)
      fprintf(stderr, "[msandbox] landlock add_rule(/etc/hosts) failed: %s\n", strerror(errno));
  }

  /* Minimal devices: ioctl_dev strictly restricted to the selected GPU
   * render node and Audio (/dev/snd). The ioctl rule targets the single
   * /dev/dri/renderD<N> node bind-mounted into the sandbox — never the
   * whole /dev/dri directory (which would cover card* nodes and every
   * GPU on the host). */
  uint64_t dev_ioctl_rw = fs_rw | (abi >= 5 ? MWM_LL_FS_IOCTL_DEV : 0);
  if (pol->gpu_enabled && gpu_node && gpu_node[0]) {
    if (add_ll_path_rule(ruleset_fd, abi, gpu_node, dev_ioctl_rw, false) < 0) {
      fprintf(stderr, "[msandbox] landlock add_rule(%s) failed: %s\n",
              gpu_node, strerror(errno));
      close(ruleset_fd);
      return -1;
    }
  }
  if (pol->audio_enabled) {
    if (add_ll_path_rule(ruleset_fd, abi, "/dev/snd", dev_ioctl_rw, false) < 0)
      fprintf(stderr, "[msandbox] landlock add_rule(/dev/snd) failed: %s\n", strerror(errno));
  }
  if (add_ll_path_rule(ruleset_fd, abi, "/dev/null", fs_rw, false) < 0 ||
      add_ll_path_rule(ruleset_fd, abi, "/dev/zero", fs_rw, false) < 0 ||
      add_ll_path_rule(ruleset_fd, abi, "/dev/urandom", fs_ro, false) < 0 ||
      add_ll_path_rule(ruleset_fd, abi, "/dev/random", fs_ro, false) < 0 ||
      add_ll_path_rule(ruleset_fd, abi, "/dev/shm", fs_rw, false) < 0) {
    close(ruleset_fd);
    return -1;
  }

  /* Isolated sandbox home, /tmp, and /run/user/<uid> (strictly O_NOFOLLOW) */
  if (add_ll_path_rule(ruleset_fd, abi, sandbox_home, fs_rw, true) < 0 ||
      add_ll_path_rule(ruleset_fd, abi, "/tmp", fs_rw, true) < 0 ||
      add_ll_path_rule(ruleset_fd, abi, sandbox_runtime_dir, fs_rw, true) < 0) {
    fprintf(stderr, "[msandbox] landlock add_rule(sandbox dirs) failed: %s\n", strerror(errno));
    close(ruleset_fd);
    return -1;
  }

  if (has_wayland_sock) {
    char ws_path[256];
    if (snprintf_checked(ws_path, sizeof(ws_path), "%s/wayland-0", sandbox_runtime_dir) != 0) {
      close(ruleset_fd);
      return -1;
    }
    if (add_ll_path_rule(ruleset_fd, abi, ws_path, fs_rw, true) < 0) {
      close(ruleset_fd);
      return -1;
    }
  }
  if (has_audio_sock) {
    char pw_path[256];
    if (snprintf_checked(pw_path, sizeof(pw_path), "%s/pipewire-0", sandbox_runtime_dir) == 0 &&
        add_ll_path_rule(ruleset_fd, abi, pw_path, fs_rw, true) < 0)
      fprintf(stderr, "[msandbox] landlock add_rule(pipewire-0) failed: %s\n", strerror(errno));
  }

  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) {
    fprintf(stderr, "[msandbox] PR_SET_NO_NEW_PRIVS failed: %s\n", strerror(errno));
    close(ruleset_fd);
    return -1;
  }

  if (ll_restrict_self(ruleset_fd, 0) < 0) {
    fprintf(stderr, "[msandbox] landlock_restrict_self failed: %s\n", strerror(errno));
    close(ruleset_fd);
    return -1;
  }

  close(ruleset_fd);
  return 1;
}

typedef struct {
  char term[64];
  char lang[64];
  char lc_all[64];
  char lc_ctype[64];
  char tz[64];
  char user[64];
  char logname[64];
  char host_pw_sock[256];
} HostEnvSnapshot;

static void copy_env_if_set(const char *name, char *dst, size_t cap) {
  const char *v = getenv(name);
  if (v && v[0]) {
    snprintf(dst, cap, "%s", v);
  } else {
    dst[0] = '\0';
  }
}

static void snapshot_host_env(HostEnvSnapshot *snap, bool audio_enabled) {
  memset(snap, 0, sizeof(*snap));
  copy_env_if_set("TERM", snap->term, sizeof(snap->term));
  copy_env_if_set("LANG", snap->lang, sizeof(snap->lang));
  copy_env_if_set("LC_ALL", snap->lc_all, sizeof(snap->lc_all));
  copy_env_if_set("LC_CTYPE", snap->lc_ctype, sizeof(snap->lc_ctype));
  copy_env_if_set("TZ", snap->tz, sizeof(snap->tz));
  copy_env_if_set("USER", snap->user, sizeof(snap->user));
  copy_env_if_set("LOGNAME", snap->logname, sizeof(snap->logname));

  if (audio_enabled) {
    const char *xrd = getenv("XDG_RUNTIME_DIR");
    if (xrd && xrd[0] == '/') {
      char cand[256];
      if (snprintf_checked(cand, sizeof(cand), "%s/pipewire-0", xrd) != 0) return;
      struct stat st;
      if (lstat(cand, &st) == 0 && S_ISSOCK(st.st_mode)) {
        snprintf(snap->host_pw_sock, sizeof(snap->host_pw_sock), "%s", cand);
      }
    }
  }
}

static void apply_allowlisted_env(const MwmSandboxPolicy *pol, const HostEnvSnapshot *snap,
                                  const char *sandbox_home, const char *sandbox_runtime_dir,
                                  bool has_wayland_sock, bool has_audio_sock) {
  clearenv();

  setenv("PATH", "/usr/local/bin:/usr/bin:/bin", 1);
  setenv("TERM", snap->term[0] ? snap->term : "xterm-256color", 1);
  if (snap->lang[0])     setenv("LANG", snap->lang, 1);
  if (snap->lc_all[0])   setenv("LC_ALL", snap->lc_all, 1);
  if (snap->lc_ctype[0]) setenv("LC_CTYPE", snap->lc_ctype, 1);
  if (snap->tz[0])       setenv("TZ", snap->tz, 1);
  if (snap->user[0])     setenv("USER", snap->user, 1);
  if (snap->logname[0])  setenv("LOGNAME", snap->logname, 1);

  char cfg_dir[160], data_dir[160], cache_dir[160], state_dir[160];
  snprintf(cfg_dir, sizeof(cfg_dir), "%s/.config", sandbox_home);
  snprintf(data_dir, sizeof(data_dir), "%s/.local/share", sandbox_home);
  snprintf(cache_dir, sizeof(cache_dir), "%s/.cache", sandbox_home);
  snprintf(state_dir, sizeof(state_dir), "%s/.local/state", sandbox_home);

  (void)ensure_dir_p_nofollow(cfg_dir, 0700);
  (void)ensure_dir_p_nofollow(data_dir, 0700);
  (void)ensure_dir_p_nofollow(cache_dir, 0700);
  (void)ensure_dir_p_nofollow(state_dir, 0700);

  setenv("HOME", sandbox_home, 1);
  setenv("XDG_CONFIG_HOME", cfg_dir, 1);
  setenv("XDG_DATA_HOME", data_dir, 1);
  setenv("XDG_CACHE_HOME", cache_dir, 1);
  setenv("XDG_STATE_HOME", state_dir, 1);
  setenv("XDG_RUNTIME_DIR", sandbox_runtime_dir, 1);
  setenv("TMPDIR", "/tmp", 1);

  char ws_buf[16];
  snprintf(ws_buf, sizeof(ws_buf), "%d", pol->workspace_idx + 1);
  setenv("MODERNWM_SANDBOX", mwm_sandbox_mode_str(pol->mode), 1);
  setenv("MODERNWM_SANDBOX_WS", ws_buf, 1);

  if (has_wayland_sock) {
    setenv("WAYLAND_DISPLAY", "wayland-0", 1);
  }
  if (has_audio_sock) {
    setenv("PIPEWIRE_REMOTE", "pipewire-0", 1);
  }
}

/* Assemble minimal tmpfs root hiding real $HOME and host /run/user, then pivot_root */
static bool setup_pivot_root_fs(const MwmSandboxPolicy *pol, const HostEnvSnapshot *snap,
                                uid_t orig_uid, bool *out_has_wl, bool *out_has_audio,
                                const char *gpu_node) {
  *out_has_wl = false;
  *out_has_audio = false;

  if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) != 0) {
    fprintf(stderr, "[msandbox] MS_PRIVATE failed: %s\n", strerror(errno));
    return false;
  }

  char newroot[576];
  if (snprintf_checked(newroot, sizeof(newroot), "%s/.root", pol->vault_dir) != 0) {
    fprintf(stderr, "[msandbox] newroot path truncation; aborting.\n");
    return false;
  }
  if (ensure_dir_p_nofollow(newroot, 0700) < 0) {
    fprintf(stderr, "[msandbox] mkdir newroot failed: %s\n", strerror(errno));
    return false;
  }
  if (mount("tmpfs", newroot, "tmpfs", MS_NOSUID | MS_NODEV, "size=64M,mode=0755") != 0) {
    fprintf(stderr, "[msandbox] mount newroot tmpfs failed: %s\n", strerror(errno));
    return false;
  }

  /* Bind-mount minimal read-only OS trees */
  static const char *const k_ro_mounts[] = {
      "/usr", "/lib", "/lib64", "/bin", "/sbin",
      "/etc/ld.so.cache", "/etc/fonts", "/etc/ssl", "/etc/pki",
      NULL,
  };
  for (int i = 0; k_ro_mounts[i] != NULL; i++) {
    char dst[700];
    if (snprintf_checked(dst, sizeof(dst), "%s%s", newroot, k_ro_mounts[i]) != 0) {
      fprintf(stderr, "[msandbox] mount path truncation; aborting.\n");
      return false;
    }
    if (bind_mount_path(k_ro_mounts[i], dst, true, false) < 0) {
      fprintf(stderr, "[msandbox] RO bind-mount %s failed: %s\n", k_ro_mounts[i], strerror(errno));
      return false;
    }
  }
  if (pol->net_enabled) {
    char dst[700];
    if (snprintf_checked(dst, sizeof(dst), "%s/etc/resolv.conf", newroot) != 0) return false;
    if (bind_mount_path("/etc/resolv.conf", dst, true, false) < 0) {
      fprintf(stderr, "[msandbox] RO bind-mount /etc/resolv.conf failed: %s\n", strerror(errno));
      return false;
    }
    if (snprintf_checked(dst, sizeof(dst), "%s/etc/hosts", newroot) != 0) return false;
    if (bind_mount_path("/etc/hosts", dst, true, false) < 0) {
      fprintf(stderr, "[msandbox] RO bind-mount /etc/hosts failed: %s\n", strerror(errno));
      return false;
    }
  }

  /* Minimal /dev on tmpfs */
  char dev_dir[700];
  if (snprintf_checked(dev_dir, sizeof(dev_dir), "%s/dev", newroot) != 0) return false;
  if (ensure_dir_p_nofollow(dev_dir, 0755) < 0 ||
      mount("tmpfs", dev_dir, "tmpfs", MS_NOSUID | MS_NOEXEC, "size=4M,mode=0755") != 0) {
    fprintf(stderr, "[msandbox] mount /dev tmpfs failed: %s\n", strerror(errno));
    return false;
  }
  static const char *const k_dev_nodes[] = {
      "/dev/null", "/dev/zero", "/dev/urandom", "/dev/random", NULL,
  };
  for (int i = 0; k_dev_nodes[i] != NULL; i++) {
    char dst[700];
    if (snprintf_checked(dst, sizeof(dst), "%s%s", newroot, k_dev_nodes[i]) != 0) return false;
    if (bind_mount_path(k_dev_nodes[i], dst, false, false) < 0) {
      fprintf(stderr, "[msandbox] bind %s failed: %s\n", k_dev_nodes[i], strerror(errno));
      return false;
    }
  }
  char shm_dir[700];
  if (snprintf_checked(shm_dir, sizeof(shm_dir), "%s/dev/shm", newroot) != 0) return false;
  /* check mount(); fail when it does not succeed (noexec enforced) */
  if (ensure_dir_p_nofollow(shm_dir, 01777) != 0) {
    fprintf(stderr, "[msandbox] create /dev/shm failed: %s\n", strerror(errno));
    return false;
  }
  if (mount("tmpfs", shm_dir, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=64M,mode=1777") != 0) {
    fprintf(stderr, "[msandbox] mount /dev/shm tmpfs failed: %s\n", strerror(errno));
    return false;
  }
  if (pol->gpu_enabled && gpu_node && gpu_node[0]) {
    /* Bind ONLY the selected render node (e.g. /dev/dri/renderD128), not
     * the whole /dev/dri directory: sandboxed rendering needs a render
     * node, while card* modesetting nodes and other GPUs stay host-only.
     * Absence/failure degrades to no GPU device rather than aborting —
     * it grants strictly less access, so the safe direction. */
    char dri_dst[700];
    if (snprintf_checked(dri_dst, sizeof(dri_dst), "%s%s", newroot, gpu_node) != 0) return false;
    int br = bind_mount_path(gpu_node, dri_dst, false, false);
    if (br == 0) {
      fprintf(stderr, "[msandbox] WARNING: GPU render node '%s' not present; "
                      "sandbox launched without a GPU device.\n", gpu_node);
    } else if (br < 0) {
      fprintf(stderr, "[msandbox] WARNING: bind of GPU render node '%s' failed: %s; "
                      "sandbox launched without a GPU device.\n", gpu_node, strerror(errno));
    }
  }
  if (pol->audio_enabled) {
    char snd_dst[700];
    if (snprintf_checked(snd_dst, sizeof(snd_dst), "%s/dev/snd", newroot) != 0) return false;
    (void)bind_mount_path("/dev/snd", snd_dst, false, false);
  }

  /* Isolated /tmp */
  char tmp_dst[700];
  if (snprintf_checked(tmp_dst, sizeof(tmp_dst), "%s/tmp", newroot) != 0) return false;
  if (ensure_dir_p_nofollow(tmp_dst, 01777) < 0) return false;
  if (pol->mode == MWM_SANDBOX_EPHEMERAL) {
    if (mount("tmpfs", tmp_dst, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=512M,mode=1777") != 0) {
      fprintf(stderr, "[msandbox] mount ephemeral /tmp tmpfs failed: %s\n", strerror(errno));
      return false;
    }
  } else {
    char vault_tmp[576];
    if (snprintf_checked(vault_tmp, sizeof(vault_tmp), "%s/tmp", pol->vault_dir) != 0) return false;
    if (ensure_dir_p_nofollow(vault_tmp, 0700) < 0 ||
        mount(vault_tmp, tmp_dst, NULL, MS_BIND | MS_REC, NULL) != 0) {
      fprintf(stderr, "[msandbox] bind persistent /tmp failed: %s\n", strerror(errno));
      return false;
    }
  }

  /* Isolated /home/sandbox (completely hides real $HOME) */
  char home_dst[700];
  if (snprintf_checked(home_dst, sizeof(home_dst), "%s/home/sandbox", newroot) != 0) return false;
  if (ensure_dir_p_nofollow(home_dst, 0700) < 0) return false;
  if (pol->mode == MWM_SANDBOX_EPHEMERAL) {
    if (mount("tmpfs", home_dst, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=512M,mode=0700") != 0) {
      fprintf(stderr, "[msandbox] mount ephemeral HOME tmpfs failed: %s\n", strerror(errno));
      return false;
    }
  } else {
    char vault_home[576];
    if (snprintf_checked(vault_home, sizeof(vault_home), "%s/home", pol->vault_dir) != 0) return false;
    if (ensure_dir_p_nofollow(vault_home, 0700) < 0 ||
        mount(vault_home, home_dst, NULL, MS_BIND | MS_REC, NULL) != 0) {
      fprintf(stderr, "[msandbox] bind persistent HOME failed: %s\n", strerror(errno));
      return false;
    }
  }

  /* Isolated /run/user/<uid> on private tmpfs — bind ONLY security-context Wayland & optional PipeWire */
  char run_dst[700];
  if (snprintf_checked(run_dst, sizeof(run_dst), "%s/run/user/%u", newroot, (unsigned)orig_uid) != 0)
    return false;
  if (ensure_dir_p_nofollow(run_dst, 0700) < 0 ||
      mount("tmpfs", run_dst, "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC, "size=16M,mode=0700") != 0) {
    fprintf(stderr, "[msandbox] mount isolated /run/user failed: %s\n", strerror(errno));
    return false;
  }

  if (pol->wayland_socket[0]) {
    char wl_dst[768];
    if (snprintf_checked(wl_dst, sizeof(wl_dst), "%s/wayland-0", run_dst) != 0) return false;
    int br = bind_mount_path(pol->wayland_socket, wl_dst, false, true);
    if (br < 0) {
      fprintf(stderr, "[msandbox] bind wayland socket '%s' failed: %s\n",
              pol->wayland_socket, strerror(errno));
      return false;
    }
    if (br > 0) *out_has_wl = true;
  }

  if (pol->audio_enabled && snap->host_pw_sock[0]) {
    char pw_dst[768];
    if (snprintf_checked(pw_dst, sizeof(pw_dst), "%s/pipewire-0", run_dst) != 0) return false;
    if (bind_mount_path(snap->host_pw_sock, pw_dst, false, true) > 0) {
      *out_has_audio = true;
    }
  }

  /* Mount points for /proc and pivot_root oldroot */
  char proc_dst[700], oldroot_dst[700];
  if (snprintf_checked(proc_dst, sizeof(proc_dst), "%s/proc", newroot) != 0) return false;
  if (snprintf_checked(oldroot_dst, sizeof(oldroot_dst), "%s/oldroot", newroot) != 0) return false;
  if (ensure_dir_p_nofollow(proc_dst, 0555) < 0 ||
      ensure_dir_p_nofollow(oldroot_dst, 0700) < 0) {
    return false;
  }

  if (syscall(SYS_pivot_root, newroot, oldroot_dst) != 0) {
    fprintf(stderr, "[msandbox] pivot_root failed: %s\n", strerror(errno));
    return false;
  }
  if (chdir("/") != 0) return false;
  if (umount2("/oldroot", MNT_DETACH) != 0) {
    fprintf(stderr, "[msandbox] umount2(/oldroot) failed: %s\n", strerror(errno));
    return false;
  }
  (void)rmdir("/oldroot");

  /* Mount fresh private /proc inside the new PID + mount namespace */
  if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) != 0) {
    fprintf(stderr, "[msandbox] mount private /proc failed: %s\n", strerror(errno));
    return false;
  }

  return true;
}

static bool enter_user_pid_namespaces(const MwmSandboxPolicy *pol, uid_t orig_uid, gid_t orig_gid) {
  int flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWIPC | CLONE_NEWUTS;
  if (!pol->net_enabled) flags |= CLONE_NEWNET;

  if (unshare(flags) != 0) {
    fprintf(stderr, "[msandbox] unshare(0x%x) failed: %s\n", (unsigned)flags, strerror(errno));
    return false;
  }

  char map_buf[64];
  if (write_proc_file("/proc/self/setgroups", "deny\n") != 0) {
    fprintf(stderr, "[msandbox] write /proc/self/setgroups failed: %s\n", strerror(errno));
    return false;
  }
  if (snprintf_checked(map_buf, sizeof(map_buf), "%u %u 1\n", (unsigned)orig_uid, (unsigned)orig_uid) != 0)
    return false;
  if (write_proc_file("/proc/self/uid_map", map_buf) != 0) {
    fprintf(stderr, "[msandbox] write /proc/self/uid_map failed: %s\n", strerror(errno));
    return false;
  }
  if (snprintf_checked(map_buf, sizeof(map_buf), "%u %u 1\n", (unsigned)orig_gid, (unsigned)orig_gid) != 0)
    return false;
  if (write_proc_file("/proc/self/gid_map", map_buf) != 0) {
    fprintf(stderr, "[msandbox] write /proc/self/gid_map failed: %s\n", strerror(errno));
    return false;
  }

  char host[64];
  if (snprintf_checked(host, sizeof(host), "modernwm-ws%d", pol->workspace_idx + 1) != 0) return false;
  if (sethostname(host, strlen(host)) != 0) {
    /* Best-effort UTS hostname isolation */
  }
  return true;
}

static void print_usage(void) {
  printf("Usage: msandbox [OPTIONS] -- COMMAND [ARGS...]\n\n"
         "Zero-dependency Linux namespace + pivot_root + Landlock sandbox runner for ModernWM.\n\n"
         "Options:\n"
         "  --workspace N        Workspace index 1..9 (default: 1)\n"
         "  --mode MODE          ephemeral | persistent (default: ephemeral)\n"
         "  --vault DIR          Explicit vault directory path\n"
         "  --wayland-sock PATH  Dedicated Wayland security-context socket path\n"
         "  --net / --no-net     Allow or isolate network namespace (default: --no-net)\n"
         "  --gpu / --no-gpu     Allow or deny GPU render-node access (default: --no-gpu;\n"
         "                       --gpu exposes only the first /dev/dri/renderD<N> node)\n"
         "  --audio / --no-audio Allow or deny PipeWire/Pulse audio (default: --no-audio)\n"
         "  --allow-no-landlock  Opt in to launching WITHOUT Landlock if it is unavailable\n"
         "                       or fails to apply (default: fail closed and abort)\n"
         "  --check              Print kernel sandbox capabilities and exit\n"
         "  --dry-run            Validate policy & print Landlock allowlist without exec\n"
         "  --wipe DIR           Symlink-safe wipe of an ephemeral vault directory\n"
         "  -h, --help           Show this help\n"
         "  -v, --version        Show version\n");
}

int main(int argc, char **argv) {
  int ws_1based = 1;
  MwmSandboxMode mode = MWM_SANDBOX_EPHEMERAL;
  bool net_set = false, net_val = false;
  bool gpu_set = false, gpu_val = false;
  bool audio_set = false, audio_val = false;
  bool check_only = false;
  bool dry_run = false;
  bool allow_no_landlock = false;
  const char *vault_arg = NULL;
  const char *wl_sock = NULL;
  const char *wipe_dir = NULL;
  int cmd_idx = -1;

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--") == 0) {
      cmd_idx = i + 1;
      break;
    } else if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
      print_usage();
      return 0;
    } else if (strcmp(a, "-v") == 0 || strcmp(a, "--version") == 0) {
      printf("msandbox %s\n", MODERNWM_VERSION);
      return 0;
    } else if (strcmp(a, "--check") == 0) {
      check_only = true;
    } else if (strcmp(a, "--dry-run") == 0) {
      dry_run = true;
    } else if (strcmp(a, "--allow-no-landlock") == 0) {
      allow_no_landlock = true;
    } else if (strcmp(a, "--workspace") == 0 && i + 1 < argc) {
      /* strtol with endptr + range validation; reject invalid CLI args */
      const char *wstr = argv[++i];
      char *wend = NULL;
      errno = 0;
      long wv = strtol(wstr, &wend, 10);
      if (errno == ERANGE || !wend || wend == wstr || *wend != '\0' ||
          wv < 1 || wv > MODERNWM_MAX_WORKSPACES) {
        fprintf(stderr, "[msandbox] Invalid --workspace value '%s' (expected 1..%d).\n",
                wstr, MODERNWM_MAX_WORKSPACES);
        print_usage();
        return 2;
      }
      ws_1based = (int)wv;
    } else if (strcmp(a, "--mode") == 0 && i + 1 < argc) {
      const char *mstr = argv[++i];
      mode = mwm_sandbox_parse_mode(mstr);
      /* reject unrecognized --mode values (and 'off'); only ephemeral|persistent */
      if (mode == MWM_SANDBOX_OFF || mode == MWM_SANDBOX_UNKNOWN) {
        fprintf(stderr, "[msandbox] Invalid --mode value '%s' (expected ephemeral|persistent).\n", mstr);
        print_usage();
        return 2;
      }
    } else if (strcmp(a, "--vault") == 0 && i + 1 < argc) {
      vault_arg = argv[++i];
    } else if (strcmp(a, "--wayland-sock") == 0 && i + 1 < argc) {
      wl_sock = argv[++i];
    } else if (strcmp(a, "--wipe") == 0 && i + 1 < argc) {
      wipe_dir = argv[++i];
    } else if (strcmp(a, "--net") == 0) {
      net_set = true; net_val = true;
    } else if (strcmp(a, "--no-net") == 0) {
      net_set = true; net_val = false;
    } else if (strcmp(a, "--gpu") == 0) {
      gpu_set = true; gpu_val = true;
    } else if (strcmp(a, "--no-gpu") == 0) {
      gpu_set = true; gpu_val = false;
    } else if (strcmp(a, "--audio") == 0) {
      audio_set = true; audio_val = true;
    } else if (strcmp(a, "--no-audio") == 0) {
      audio_set = true; audio_val = false;
    } else {
      fprintf(stderr, "[msandbox] Unknown argument: %s\n", a);
      return 2;
    }
  }

  if (check_only) {
    /* Probe for real; never claim support unconditionally (F12). Only
     * Landlock ABI and no_new_privs are probed here — namespaces and
     * pivot_root can only be proven inside a forked child, so they are
     * reported as not-probed prerequisites instead of asserted facts. */
    errno = 0;
    int abi = probe_landlock_abi();
    int saved_errno = errno;
    int nnp = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
    printf("msandbox capabilities:\n");
    if (abi >= 1) {
      printf("  landlock_abi=%d (supported)\n", abi);
    } else {
      printf("  landlock_abi=0 (unavailable: %s)\n",
             saved_errno ? strerror(saved_errno) : "probe failed");
    }
    printf("  no_new_privs=%s\n",
           nnp == 1 ? "supported (already set)" :
           nnp == 0 ? "unset (msandbox sets it at launch)" : strerror(errno));
    printf("  namespaces=user,mnt,pid,ipc,uts,net (requires unprivileged userns; not probed)\n");
    printf("  pivot_root=required at launch (not probed; needs mount namespace)\n");
    printf("  landlock_required=yes (--allow-no-landlock opts out explicitly)\n");
    /* Exit status mirrors Landlock availability so scripts can gate on it. */
    return abi >= 1 ? 0 : 1;
  }

  if (wipe_dir) {
    MwmErr err = mwm_sandbox_wipe_vault_dir(wipe_dir);
    if (err != MWM_OK) {
      fprintf(stderr, "[msandbox] Wipe failed for '%s': %s\n", wipe_dir, mwm_err_str(err));
      return 1;
    }
    return 0;
  }

  /* Scrub any inherited file descriptors >= 3 before touching sandbox state */
  close_inherited_fds();

  MwmSandboxPolicy pol;
  mwm_sandbox_policy_init(&pol, ws_1based - 1, mode);
  if (net_set) pol.net_enabled = net_val;
  if (gpu_set) pol.gpu_enabled = gpu_val;
  if (audio_set) pol.audio_enabled = audio_val;

  if (vault_arg && vault_arg[0]) {
    if (snprintf_checked(pol.vault_dir, sizeof(pol.vault_dir), "%s", vault_arg) != 0) {
      fprintf(stderr, "[msandbox] vault path too long; aborting.\n");
      return 1;
    }
  } else {
    MwmErr rerr = mwm_sandbox_resolve_vault_dir(NULL, pol.workspace_idx, pol.mode,
                                                pol.vault_dir, sizeof(pol.vault_dir));
    if (rerr != MWM_OK) {
      fprintf(stderr, "[msandbox] Failed to resolve vault dir: %s\n", mwm_err_str(rerr));
      return 1;
    }
  }

  if (wl_sock && wl_sock[0]) {
    if (snprintf_checked(pol.wayland_socket, sizeof(pol.wayland_socket), "%s", wl_sock) != 0) {
      fprintf(stderr, "[msandbox] wayland socket path too long; aborting.\n");
      return 1;
    }
  }

  MwmErr verr = mwm_sandbox_policy_validate(&pol);
  if (verr != MWM_OK) {
    fprintf(stderr, "[msandbox] Invalid sandbox policy: %s\n", mwm_err_str(verr));
    return 1;
  }

  if (dry_run) {
    MwmLandlockRule rules[64];
    int n = mwm_sandbox_build_fs_rules(&pol, rules, 64);
    int abi = probe_landlock_abi();
    printf("msandbox dry-run: ws=%d mode=%s net=%d gpu=%d audio=%d vault=%s rules=%d "
           "landlock_abi=%d allow_no_landlock=%d\n",
           pol.workspace_idx + 1, mwm_sandbox_mode_str(pol.mode),
           pol.net_enabled ? 1 : 0, pol.gpu_enabled ? 1 : 0,
           pol.audio_enabled ? 1 : 0, pol.vault_dir, n,
           abi > 0 ? abi : 0, allow_no_landlock ? 1 : 0);
    if (abi < 1 && !allow_no_landlock) {
      printf("  NOTE: Landlock unavailable on this kernel — a real launch "
             "would fail closed (see --allow-no-landlock).\n");
    }
    /* Enforcement happens inside the pivoted sandbox, so report the
     * sandbox-side paths actually granted there (F12) — the host vault
     * and socket paths below are mount sources, not paths the sandboxed
     * app can reach. */
    printf("  enforcement paths inside sandbox:\n");
    printf("    [ro] /usr /lib /lib64 /bin /sbin /etc/ld.so.cache /etc/fonts /etc/ssl /etc/pki\n");
    if (pol.net_enabled) {
      printf("    [ro] /etc/resolv.conf /etc/hosts\n");
    }
    printf("    [ro] /proc\n");
    printf("    [rw] /dev/null /dev/zero /dev/shm\n");
    printf("    [ro] /dev/urandom /dev/random\n");
    if (pol.gpu_enabled) {
      char gpu_node[64];
      gpu_node[0] = '\0';
      (void)mwm_sandbox_pick_render_node(gpu_node, sizeof(gpu_node));
      printf("    [rw] %s (selected render node only)\n", gpu_node[0] ? gpu_node : "/dev/dri/renderD128");
    }
    if (pol.audio_enabled) {
      printf("    [rw] /dev/snd\n");
    }
    printf("    [rw] /tmp /home/sandbox /run/user/%u\n", (unsigned)getuid());
    if (pol.wayland_socket[0]) {
      printf("    [rw] /run/user/%u/wayland-0 (bind of %s)\n",
             (unsigned)getuid(), pol.wayland_socket);
    }
    if (pol.audio_enabled) {
      printf("    [rw] /run/user/%u/pipewire-0 (only if the host socket exists)\n",
             (unsigned)getuid());
    }
    printf("  host-side policy sources (mounted into sandbox, not directly reachable):\n");
    for (int i = 0; i < n; i++) {
      printf("    [%s] %s\n", rules[i].read_write ? "rw" : "ro", rules[i].path);
    }
    return 0;
  }

  if (cmd_idx < 0 || cmd_idx >= argc) {
    fprintf(stderr, "[msandbox] Missing command after '--'.\n");
    return 2;
  }

  /* Create vault safely with O_NOFOLLOW and re-validate canonical path against symlinks */
  if (ensure_dir_p_nofollow(pol.vault_dir, 0700) < 0) {
    fprintf(stderr, "[msandbox] Failed to create vault directory '%s': %s\n",
            pol.vault_dir, strerror(errno));
    return 1;
  }
  char canon_vault[PATH_MAX];
  if (!realpath(pol.vault_dir, canon_vault) || strlen(canon_vault) >= sizeof(pol.vault_dir)) {
    fprintf(stderr, "[msandbox] Failed to canonicalize vault path.\n");
    return 1;
  }
  if (snprintf_checked(pol.vault_dir, sizeof(pol.vault_dir), "%s", canon_vault) != 0) {
    fprintf(stderr, "[msandbox] canonical vault path too long; aborting.\n");
    return 1;
  }

  /* F8a: a pre-existing vault must belong to us and be owner-only; refuse
   * (or tighten mode to 0700 on the dirfd) before any namespace setup. */
  if (verify_vault_dir_owner_mode(pol.vault_dir) != 0) {
    fprintf(stderr, "[msandbox] Vault directory '%s' failed owner/mode "
                    "verification (%s); refusing to launch (expected owner "
                    "uid %u and mode 0700; tighten with: chmod 0700 '%s').\n",
            pol.vault_dir, strerror(errno), (unsigned)geteuid(), pol.vault_dir);
    return 1;
  }

  if (pol.wayland_socket[0]) {
    /* reject wayland_socket when realpath() fails or overflows; no silent uncanonicalized fallback */
    char canon_wl[PATH_MAX];
    if (!realpath(pol.wayland_socket, canon_wl)) {
      fprintf(stderr, "[msandbox] realpath('%s') failed for wayland socket: %s; aborting.\n",
              pol.wayland_socket, strerror(errno));
      return 1;
    }
    if (strlen(canon_wl) >= sizeof(pol.wayland_socket)) {
      fprintf(stderr, "[msandbox] wayland socket path too long; aborting.\n");
      return 1;
    }
    if (snprintf_checked(pol.wayland_socket, sizeof(pol.wayland_socket), "%s", canon_wl) != 0) {
      fprintf(stderr, "[msandbox] wayland socket path too long; aborting.\n");
      return 1;
    }
  }
  if (mwm_sandbox_policy_validate(&pol) != MWM_OK) {
    fprintf(stderr, "[msandbox] Canonicalized sandbox path rejected by security policy.\n");
    return 1;
  }

  uid_t orig_uid = getuid();
  gid_t orig_gid = getgid();
  HostEnvSnapshot env_snap;
  snapshot_host_env(&env_snap, pol.audio_enabled);

  /* Enter user, mount, PID, IPC, UTS, and optional net namespaces (fail closed) */
  if (!enter_user_pid_namespaces(&pol, orig_uid, orig_gid)) {
    fprintf(stderr, "[msandbox] Linux namespace isolation unavailable; aborting launch.\n");
    return 1;
  }

  /* Fork so the child becomes PID 1 inside the new PID namespace */
  pid_t init_pid = fork();
  if (init_pid < 0) {
    fprintf(stderr, "[msandbox] fork(PID-1) failed: %s\n", strerror(errno));
    return 1;
  }

  if (init_pid > 0) {
    /* Outer host-side supervisor. Race-free signal forwarding via signalfd
       (signals blocked; no g_fwd_sig race before waitpid). */
    sigset_t pmask, porig;
    sigemptyset(&pmask);
    sigaddset(&pmask, SIGTERM); sigaddset(&pmask, SIGINT); sigaddset(&pmask, SIGHUP); sigaddset(&pmask, SIGCHLD);
    (void)sigprocmask(SIG_BLOCK, &pmask, &porig);
    int psfd = signalfd(-1, &pmask, SFD_NONBLOCK | SFD_CLOEXEC);

    /* ephemeral vault reference counting (flock): wipe only when last exits */
    int vault_lock_fd = -1;
    if (pol.mode == MWM_SANDBOX_EPHEMERAL) {
      vault_lock_fd = vault_ref_acquire(pol.vault_dir);
    }

    int status = 0;
    bool got_status = false;
    int wait_err = 0;
    struct pollfd ppfd;
    ppfd.fd = psfd;
    ppfd.events = POLLIN;
    ppfd.revents = 0;
    for (;;) {
      pid_t r = waitpid(init_pid, &status, WNOHANG);
      if (r == init_pid) { got_status = true; break; }      /* check r == init_pid */
      if (r < 0) {
        if (errno == EINTR) continue;
        wait_err = errno;                                   /* non-EINTR waitpid failure */
        break;
      }
      /* no child ready; wait atomically for signal/child then drain signalfd */
      int pr = poll(&ppfd, 1, -1);
      if (pr < 0 && errno != EINTR) { wait_err = errno; break; }
      if (psfd >= 0 && (ppfd.revents & POLLIN)) {
        struct signalfd_siginfo si;
        ssize_t n;
        while ((n = read(psfd, &si, sizeof(si))) == (ssize_t)sizeof(si)) {
          int sig = (int)si.ssi_signo;
          if (sig != SIGCHLD) kill(init_pid, sig);          /* forward */
        }
      }
      ppfd.revents = 0;
    }
    /* final reap attempt + verify child really was init_pid */
    { int st = 0; pid_t r = waitpid(init_pid, &st, WNOHANG);
      if (r == init_pid) { status = st; got_status = true; } }

    /* poll/wait/signalfd error paths must never leave the PID-1 init
     * running orphaned (F5): SIGKILL it and reap it before returning.
     * (PR_SET_PDEATHSIG in init covers the supervisor dying outright;
     * this covers the supervisor surviving but its wait loop failing.) */
    if (!got_status) {
      int st = 0;
      pid_t rr;
      (void)kill(init_pid, SIGKILL);
      while ((rr = waitpid(init_pid, &st, 0)) < 0 && errno == EINTR) { }
      if (rr == init_pid) { status = st; got_status = true; }
    }

    (void)sigprocmask(SIG_SETMASK, &porig, NULL);
    if (psfd >= 0) close(psfd);

    /* ephemeral vault: wipe under LOCK_EX only when the LAST sandboxed process exits */
    if (vault_lock_fd >= 0) {
      vault_ref_release_and_wipe(vault_lock_fd, pol.vault_dir);
      close(vault_lock_fd);
    }

    if (wait_err != 0) return 1;                            /* non-zero on non-EINTR waitpid error */
    if (got_status) {
      if (WIFEXITED(status)) return WEXITSTATUS(status);
      if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
      return 1;
    }
    return 1;
  }

  /* --- Inside new PID namespace as PID 1 --- */
  /* Parent-death handling (F5): if the host supervisor dies — even via
   * SIGKILL, which no signal handler could forward — the kernel kills
   * this PID-1 init instead of orphaning the whole sandbox namespace.
   * Residual race: parent dying between fork() and this prctl() is not
   * detectable here (in the new PID namespace the out-of-namespace
   * parent legitimately reads as ppid 0, so the usual getppid() check
   * cannot distinguish "already dead" from "alive"). The window is the
   * fork→prctl gap only. */
  if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0) {
    fprintf(stderr, "[msandbox] PR_SET_PDEATHSIG failed: %s\n", strerror(errno));
  }

  /* Select the GPU render node now, while host /dev/dri is still visible
   * (pre-pivot); the same path string is reused for the bind mount and
   * the post-pivot Landlock rule. */
  char gpu_node[256];
  gpu_node[0] = '\0';
  const char *gpu_node_arg = NULL;
  if (pol.gpu_enabled) {
    if (mwm_sandbox_pick_render_node(gpu_node, sizeof(gpu_node)) == 0) {
      fprintf(stderr, "[msandbox] WARNING: no /dev/dri/renderD* node found; "
                      "using conventional fallback '%s' (bind/rule are no-ops "
                      "while it is absent).\n", gpu_node);
    }
    if (gpu_node[0]) gpu_node_arg = gpu_node;
  }

  bool has_wl = false, has_audio = false;
  if (!setup_pivot_root_fs(&pol, &env_snap, orig_uid, &has_wl, &has_audio, gpu_node_arg)) {
    fprintf(stderr, "[msandbox] Isolated filesystem setup failed; aborting launch.\n");
    _exit(1);
  }

  char sandbox_runtime_dir[128];
  if (snprintf_checked(sandbox_runtime_dir, sizeof(sandbox_runtime_dir), "/run/user/%u", (unsigned)orig_uid) != 0) {
    _exit(1);
  }
  const char *sandbox_home = "/home/sandbox";

  apply_allowlisted_env(&pol, &env_snap, sandbox_home, sandbox_runtime_dir, has_wl, has_audio);

  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) {
    fprintf(stderr, "[msandbox] PR_SET_NO_NEW_PRIVS failed: %s\n", strerror(errno));
    _exit(1);
  }

  int ll_rc = apply_landlock(&pol, sandbox_home, sandbox_runtime_dir, has_wl,
                             has_audio, gpu_node_arg);
  if (ll_rc < 0) {
    if (allow_no_landlock) {
      /* Explicit opt-in (F1): namespaces/pivot_root still confine the
       * app, but Landlock filesystem/device restrictions are absent.
       * Ruleset application is atomic at restrict_self, so no partial
       * Landlock policy can be half-active here. */
      fprintf(stderr, "[msandbox] WARNING: continuing WITHOUT Landlock "
                      "enforcement (--allow-no-landlock opt-in).\n");
    } else {
      fprintf(stderr, "[msandbox] Landlock enforcement failed; aborting launch.\n");
      _exit(1);
    }
  }

  if (chdir(sandbox_home) != 0) {
    if (chdir("/") != 0) _exit(1);
  }

  /* PID-1 race-free signal handling via signalfd (signals blocked). */
  sigset_t mask, saved_mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGTERM); sigaddset(&mask, SIGINT); sigaddset(&mask, SIGHUP); sigaddset(&mask, SIGCHLD);
  sigemptyset(&saved_mask);
  if (sigprocmask(SIG_BLOCK, &mask, &saved_mask) != 0) { /* best effort */ }
  int sfd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);

  /* Fork target application so PID 1 can reap zombies & propagate signals */
  pid_t app_pid = fork();
  if (app_pid < 0) {
    fprintf(stderr, "[msandbox] fork(target) failed: %s\n", strerror(errno));
    _exit(1);
  }
  if (app_pid == 0) {
    /* app must NOT inherit PID-1's blocked signal mask or signalfd */
    (void)sigprocmask(SIG_SETMASK, &saved_mask, NULL);
    if (sfd >= 0) close(sfd);
    (void)setpgid(0, 0);
    /* F4: cap RLIMIT_NOFILE (soft) in the exec-bound child, and F3: scrub
     * kernel keyrings last — after env scrub and Landlock, immediately
     * before execvp. */
    apply_resource_limits();
    scrub_kernel_keyrings();
    execvp(argv[cmd_idx], &argv[cmd_idx]);
    fprintf(stderr, "[msandbox] execvp('%s') failed: %s\n", argv[cmd_idx], strerror(errno));
    _exit(127);
  }

  (void)setpgid(app_pid, app_pid);

  int app_exit = 0;
  bool app_done = false;
  bool killed = false;        /* SIGTERM broadcast sent */
  bool sigkilled = false;     /* SIGKILL broadcast sent */
  long long kill_deadline = 0;
  const long long kKillGraceMs = 1000; /* short grace before SIGKILL */
  struct pollfd sfd_pfd;
  sfd_pfd.fd = sfd;
  sfd_pfd.events = POLLIN;
  sfd_pfd.revents = 0;

  for (;;) {
    /* reap all ready children (WNOHANG); track app_pid result */
    for (;;) {
      int st = 0;
      pid_t r = waitpid(-1, &st, WNOHANG);
      if (r == 0) break;                       /* no child ready */
      if (r < 0) { if (errno == EINTR) continue; break; } /* ECHILD: none left */
      if (r == app_pid && !app_done) {
        app_done = true;
        if (WIFEXITED(st)) app_exit = WEXITSTATUS(st);
        else if (WIFSIGNALED(st)) app_exit = 128 + WTERMSIG(st);
        else app_exit = 1;
      }
    }

    /* once app exits: broadcast SIGTERM to ALL remaining (kill(-1,...) in namespace) */
    if (app_done && !killed) {
      killed = true;
      kill_deadline = now_ms() + kKillGraceMs;
      (void)kill(-1, SIGTERM);
    }

    /* no children left at all -> done */
    { int st = 0; pid_t probe = waitpid(-1, &st, WNOHANG);
      if (app_done && probe < 0 && errno == ECHILD) {
        /* probe consumed nothing; no remaining children */
        break;
      }
      if (app_done && probe == 0) { /* child exists, not ready */ }
      else if (app_done && probe > 0) { /* reaped one; re-check next iter */ }
    }

    /* escalate SIGKILL to all remaining after short grace deadline */
    if (app_done && killed && !sigkilled) {
      if (now_ms() >= kill_deadline) {
        sigkilled = true;
        (void)kill(-1, SIGKILL);
      }
    }

    if (app_done && killed && sigkilled) {
      /* drain remaining children; break when none left */
      int st = 0; pid_t r = waitpid(-1, &st, WNOHANG);
      if (r < 0 && errno == ECHILD) break;
    }

    /* wait for signal/child events; timeout to enforce kill deadline */
    int timeout = -1;
    if (app_done && killed && !sigkilled) {
      long long rem = kill_deadline - now_ms();
      timeout = rem <= 0 ? 0 : (int)rem;
    } else if (app_done && sigkilled) {
      timeout = 10; /* brief drain after SIGKILL */
    }
    int pr = poll(&sfd_pfd, 1, timeout);
    if (pr < 0 && errno != EINTR) { /* still try to reap */ }

    /* drain signalfd: forward external signals + react to SIGCHLD */
    if (sfd >= 0 && (sfd_pfd.revents & POLLIN)) {
      struct signalfd_siginfo si;
      ssize_t n;
      while ((n = read(sfd, &si, sizeof(si))) == (ssize_t)sizeof(si)) {
        int sig = (int)si.ssi_signo;
        if (sig == SIGCHLD) continue;          /* reaped in waitpid loop */
        (void)kill(-1, sig);                   /* forward to all remaining */
      }
    }
    sfd_pfd.revents = 0;
  }

  /* final drain: SIGKILL everything remaining, reap */
  (void)kill(-1, SIGKILL);
  { int st = 0; while (waitpid(-1, &st, WNOHANG) > 0) {} }
  if (sfd >= 0) close(sfd);
  _exit(app_done ? app_exit : 0);
}
