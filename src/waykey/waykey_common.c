/*
 * waykey_common.c — Shared memory hygiene, private path resolution,
 * msandbox PID detection, and framed 0600 control-socket client IPC.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "waykey_common.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int64_t wk_now_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000L);
}

void waykey_secure_zero(void *ptr, size_t len) {
  if (!ptr || len == 0) return;
  volatile unsigned char *p = (volatile unsigned char *)ptr;
  while (len--) {
    *p++ = 0;
  }
  __asm__ __volatile__("" : : "r"(ptr) : "memory");
}

void waykey_lock_mem(void *ptr, size_t len) {
  if (!ptr || len == 0) return;
  (void)mlock(ptr, len);
}

void waykey_unlock_mem(void *ptr, size_t len) {
  if (!ptr || len == 0) return;
  (void)munlock(ptr, len);
}

bool waykey_validate_collection_name(const char *name) {
  if (!name || !name[0]) return false;
  size_t len = strlen(name);
  if (len == 0 || len > 64) return false;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)name[i];
    if (!(isalnum(c) || c == '_' || c == '-')) {
      return false;
    }
  }
  return true;
}

bool waykey_ensure_private_dir(const char *path, uid_t expected_uid) {
  if (!path || path[0] != '/') return false;
  if (mkdir(path, 0700) != 0 && errno != EEXIST) {
    return false;
  }
  int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;

  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
    close(fd);
    return false;
  }
  if (geteuid() == 0 && st.st_uid != expected_uid) {
    struct passwd *pw = getpwuid(expected_uid);
    if (!pw || fchown(fd, pw->pw_uid, pw->pw_gid) != 0) {
      close(fd);
      return false;
    }
  } else if (st.st_uid != expected_uid && geteuid() != 0) {
    close(fd);
    return false;
  }
  if (fchmod(fd, 0700) != 0) {
    close(fd);
    return false;
  }
  close(fd);
  return true;
}

/* Return true if `path` lives at or under `prefix` (prefix itself or prefix/...).
 * Neither argument may be NULL or empty. Rejects traversal: "under" means a
 * literal string prefix followed by '/' or NUL, so /run/user/1000/evil does
 * not match prefix /run/user/100. */
static bool waykey_path_under_prefix(const char *path, const char *prefix) {
  if (!path || !path[0] || !prefix || !prefix[0]) return false;
  size_t plen = strlen(prefix);
  if (strncmp(path, prefix, plen) != 0) return false;
  return path[plen] == '\0' || path[plen] == '/';
}

bool waykey_get_control_socket_path(uid_t uid, char *out, size_t out_sz) {
  if (!out || out_sz < 64) return false;

  /* Build the trusted runtime-dir prefix first (never from attacker env). */
  const char *xrd = NULL;
  if (getuid() == uid && geteuid() == uid) {
    xrd = getenv("XDG_RUNTIME_DIR");
  }
  char base[256];
  if (xrd && xrd[0] == '/') {
    snprintf(base, sizeof(base), "%s", xrd);
  } else {
    int n = snprintf(base, sizeof(base), "/run/user/%lu", (unsigned long)uid);
    if (n <= 0 || (size_t)n >= sizeof(base)) return false;
  }
  char sock_prefix[320];
  int np = snprintf(sock_prefix, sizeof(sock_prefix), "%s/waykey", base);
  if (np <= 0 || (size_t)np >= sizeof(sock_prefix)) return false;

  /* Env override is allowed only inside the trusted $XDG_RUNTIME_DIR/waykey
   * tree. Merely starting with '/' is insufficient: an attacker who controls
   * the environment can point the socket at any path they own. */
  const char *env_sock = getenv("WAYKEY_CONTROL_SOCK");
  if (env_sock && env_sock[0] == '/' && getuid() == uid && geteuid() == uid) {
    if (waykey_path_under_prefix(env_sock, sock_prefix)) {
      if (strlen(env_sock) < out_sz) {
        snprintf(out, out_sz, "%s", env_sock);
        return true;
      }
    }
    /* Override rejected: fall through to the trusted default. */
  }

  int n = snprintf(out, out_sz, "%s/waykey/control.sock", base);
  return (n > 0 && (size_t)n < out_sz);
}

