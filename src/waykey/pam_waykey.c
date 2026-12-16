#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * pam_waykey.c — Fedora PAM module (/usr/lib64/security/pam_waykey.so) for waykey.
 *
 * Captures the user's login/unlock password from PAM_AUTHTOK into mlock()'d memory
 * during pam_sm_authenticate(), hands it over the 0600 SO_PEERCRED control socket
 * to waykeyd during pam_sm_open_session() or pam_sm_setcred(PAM_REFRESH_CRED)
 * (spawning waykeyd --daemon under the target UID if not yet running), and wipes
 * all password bytes immediately afterwards.
 *
 * Designed to be mounted as `optional pam_waykey.so`: returns PAM_IGNORE on all
 * non-fatal conditions so it can never lock a user out of GDM, SDDM, TTY, or mlock.
 */

#define PAM_SM_AUTH
#define PAM_SM_SESSION
#define PAM_SM_PASSWORD

#include "waykey_common.h"

#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <dirent.h>
#include <security/pam_ext.h>
#include <security/pam_modules.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAM_WAYKEY_DATA_KEY "modernwm_waykey_authtok"

typedef struct {
  char buf[WAYKEY_MAX_PASS_LEN + 1];
  size_t len;
} PamWaykeyTok;

static void pam_waykey_cleanup(pam_handle_t *pamh, void *data, int error_status) {
  (void)pamh;
  (void)error_status;
  if (!data) return;
  PamWaykeyTok *tok = (PamWaykeyTok *)data;
  waykey_secure_zero(tok, sizeof(*tok));
  waykey_unlock_mem(tok, sizeof(*tok));
  free(tok);
}

static bool lookup_user_passwd(pam_handle_t *pamh, struct passwd *out_pw,
                               char *buf, size_t buf_sz) {
  const char *user = NULL;
  if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !user || !user[0]) {
    return false;
  }
  struct passwd *res = NULL;
  if (getpwnam_r(user, out_pw, buf, buf_sz, &res) != 0 || !res) {
    return false;
  }
  return true;
}

/*
 * F8: close every inherited descriptor above STDERR_FILENO in the PAM-spawn
 * child before exec, so a non-CLOEXEC privileged fd from the PAM host
 * application cannot leak into the long-lived user daemon. Preferred path
 * scans /proc/self/fd (exact, independent of RLIMIT_NOFILE); if that is
 * unavailable, fall back to the fixed 3..1023 loop the Polkit helper child
 * in waykeyd.c uses. Call only after the stdio dup2 setup is complete:
 * fds 0, 1, 2 are the ones exec preserves (dup2 clears CLOEXEC on them).
 */
static void close_inherited_fds(void) {
  DIR *dfd = opendir("/proc/self/fd");
  if (dfd) {
    int keep_fd = dirfd(dfd);
    int fds[512];
    size_t n_fds = 0;
    struct dirent *de;
    while ((de = readdir(dfd)) != NULL) {
      if (de->d_name[0] == '.') continue;
      char *endp = NULL;
      long fd = strtol(de->d_name, &endp, 10);
      if (!endp || *endp != '\0' || fd <= STDERR_FILENO || fd == keep_fd) continue;
      if (n_fds < sizeof(fds) / sizeof(fds[0])) {
        fds[n_fds++] = (int)fd;
      } else {
        close((int)fd); /* overflow: close immediately, never keep leaks */
      }
    }
    closedir(dfd);
    for (size_t i = 0; i < n_fds; i++) close(fds[i]);
    return;
  }
  for (int fd = STDERR_FILENO + 1; fd < 1024; fd++) close(fd);
}

/*
 * Authenticate the waykeyd binary before exec (F8): require a regular file
 * owned by root (the installing UID), not group/world-writable, with the
 * expected basename. This prevents a local user who can plant a binary at a
 * fixed path from getting code execution as the target user at login.
 * A hash-based check would be stronger but requires a trusted manifest; this
 * ownership/mode check is the minimal practical gate.
 */
static bool verify_waykeyd_binary(const char *path) {
  if (!path || !path[0]) return false;
  const char *base = strrchr(path, '/');
  base = base ? base + 1 : path;
  if (strcmp(base, "waykeyd") != 0) return false;

  struct stat st;
  if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
  if (st.st_uid != 0) return false;              /* installed by root */
  if ((st.st_mode & (S_IWGRP | S_IWOTH)) != 0) return false; /* not group/other-writable */
  if ((st.st_mode & S_IXUSR) == 0) return false; /* owner-executable */
  return true;
}

static bool spawn_waykeyd_for_user(pam_handle_t *pamh, const struct passwd *pw) {
  if (!pw || pw->pw_uid == 0) return false;

  const char *bin = NULL;
  if (verify_waykeyd_binary("/usr/bin/waykeyd")) bin = "/usr/bin/waykeyd";
  else if (verify_waykeyd_binary("/usr/local/bin/waykeyd")) bin = "/usr/local/bin/waykeyd";
  else return false;

  char run_dir[128];
  snprintf(run_dir, sizeof(run_dir), "/run/user/%u", (unsigned)pw->pw_uid);
  struct stat st;
  if (stat(run_dir, &st) != 0 || !S_ISDIR(st.st_mode)) {
    /* XDG_RUNTIME_DIR not created yet (e.g. before pam_systemd) */
    return false;
  }

  /* Capture session metadata from PAM environment before forking */
  const char *pam_sid = pam_getenv(pamh, "XDG_SESSION_ID");
  const char *pam_seat = pam_getenv(pamh, "XDG_SEAT");
  const char *pam_vtnr = pam_getenv(pamh, "XDG_VTNR");
  const char *pam_lang = pam_getenv(pamh, "LANG");
  const char *pam_wl = pam_getenv(pamh, "WAYLAND_DISPLAY");

  pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    /* Double-fork so waykeyd is reparented to init and does not leave a zombie in PAM host */
    pid_t pid2 = fork();
    if (pid2 < 0) _exit(1);
    if (pid2 > 0) _exit(0);

    (void)setsid();
    if (geteuid() == 0) {
      if (initgroups(pw->pw_name, pw->pw_gid) != 0) _exit(1);
      if (setgid(pw->pw_gid) != 0) _exit(1);
      if (setuid(pw->pw_uid) != 0) _exit(1);
    }

    /* Send daemon diagnostics to $XDG_RUNTIME_DIR/waykey/waykeyd.log instead
     * of /dev/null: a PAM-spawned daemon that cannot reach the session bus
     * otherwise fails invisibly for the whole session. */
    char log_dir[160];
    char log_path[256];
    snprintf(log_dir, sizeof(log_dir), "%s/waykey", run_dir);
    int logfd = -1;
    if (waykey_ensure_private_dir(log_dir, pw->pw_uid)) {
      snprintf(log_path, sizeof(log_path), "%s/waykeyd.log", log_dir);
      logfd = open(log_path, O_WRONLY | O_CREAT | O_APPEND, 0600);
    }
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      (void)dup2(devnull, STDIN_FILENO);
      if (logfd < 0) {
        (void)dup2(devnull, STDOUT_FILENO);
        (void)dup2(devnull, STDERR_FILENO);
      }
      if (devnull > 2) close(devnull);
    }
    if (logfd >= 0) {
      (void)dup2(logfd, STDOUT_FILENO);
      (void)dup2(logfd, STDERR_FILENO);
      if (logfd > 2) close(logfd);
    }
    /* Stdio is final (0/1/2): drop every other inherited fd before exec (F8). */
    close_inherited_fds();

    char env_home[512];
    char env_user[192];
    char env_logname[192];
    char env_xdg[192];
    char env_dbus[256];
    char env_sid[160];
    char env_seat[96];
    char env_vtnr[64];
    char env_lang[128];
    char env_wl[128];

    snprintf(env_home, sizeof(env_home), "HOME=%s", pw->pw_dir ? pw->pw_dir : "/");
    snprintf(env_user, sizeof(env_user), "USER=%s", pw->pw_name);
    snprintf(env_logname, sizeof(env_logname), "LOGNAME=%s", pw->pw_name);
    snprintf(env_xdg, sizeof(env_xdg), "XDG_RUNTIME_DIR=%s", run_dir);
    /* Always use the deterministic per-user bus path. A DM-captured
     * DBUS_SESSION_BUS_ADDRESS at login can point at the greeter's bus,
     * leaving the daemon stuck in standby once the greeter exits. */
    snprintf(env_dbus, sizeof(env_dbus), "DBUS_SESSION_BUS_ADDRESS=unix:path=%s/bus", run_dir);

    char *envp[16];
    int ei = 0;
    envp[ei++] = env_home;
    envp[ei++] = env_user;
    envp[ei++] = env_logname;
    envp[ei++] = env_xdg;
    envp[ei++] = env_dbus;
    envp[ei++] = (char *)"PATH=/usr/local/bin:/usr/bin:/bin";
    if (pam_sid && pam_sid[0]) {
      snprintf(env_sid, sizeof(env_sid), "XDG_SESSION_ID=%s", pam_sid);
      envp[ei++] = env_sid;
    }
    if (pam_seat && pam_seat[0]) {
      snprintf(env_seat, sizeof(env_seat), "XDG_SEAT=%s", pam_seat);
      envp[ei++] = env_seat;
    }
    if (pam_vtnr && pam_vtnr[0]) {
      snprintf(env_vtnr, sizeof(env_vtnr), "XDG_VTNR=%s", pam_vtnr);
      envp[ei++] = env_vtnr;
    }
    if (pam_lang && pam_lang[0]) {
      snprintf(env_lang, sizeof(env_lang), "LANG=%s", pam_lang);
      envp[ei++] = env_lang;
    }
    if (pam_wl && pam_wl[0]) {
      snprintf(env_wl, sizeof(env_wl), "WAYLAND_DISPLAY=%s", pam_wl);
      envp[ei++] = env_wl;
    }
    envp[ei] = NULL;

    char *const argv[] = { (char *)bin, "--daemon", NULL };
    execve(bin, argv, envp);
    _exit(127);
  }

  int status = 0;
  (void)waitpid(pid, &status, 0);

  /* Poll up to 500ms for waykeyd control.sock to appear */
  char sock_path[256] = "";
  if (!waykey_get_control_socket_path(pw->pw_uid, sock_path, sizeof(sock_path))) {
    return false;
  }
  struct timespec ts = { .tv_sec = 0, .tv_nsec = 25000000L }; /* 25 ms */
  for (int i = 0; i < 20; i++) {
    if (access(sock_path, R_OK | W_OK) == 0) return true;
    nanosleep(&ts, NULL);
  }
  return false;
}