static bool mkdir_p_private(const char *path, mode_t mode) {
  if (!path || path[0] != '/') return false;
  char tmp[512];
  size_t len = strlen(path);
  if (len == 0 || len >= sizeof(tmp)) return false;
  memcpy(tmp, path, len + 1);

  for (size_t i = 1; i < len; i++) {
    if (tmp[i] == '/') {
      tmp[i] = '\0';
      const char *comp = strrchr(tmp, '/');
      comp = comp ? comp + 1 : tmp;
      /* Exact component match: only the modernwm directory itself (and below) is private. */
      mode_t inter_mode = (strcmp(comp, "modernwm") == 0 || strstr(tmp, "/modernwm/") != NULL) ? 0700 : 0755;
      if (tmp[1] != '\0' && mkdir(tmp, inter_mode) != 0 && errno != EEXIST) {
        return false;
      }
      tmp[i] = '/';
    }
  }
  if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
    return false;
  }
  int fd = open(tmp, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st;
  if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
    close(fd);
    return false;
  }
  if (st.st_uid != geteuid() && geteuid() != 0) {
    close(fd);
    return false;
  }
  bool ok = (fchmod(fd, mode) == 0);
  close(fd);
  return ok;
}

/* Resolve the default vault dir and return its trusted parent prefix in `prefix_out`.
 * Returns false if no trusted default can be determined. */
static bool waykey_default_vault_prefix(char *prefix_out, size_t prefix_sz,
                                        char *default_out, size_t default_sz) {
  const char *xdg_data = getenv("XDG_DATA_HOME");
  const char *home = getenv("HOME");
  if (!home || !home[0]) {
    struct passwd *pw = getpwuid(getuid());
    if (pw) home = pw->pw_dir;
  }
  if (xdg_data && xdg_data[0] == '/') {
    int n = snprintf(default_out, default_sz, "%s/modernwm/keyring", xdg_data);
    if (n <= 0 || (size_t)n >= default_sz) return false;
    int pn = snprintf(prefix_out, prefix_sz, "%s/modernwm", xdg_data);
    return pn > 0 && (size_t)pn < prefix_sz;
  } else if (home && home[0] == '/') {
    int n = snprintf(default_out, default_sz, "%s/.local/share/modernwm/keyring", home);
    if (n <= 0 || (size_t)n >= default_sz) return false;
    int pn = snprintf(prefix_out, prefix_sz, "%s/.local/share/modernwm", home);
    return pn > 0 && (size_t)pn < prefix_sz;
  }
  return false;
}

bool waykey_get_vault_dir(char *out, size_t out_sz) {
  if (!out || out_sz < 64) return false;

  /* Trusted default location + its parent prefix (used to validate overrides). */
  char default_path[512];
  char prefix[512];
  if (!waykey_default_vault_prefix(prefix, sizeof(prefix), default_path, sizeof(default_path))) {
    return false;
  }

  const char *override = getenv("WAYKEY_VAULT_DIR");
  if (override && override[0] == '/') {
    /* The override must live inside the trusted $XDG_DATA_HOME/modernwm or
     * $HOME/.local/share/modernwm tree. Merely starting with '/' is not enough. */
    if (waykey_path_under_prefix(override, prefix)) {
      if (strlen(override) >= out_sz) return false;
      snprintf(out, out_sz, "%s", override);
      return mkdir_p_private(out, 0700);
    }
    /* Override rejected: fall through to the trusted default. */
  }

  int n = snprintf(out, out_sz, "%s", default_path);
  if (n <= 0 || (size_t)n >= out_sz) return false;
  return mkdir_p_private(out, 0700);
}

bool waykey_get_policy_path(char *out, size_t out_sz) {
  if (!out || out_sz < 64) return false;

  /* Trusted config prefixes: $XDG_CONFIG_HOME/modernwm or $HOME/.config/modernwm. */
  const char *xdg_cfg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  if (!home || !home[0]) {
    struct passwd *pw = getpwuid(getuid());
    if (pw) home = pw->pw_dir;
  }
  char prefix[512];
  bool have_prefix = false;
  if (xdg_cfg && xdg_cfg[0] == '/') {
    int pn = snprintf(prefix, sizeof(prefix), "%s/modernwm", xdg_cfg);
    have_prefix = (pn > 0 && (size_t)pn < sizeof(prefix));
  } else if (home && home[0] == '/') {
    int pn = snprintf(prefix, sizeof(prefix), "%s/.config/modernwm", home);
    have_prefix = (pn > 0 && (size_t)pn < sizeof(prefix));
  }

  /* Env override is allowed only inside the trusted config-modernwm tree.
   * access(R_OK) alone is insufficient: an attacker controls their own env
   * and can point this at any readable file they planted. */
  const char *env_p = getenv("WAYKEY_POLICY_PATH");
  if (env_p && env_p[0] && have_prefix && waykey_path_under_prefix(env_p, prefix) &&
      access(env_p, R_OK) == 0) {
    int n = snprintf(out, out_sz, "%s", env_p);
    return (n > 0 && (size_t)n < out_sz);
  }

  char candidate[512];
  if (xdg_cfg && xdg_cfg[0] == '/') {
    int cn = snprintf(candidate, sizeof(candidate), "%s/modernwm/waykey-policy.json", xdg_cfg);
    if (cn > 0 && (size_t)cn < sizeof(candidate) && access(candidate, R_OK) == 0) {
      int n = snprintf(out, out_sz, "%s", candidate);
      return (n > 0 && (size_t)n < out_sz);
    }
  } else if (home && home[0] == '/') {
    int cn = snprintf(candidate, sizeof(candidate), "%s/.config/modernwm/waykey-policy.json", home);
    if (cn > 0 && (size_t)cn < sizeof(candidate) && access(candidate, R_OK) == 0) {
      int n = snprintf(out, out_sz, "%s", candidate);
      return (n > 0 && (size_t)n < out_sz);
    }
  }

  static const char *const sys_paths[] = {
      "/etc/modernwm/waykey-policy.json",
      "/usr/local/share/modernwm/waykey-policy.json",
      "/usr/share/modernwm/waykey-policy.json",
      NULL,
  };
  for (int i = 0; sys_paths[i]; i++) {
    if (access(sys_paths[i], R_OK) == 0) {
      int n = snprintf(out, out_sz, "%s", sys_paths[i]);
      return (n > 0 && (size_t)n < out_sz);
    }
  }
  return false;
}

bool waykey_get_pid_exe(pid_t pid, char *out, size_t out_sz) {
  if (pid <= 0 || !out || out_sz < 2) return false;
  char linkpath[64];
  snprintf(linkpath, sizeof(linkpath), "/proc/%ld/exe", (long)pid);
  ssize_t n = readlink(linkpath, out, out_sz - 1);
  if (n <= 0) {
    /* Fallback to /proc/<pid>/comm if exe symlink is unreadable */
    snprintf(linkpath, sizeof(linkpath), "/proc/%ld/comm", (long)pid);
    FILE *fp = fopen(linkpath, "r");
    if (!fp) return false;
    if (!fgets(out, (int)out_sz, fp)) {
      fclose(fp);
      return false;
    }
    fclose(fp);
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r')) out[--l] = '\0';
    return l > 0;
  }
  out[n] = '\0';
  return true;
}

bool waykey_is_pid_sandboxed(pid_t pid) {
  if (pid <= 0) return true; /* Missing subject PID: fail closed. */
  if (pid == getpid()) return false;

  /* 1. Compare user namespace against our own (msandbox creates CLONE_NEWUSER).
   * Primary signal: if either namespace cannot be read the subject is missing,
   * dead, or unreadable, so treat it as sandboxed rather than falling through
   * to the supplementary markers (which an attacker-clearable env cannot be
   * trusted to override). */
  struct stat self_ns, peer_ns;
  char peer_path[96];
  snprintf(peer_path, sizeof(peer_path), "/proc/%ld/ns/user", (long)pid);
  if (stat("/proc/self/ns/user", &self_ns) != 0 || stat(peer_path, &peer_ns) != 0) {
    return true;
  }
  if (self_ns.st_ino != peer_ns.st_ino || self_ns.st_dev != peer_ns.st_dev) {
    return true;
  }

  /* 2. Check /proc/<pid>/cgroup for modernwm-sandbox / msandbox scope markers. */
  snprintf(peer_path, sizeof(peer_path), "/proc/%ld/cgroup", (long)pid);
  FILE *fp = fopen(peer_path, "r");
  if (fp) {
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
      if (strstr(line, "msandbox") || strstr(line, "modernwm-sandbox")) {
        fclose(fp);
        return true;
      }
    }
    fclose(fp);
  }

  /* 3. Check /proc/<pid>/mountinfo for ModernWM sandbox vault mount points. */
  snprintf(peer_path, sizeof(peer_path), "/proc/%ld/mountinfo", (long)pid);
  fp = fopen(peer_path, "r");
  if (fp) {
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
      if (strstr(line, "/modernwm/sandboxes/")) {
        fclose(fp);
        return true;
      }
    }
    fclose(fp);
  }

  /* NOTE: /proc/<pid>/environ (MODERNWM_SANDBOX=) is deliberately NOT used as
   * an affirmative sandbox signal. Any unprivileged process controls its own
   * environment and can set MODERNWM_SANDBOX=1 at exec, so the marker is
   * trivially spoofable. The user-namespace comparison (step 1) is the primary
   * non-spoofable signal; cgroup (step 2) and mountinfo (step 3) are kernel
   * state that cannot be forged from user space. If none of those indicate a
   * sandbox, the subject is treated as non-sandboxed (fail open for auth
   * decisions, fail-closed only for missing/unreadable PIDs at the top). */
  return false;
}