static void attempt_waykey_unlock(pam_handle_t *pamh) {
  const void *vdata = NULL;
  if (pam_get_data(pamh, PAM_WAYKEY_DATA_KEY, &vdata) != PAM_SUCCESS || !vdata) {
    return;
  }
  const PamWaykeyTok *tok = (const PamWaykeyTok *)vdata;
  if (tok->len == 0) {
    (void)pam_set_data(pamh, PAM_WAYKEY_DATA_KEY, NULL, NULL);
    return;
  }

  struct passwd pw;
  char pwbuf[1024];
  if (!lookup_user_passwd(pamh, &pw, pwbuf, sizeof(pwbuf)) || pw.pw_uid == 0) {
    (void)pam_set_data(pamh, PAM_WAYKEY_DATA_KEY, NULL, NULL);
    return;
  }

  char sock_path[256] = "";
  bool sock_ready = waykey_get_control_socket_path(pw.pw_uid, sock_path, sizeof(sock_path)) &&
                    access(sock_path, R_OK | W_OK) == 0;
  if (!sock_ready) {
    sock_ready = spawn_waykeyd_for_user(pamh, &pw);
  }
  if (sock_ready) {
    (void)waykey_ctrl_unlock(pw.pw_uid, "login", tok->buf, tok->len);
    const char *pam_sid = pam_getenv(pamh, "XDG_SESSION_ID");
    const char *pam_wl = pam_getenv(pamh, "WAYLAND_DISPLAY");
    /* Same deterministic bus path as the spawn env: never sync a
     * DM-captured DBUS_SESSION_BUS_ADDRESS (may be the greeter's bus). */
    char dbus_addr[176];
    snprintf(dbus_addr, sizeof(dbus_addr), "unix:path=/run/user/%u/bus",
             (unsigned)pw.pw_uid);
    (void)waykey_ctrl_sync_env(pw.pw_uid, pam_wl, dbus_addr, pam_sid);
  }

  /* Immediately destroy cached password material in PAM data */
  (void)pam_set_data(pamh, PAM_WAYKEY_DATA_KEY, NULL, NULL);
}

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char **argv) {
  (void)flags;
  (void)argc;
  (void)argv;

  const void *authtok = NULL;
  if (pam_get_item(pamh, PAM_AUTHTOK, &authtok) != PAM_SUCCESS || !authtok) {
    return PAM_IGNORE;
  }
  const char *pw = (const char *)authtok;
  size_t len = strnlen(pw, WAYKEY_MAX_PASS_LEN + 1);
  if (len == 0 || len > WAYKEY_MAX_PASS_LEN) {
    return PAM_IGNORE;
  }

  PamWaykeyTok *tok = (PamWaykeyTok *)calloc(1, sizeof(*tok));
  if (!tok) return PAM_IGNORE;
  waykey_lock_mem(tok, sizeof(*tok));
  memcpy(tok->buf, pw, len);
  tok->buf[len] = '\0';
  tok->len = len;

  if (pam_set_data(pamh, PAM_WAYKEY_DATA_KEY, tok, pam_waykey_cleanup) != PAM_SUCCESS) {
    pam_waykey_cleanup(pamh, tok, 0);
  }
  return PAM_IGNORE;
}

PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags, int argc, const char **argv) {
  (void)argc;
  (void)argv;
  /*
   * Do NOT consume the cached token on PAM_ESTABLISH_CRED: display managers
   * (GDM, SDDM, greetd) call pam_setcred(PAM_ESTABLISH_CRED) BEFORE pam_open_session()
   * (and therefore before pam_systemd creates /run/user/<uid>). Unlocking on
   * PAM_REFRESH_CRED / PAM_REINITIALIZE_CRED still supports screen lockers while
   * preserving the login token for pam_sm_open_session().
   */
  if (flags & (PAM_REFRESH_CRED | PAM_REINITIALIZE_CRED)) {
    attempt_waykey_unlock(pamh);
  }
  return PAM_IGNORE;
}

PAM_EXTERN int pam_sm_open_session(pam_handle_t *pamh, int flags, int argc, const char **argv) {
  (void)flags;
  (void)argc;
  (void)argv;
  attempt_waykey_unlock(pamh);
  return PAM_IGNORE;
}

PAM_EXTERN int pam_sm_close_session(pam_handle_t *pamh, int flags, int argc, const char **argv) {
  (void)flags;
  (void)argc;
  (void)argv;
  /* Ensure no cached token remains */
  (void)pam_set_data(pamh, PAM_WAYKEY_DATA_KEY, NULL, NULL);
  return PAM_IGNORE;
}

PAM_EXTERN int pam_sm_chauthtok(pam_handle_t *pamh, int flags, int argc, const char **argv) {
  (void)argc;
  (void)argv;
  if (!(flags & PAM_UPDATE_AUTHTOK)) return PAM_IGNORE;

  const void *newtok = NULL;
  if (pam_get_item(pamh, PAM_AUTHTOK, &newtok) != PAM_SUCCESS || !newtok) {
    return PAM_IGNORE;
  }
  const char *pw_str = (const char *)newtok;
  size_t len = strnlen(pw_str, WAYKEY_MAX_PASS_LEN + 1);
  if (len == 0 || len > WAYKEY_MAX_PASS_LEN) return PAM_IGNORE;

  struct passwd pw;
  char pwbuf[1024];
  if (lookup_user_passwd(pamh, &pw, pwbuf, sizeof(pwbuf)) && pw.pw_uid != 0) {
    /* Verify the old token against the vault first; only re-key (old+new)
     * when the unlock succeeds, and never re-key without the old password. */
    const void *oldtok = NULL;
    if (pam_get_item(pamh, PAM_OLDAUTHTOK, &oldtok) == PAM_SUCCESS && oldtok) {
      const char *old_str = (const char *)oldtok;
      size_t olen = strnlen(old_str, WAYKEY_MAX_PASS_LEN + 1);
      if (olen > 0 && olen <= WAYKEY_MAX_PASS_LEN) {
        if (waykey_ctrl_unlock(pw.pw_uid, "login", old_str, olen) == WAYKEY_CTRL_OK) {
          (void)waykey_ctrl_passwd(pw.pw_uid, old_str, olen, pw_str, len);
        }
      }
    }
  }
  return PAM_IGNORE;
}