bool waykey_write_all_fd(int fd, const void *buf, size_t len, int timeout_ms) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  int64_t deadline = (timeout_ms >= 0) ? (wk_now_ms() + (int64_t)timeout_ms) : 0;
  while (off < len) {
    if (timeout_ms >= 0) {
      int64_t rem = deadline - wk_now_ms();
      if (rem <= 0) return false;
      struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
      int pr = poll(&pfd, 1, (int)rem);
      if (pr <= 0) {
        if (pr < 0 && errno == EINTR) continue;
        return false;
      }
      if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
    }
    /* send(MSG_NOSIGNAL) avoids SIGPIPE in hosts (PAM stacks) that don't ignore it. */
    ssize_t n = send(fd, p + off, len - off, MSG_NOSIGNAL);
    if (n < 0 && errno == ENOTSOCK) n = write(fd, p + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return false;
    }
    if (n == 0) return false;
    off += (size_t)n;
  }
  return true;
}

bool waykey_read_all_fd(int fd, void *buf, size_t len, int timeout_ms) {
  uint8_t *p = (uint8_t *)buf;
  size_t off = 0;
  int64_t deadline = (timeout_ms >= 0) ? (wk_now_ms() + (int64_t)timeout_ms) : 0;
  while (off < len) {
    if (timeout_ms >= 0) {
      int64_t rem = deadline - wk_now_ms();
      if (rem <= 0) return false;
      struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
      int pr = poll(&pfd, 1, (int)rem);
      if (pr <= 0) {
        if (pr < 0 && errno == EINTR) continue;
        return false;
      }
    }
    ssize_t n = read(fd, p + off, len - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return false;
    }
    if (n == 0) return false;
    off += (size_t)n;
  }
  return true;
}

typedef struct {
  uint32_t magic;
  uint32_t code; /* WaykeyCtrlOp on request, WaykeyCtrlStatus on response */
  uint32_t payload_len;
} WaykeyCtrlHeader;

/*
 * Authenticate the control-socket peer as genuinely waykeyd (F1). Peer UID
 * alone is not enough: a same-UID process can squat control.sock before the
 * daemon starts and harvest the password PAM/CLI sends. Require the peer's
 * strict /proc/<pid>/exe (never the spoofable comm fallback) to be a regular
 * executable named "waykeyd", owned by root or the target uid and not
 * other-writable. When a waykeyd is installed at a canonical path (the same
 * /usr/bin + /usr/local/bin prefixes pam_waykey spawns from), also require
 * the peer exe inode to match an installed binary; on a dev-only tree with
 * no installed copy, fall back to the basename/ownership checks above.
 */
static bool peer_is_waykeyd(pid_t pid, uid_t target_uid) {
  if (pid <= 0) return false;

  char exe[1024];
  char linkpath[64];
  snprintf(linkpath, sizeof(linkpath), "/proc/%ld/exe", (long)pid);
  ssize_t n = readlink(linkpath, exe, sizeof(exe) - 1);
  if (n <= 0 || (size_t)n >= sizeof(exe) - 1) return false;
  exe[n] = '\0';
  if (exe[0] != '/') return false;
  /* A replaced/unlinked binary (" (deleted)") is not the installed daemon. */
  if (n > 10 && strcmp(exe + n - 10, " (deleted)") == 0) return false;

  const char *base = strrchr(exe, '/');
  base = base ? base + 1 : exe;
  if (strcmp(base, "waykeyd") != 0) return false;

  struct stat st;
  if (stat(exe, &st) != 0 || !S_ISREG(st.st_mode)) return false;
  if (st.st_uid != 0 && st.st_uid != target_uid) return false;
  if ((st.st_mode & S_IWOTH) != 0) return false;
  if ((st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0) return false;

  static const char *const installed_paths[] = {
      "/usr/bin/waykeyd",
      "/usr/local/bin/waykeyd",
      NULL,
  };
  bool any_installed = false;
  bool inode_match = false;
  for (int i = 0; installed_paths[i]; i++) {
    struct stat ist;
    if (stat(installed_paths[i], &ist) != 0) continue;
    if (!S_ISREG(ist.st_mode)) continue;
    any_installed = true;
    if (ist.st_dev == st.st_dev && ist.st_ino == st.st_ino) inode_match = true;
  }
  if (any_installed && !inode_match) return false;
  return true;
}

WaykeyCtrlStatus waykey_ctrl_request(uid_t target_uid,
                                     WaykeyCtrlOp op,
                                     const void *payload,
                                     size_t payload_len,
                                     uint8_t **resp_out,
                                     size_t *resp_len_out,
                                     int timeout_ms) {
  if (resp_out) *resp_out = NULL;
  if (resp_len_out) *resp_len_out = 0;
  if (payload_len > WAYKEY_MAX_CTRL_FRAME) return WAYKEY_CTRL_ERR_INVALID;

  char sock_path[256];
  if (!waykey_get_control_socket_path(target_uid, sock_path, sizeof(sock_path))) {
    return WAYKEY_CTRL_ERR_GENERIC;
  }

  struct stat st;
  if (lstat(sock_path, &st) != 0 || !S_ISSOCK(st.st_mode)) {
    return WAYKEY_CTRL_ERR_GENERIC;
  }
  if (st.st_uid != target_uid) {
    return WAYKEY_CTRL_ERR_DENIED;
  }

  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return WAYKEY_CTRL_ERR_GENERIC;

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  size_t sp_len = strlen(sock_path);
  if (sp_len >= sizeof(addr.sun_path)) {
    close(fd);
    return WAYKEY_CTRL_ERR_INVALID;
  }
  memcpy(addr.sun_path, sock_path, sp_len + 1);

  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return WAYKEY_CTRL_ERR_GENERIC;
  }

  /* Verify the peer after connect(): the path could have been swapped since lstat(). */
  struct ucred peer;
  socklen_t peer_len = sizeof(peer);
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &peer_len) != 0 ||
      peer_len != sizeof(peer) || peer.uid != target_uid) {
    close(fd);
    return WAYKEY_CTRL_ERR_DENIED;
  }
  /* Authenticate the peer binary before any credential bytes are sent. */
  if (!peer_is_waykeyd(peer.pid, target_uid)) {
    close(fd);
    return WAYKEY_CTRL_ERR_DENIED;
  }

  WaykeyCtrlHeader req = {
      .magic = WAYKEY_CTRL_MAGIC,
      .code = (uint32_t)op,
      .payload_len = (uint32_t)payload_len,
  };
  if (!waykey_write_all_fd(fd, &req, sizeof(req), timeout_ms) ||
      (payload_len > 0 && !waykey_write_all_fd(fd, payload, payload_len, timeout_ms))) {
    close(fd);
    return WAYKEY_CTRL_ERR_GENERIC;
  }

  WaykeyCtrlHeader rep;
  memset(&rep, 0, sizeof(rep));
  if (!waykey_read_all_fd(fd, &rep, sizeof(rep), timeout_ms) ||
      rep.magic != WAYKEY_CTRL_MAGIC ||
      rep.payload_len > WAYKEY_MAX_CTRL_FRAME) {
    close(fd);
    return WAYKEY_CTRL_ERR_GENERIC;
  }

  if (rep.payload_len > 0) {
    uint8_t *buf = (uint8_t *)malloc(rep.payload_len + 1);
    if (!buf) {
      close(fd);
      return WAYKEY_CTRL_ERR_GENERIC;
    }
    waykey_lock_mem(buf, rep.payload_len + 1);
    if (!waykey_read_all_fd(fd, buf, rep.payload_len, timeout_ms)) {
      waykey_secure_zero(buf, rep.payload_len);
      waykey_unlock_mem(buf, rep.payload_len + 1);
      free(buf);
      close(fd);
      return WAYKEY_CTRL_ERR_GENERIC;
    }
    buf[rep.payload_len] = '\0';
    if (resp_out) {
      *resp_out = buf;
      if (resp_len_out) *resp_len_out = rep.payload_len;
    } else {
      waykey_secure_zero(buf, rep.payload_len);
      waykey_unlock_mem(buf, rep.payload_len + 1);
      free(buf);
    }
  }

  close(fd);
  return (WaykeyCtrlStatus)rep.code;
}

WaykeyCtrlStatus waykey_ctrl_lock(uid_t target_uid) {
  return waykey_ctrl_request(target_uid, WAYKEY_CTRL_LOCK, NULL, 0, NULL, NULL, 2000);
}

WaykeyCtrlStatus waykey_ctrl_unlock(uid_t target_uid, const char *collection,
                                    const char *password, size_t password_len) {
  if (!password || password_len == 0 || password_len > WAYKEY_MAX_PASS_LEN) {
    return WAYKEY_CTRL_ERR_INVALID;
  }
  const char *col = (collection && collection[0]) ? collection : "login";
  if (!waykey_validate_collection_name(col)) {
    return WAYKEY_CTRL_ERR_INVALID;
  }
  size_t col_len = strlen(col);
  size_t total = 2 + col_len + 2 + password_len;
  uint8_t *buf = (uint8_t *)calloc(1, total);
  if (!buf) return WAYKEY_CTRL_ERR_GENERIC;
  waykey_lock_mem(buf, total);

  buf[0] = (uint8_t)((col_len >> 8) & 0xFF);
  buf[1] = (uint8_t)(col_len & 0xFF);
  memcpy(buf + 2, col, col_len);
  buf[2 + col_len] = (uint8_t)((password_len >> 8) & 0xFF);
  buf[3 + col_len] = (uint8_t)(password_len & 0xFF);
  memcpy(buf + 4 + col_len, password, password_len);

  WaykeyCtrlStatus st =
      waykey_ctrl_request(target_uid, WAYKEY_CTRL_UNLOCK, buf, total, NULL, NULL, 5000);
  waykey_secure_zero(buf, total);
  waykey_unlock_mem(buf, total);
  free(buf);
  return st;
}

WaykeyCtrlStatus waykey_ctrl_passwd(uid_t target_uid,
                                    const char *old_password, size_t old_len,
                                    const char *new_password, size_t new_len) {
  if (!old_password || old_len == 0 || old_len > WAYKEY_MAX_PASS_LEN ||
      !new_password || new_len == 0 || new_len > WAYKEY_MAX_PASS_LEN) {
    return WAYKEY_CTRL_ERR_INVALID;
  }
  size_t total = 2 + old_len + 2 + new_len;
  uint8_t *buf = (uint8_t *)calloc(1, total);
  if (!buf) return WAYKEY_CTRL_ERR_GENERIC;
  waykey_lock_mem(buf, total);

  buf[0] = (uint8_t)((old_len >> 8) & 0xFF);
  buf[1] = (uint8_t)(old_len & 0xFF);
  memcpy(buf + 2, old_password, old_len);
  buf[2 + old_len] = (uint8_t)((new_len >> 8) & 0xFF);
  buf[3 + old_len] = (uint8_t)(new_len & 0xFF);
  memcpy(buf + 4 + old_len, new_password, new_len);

  WaykeyCtrlStatus st =
      waykey_ctrl_request(target_uid, WAYKEY_CTRL_PASSWD, buf, total, NULL, NULL, 5000);
  waykey_secure_zero(buf, total);
  waykey_unlock_mem(buf, total);
  free(buf);
  return st;
}

WaykeyCtrlStatus waykey_ctrl_sync_env(uid_t target_uid,
                                      const char *wayland_display,
                                      const char *dbus_addr,
                                      const char *session_id) {
  char buf[1024];
  size_t pos = 0;
  buf[0] = '\0';
  if (wayland_display && wayland_display[0]) {
    int n = snprintf(buf + pos, sizeof(buf) - pos, "WAYLAND_DISPLAY=%s\n", wayland_display);
    if (n > 0 && pos + (size_t)n < sizeof(buf)) pos += (size_t)n;
  }
  if (dbus_addr && dbus_addr[0]) {
    int n = snprintf(buf + pos, sizeof(buf) - pos, "DBUS_SESSION_BUS_ADDRESS=%s\n", dbus_addr);
    if (n > 0 && pos + (size_t)n < sizeof(buf)) pos += (size_t)n;
  }
  if (session_id && session_id[0]) {
    int n = snprintf(buf + pos, sizeof(buf) - pos, "XDG_SESSION_ID=%s\n", session_id);
    if (n > 0 && pos + (size_t)n < sizeof(buf)) pos += (size_t)n;
  }
  if (pos == 0) return WAYKEY_CTRL_ERR_INVALID;
  return waykey_ctrl_request(target_uid, WAYKEY_CTRL_SYNC_ENV, buf, pos, NULL, NULL, 2000);
}
