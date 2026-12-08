/*
 * modernwm-launcher - ModernWM CLI Application Launcher (modernwm-launcher v0.1.0)
 * Copyright (c) 2026 ModernWM Contributors — MIT License
 *
 * Lightweight zero-dependency C11 fuzzy launcher scanning XDG .desktop entries
 * and $PATH executables. Routes launches through ModernWM IPC when running
 * inside ModernWM so active workspace sandboxing is always respected. Direct
 * argv execvp() (never /bin/sh -c) is used ONLY in explicit standalone mode:
 * no MODERNWM_IPC_SOCK in the environment (no ModernWM session, so no sandbox
 * policy could apply), or the user set MODERNWM_ALLOW_UNSANDBOXED_LAUNCH=1.
 * If an IPC socket is configured but the IPC exec fails, the launch is
 * refused rather than silently exec'ing outside the workspace sandbox.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define LAUNCHER_VERSION "0.1.0"
#define LAUNCHER_MAX_APPS 2048
#define LAUNCHER_MAX_QUERY 128

typedef struct {
  char name[96];
  char exec[384];
  char generic[64];
  bool terminal;
  bool from_desktop;
  int score;
} LauncherEntry;

static LauncherEntry g_entries[LAUNCHER_MAX_APPS];
static int g_entry_count = 0;

static struct termios g_orig_termios;
static volatile sig_atomic_t g_raw_active = 0;
static void restore_termios(void);
static volatile sig_atomic_t g_need_redraw = 0;
static volatile sig_atomic_t g_sigwinch = 0;

/* raw-mode saved termios so SIGTSTP can restore before stop. */
static void on_sigtstp(int sig) {
  (void)sig;
  restore_termios();
  signal(SIGTSTP, SIG_DFL);
  raise(SIGTSTP);
}
static void on_sigcont(int sig) {
  (void)sig;
  /* re-install SIGTSTP handler so subsequent Ctrl+Z suspends also restore raw mode */
  struct sigaction sa_tstp;
  memset(&sa_tstp, 0, sizeof(sa_tstp));
  sa_tstp.sa_handler = on_sigtstp;
  sigemptyset(&sa_tstp.sa_mask);
  sigaction(SIGTSTP, &sa_tstp, NULL);
  /* re-enable raw mode + redraw after suspend/resume */
  if (isatty(STDIN_FILENO)) {
    struct termios raw = g_orig_termios;
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN);
    raw.c_iflag &= (tcflag_t)~(IXON | ICRNL);
    raw.c_cc[VMIN] = 1; raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    g_raw_active = 1;
  }
  g_need_redraw = 1;
}
static void on_sigwinch(int sig) { (void)sig; g_sigwinch = 1; g_need_redraw = 1; }

static void safe_copy(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t len = strnlen(src, cap - 1);
  if (len > 0) memmove(dst, src, len);
  dst[len] = '\0';
}

/* Strip ASCII control/ESC characters (< 0x20, 0x7F) to prevent TUI escape injection */
static void sanitize_tui_copy(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t o = 0;
  for (size_t i = 0; src[i] && o + 1 < cap; i++) {
    unsigned char c = (unsigned char)src[i];
    if (c == '\t') {
      dst[o++] = ' ';
    } else if (c >= 0x20 && c != 0x7F) {
      dst[o++] = (char)c;
    }
  }
  dst[o] = '\0';
}

static void trim_inplace(char *s) {
  if (!s) return;
  size_t len = strlen(s);
  while (len > 0 && (s[len - 1] == '\n' || s[len - 1] == '\r' ||
                     s[len - 1] == ' ' || s[len - 1] == '\t')) {
    s[--len] = '\0';
  }
  size_t start = 0;
  while (s[start] == ' ' || s[start] == '\t') start++;
  if (start > 0) memmove(s, s + start, len - start + 1);
}

static bool ci_contains(const char *hay, const char *needle) {
  if (!needle || !needle[0]) return true;
  if (!hay || !hay[0]) return false;
  size_t hlen = strlen(hay);
  size_t nlen = strlen(needle);
  if (nlen > hlen) return false;
  for (size_t i = 0; i + nlen <= hlen; i++) {
    bool ok = true;
    for (size_t j = 0; j < nlen; j++) {
      if (tolower((unsigned char)hay[i + j]) != tolower((unsigned char)needle[j])) {
        ok = false;
        break;
      }
    }
    if (ok) return true;
  }
  return false;
}

static int fuzzy_score(const LauncherEntry *e, const char *q) {
  if (!q || !q[0]) return e->from_desktop ? 100 : 10;
  if (strcasecmp(e->name, q) == 0) return 5000 + (e->from_desktop ? 100 : 0);
  if (strncasecmp(e->name, q, strlen(q)) == 0) return 2500 + (e->from_desktop ? 100 : 0);
  if (ci_contains(e->name, q)) return 1400 + (e->from_desktop ? 100 : 0);
  if (ci_contains(e->generic, q)) return 900;
  if (ci_contains(e->exec, q)) return 600;

  size_t qi = 0;
  size_t qlen = strlen(q);
  int streak = 0;
  int total = 0;
  for (size_t i = 0; e->name[i] && qi < qlen; i++) {
    if (tolower((unsigned char)e->name[i]) == tolower((unsigned char)q[qi])) {
      streak++;
      total += 15 + streak * 8;
      qi++;
    } else {
      streak = 0;
    }
  }
  if (qi == qlen) return 200 + total + (e->from_desktop ? 50 : 0);
  return -1;
}

static void strip_desktop_field_codes(const char *raw, char *out, size_t cap) {
  if (!raw || !out || cap == 0) return;
  size_t o = 0;
  for (size_t i = 0; raw[i] && o + 1 < cap; i++) {
    unsigned char c = (unsigned char)raw[i];
    if (c < 0x20 || c == 0x7F) continue;
    if (raw[i] == '%' && raw[i + 1]) {
      unsigned char code = (unsigned char)raw[i + 1];
      if (code == '%') {
        out[o++] = '%'; /* %% -> literal % */
        i++;
        continue;
      }
      /* only strip defined freedesktop Exec field codes */
      if (strchr("fFuUdDnNickvm", (int)code) != NULL) {
        i++;
        continue;
      }
      /* unknown %X: keep literal % + char (e.g. date +%Y) */
    }
    out[o++] = raw[i];
  }
  out[o] = '\0';
  trim_inplace(out);
}

/* O(1) dedup hash (open addressing, FNV-1a). Two keys: name+exec, name-only. */
#define DEDUP_HASH_CAP (LAUNCHER_MAX_APPS * 4)
static char *g_hash_pair[DEDUP_HASH_CAP];
static char *g_hash_name[DEDUP_HASH_CAP];

static unsigned long fnv1a(const char *str) {
  unsigned long h = 1469598103934665603UL;
  for (const unsigned char *p = (const unsigned char *)str; *p; p++) {
    h ^= (unsigned long)*p;
    h *= 1099511628211UL;
  }
  return h;
}

static bool hash_seen(char **table, const char *key, bool insert) {
  size_t mask = DEDUP_HASH_CAP - 1;
  size_t i = (size_t)fnv1a(key) & mask;
  while (table[i]) {
    if (strcasecmp(table[i], key) == 0) return true;
    i = (i + 1) & mask;
  }
  if (insert) table[i] = strdup(key);
  return false;
}

static void add_entry_unique(const char *name, const char *exec_cmd,
                             const char *generic, bool terminal, bool from_desktop) {
  if (!name || !name[0] || !exec_cmd || !exec_cmd[0]) return;
  char clean_name[96], clean_exec[384], clean_gen[64];
  sanitize_tui_copy(clean_name, sizeof(clean_name), name);
  sanitize_tui_copy(clean_exec, sizeof(clean_exec), exec_cmd);
  sanitize_tui_copy(clean_gen, sizeof(clean_gen), generic ? generic : "");
  trim_inplace(clean_name);
  trim_inplace(clean_exec);
  if (!clean_name[0] || !clean_exec[0]) return;

  /* name+exec pair key */
  char pair[512];
  snprintf(pair, sizeof(pair), "%s\x01%s", clean_name, clean_exec);
  if (hash_seen(g_hash_pair, pair, false)) return;
  if (!from_desktop && hash_seen(g_hash_name, clean_name, false)) return;

  if (g_entry_count >= LAUNCHER_MAX_APPS) return;
  hash_seen(g_hash_pair, pair, true);
  hash_seen(g_hash_name, clean_name, true);
  LauncherEntry *e = &g_entries[g_entry_count++];
  memset(e, 0, sizeof(*e));
  safe_copy(e->name, sizeof(e->name), clean_name);
  safe_copy(e->exec, sizeof(e->exec), clean_exec);
  safe_copy(e->generic, sizeof(e->generic), clean_gen);
  e->terminal = terminal;
  e->from_desktop = from_desktop;
  e->score = 0;
}

static void parse_desktop_file(const char *path) {
  FILE *fp = fopen(path, "r");
  if (!fp) return;

  bool in_desktop_entry = false;
  bool no_display = false;
  bool hidden = false;
  bool terminal = false;
  char name[96] = "";
  char generic[64] = "";
  char exec_raw[384] = "";
  char type_str[32] = "";

  char line[1024];
  while (fgets(line, sizeof(line), fp)) {
    trim_inplace(line);
    if (!line[0] || line[0] == '#') continue;
    if (line[0] == '[') {
      in_desktop_entry = (strcmp(line, "[Desktop Entry]") == 0);
      continue;
    }
    if (!in_desktop_entry) continue;
    char *eq = strchr(line, '=');
    if (!eq) continue;
    *eq = '\0';
    char *k = line;
    char *v = eq + 1;
    trim_inplace(k);
    trim_inplace(v);

    if (strcmp(k, "Type") == 0) {
      safe_copy(type_str, sizeof(type_str), v);
    } else if (strcmp(k, "NoDisplay") == 0) {
      no_display = (strcasecmp(v, "true") == 0);
    } else if (strcmp(k, "Hidden") == 0) {
      hidden = (strcasecmp(v, "true") == 0);
    } else if (strcmp(k, "Terminal") == 0) {
      terminal = (strcasecmp(v, "true") == 0);
    } else if (strcmp(k, "Name") == 0 && !name[0]) {
      sanitize_tui_copy(name, sizeof(name), v);
    } else if (strcmp(k, "GenericName") == 0 && !generic[0]) {
      sanitize_tui_copy(generic, sizeof(generic), v);
    } else if (strcmp(k, "Exec") == 0 && !exec_raw[0]) {
      strip_desktop_field_codes(v, exec_raw, sizeof(exec_raw));
    }
  }
  fclose(fp);

  if (no_display || hidden) return;
  if (type_str[0] && strcmp(type_str, "Application") != 0) return;
  if (!name[0] || !exec_raw[0]) return;
  add_entry_unique(name, exec_raw, generic, terminal, true);
}

/* snprintf that fails (returns false) on truncation/error. */
static bool fmt_path(char *dst, size_t cap, const char *fmt, const char *a, const char *b) {
  int n;
  if (b) n = snprintf(dst, cap, fmt, a, b);
  else n = snprintf(dst, cap, fmt, a);
  return n > 0 && (size_t)n < cap;
}

static void scan_desktop_dir(const char *dir_path) {
  DIR *d = opendir(dir_path);
  if (!d) return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.') continue;
    size_t len = strlen(ent->d_name);
    if (len < 9 || strcmp(ent->d_name + len - 8, ".desktop") != 0) continue;
    char full[1024];
    if (!fmt_path(full, sizeof(full), "%s/%s", dir_path, ent->d_name)) continue; /* truncated */
    parse_desktop_file(full);
  }
  closedir(d);
}

static void scan_path_bins(void) {
  const char *path_env = getenv("PATH");
  if (!path_env || !path_env[0]) return;
  char *dup = strdup(path_env);
  if (!dup) return;

  char *save = NULL;
  for (char *tok = strtok_r(dup, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
    DIR *d = opendir(tok);
    if (!d) continue;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && g_entry_count < LAUNCHER_MAX_APPS) {
      if (ent->d_name[0] == '.') continue;
      char full[1024];
      if (!fmt_path(full, sizeof(full), "%s/%s", tok, ent->d_name)) continue; /* truncated */
      struct stat st;
      if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && access(full, X_OK) == 0) {
        add_entry_unique(ent->d_name, ent->d_name, "CLI Binary", false, false);
      }
    }
    closedir(d);
  }
  free(dup);
}

static int cmp_entries_name(const void *a, const void *b) {
  const LauncherEntry *ea = (const LauncherEntry *)a;
  const LauncherEntry *eb = (const LauncherEntry *)b;
  if (ea->from_desktop != eb->from_desktop) {
    return ea->from_desktop ? -1 : 1;
  }
  return strcasecmp(ea->name, eb->name);
}

static void collect_all_entries(bool include_path) {
  g_entry_count = 0;
  for (size_t i = 0; i < DEDUP_HASH_CAP; i++) {
    free(g_hash_pair[i]); g_hash_pair[i] = NULL;
    free(g_hash_name[i]); g_hash_name[i] = NULL;
  }

  const char *xdg_data_home = getenv("XDG_DATA_HOME");
  const char *home = getenv("HOME");
  if (xdg_data_home && xdg_data_home[0] == '/') {
    char p[512];
    if (fmt_path(p, sizeof(p), "%s/applications", xdg_data_home, NULL)) scan_desktop_dir(p);
  } else if (home && home[0]) {
    char p[512];
    if (fmt_path(p, sizeof(p), "%s/.local/share/applications", home, NULL)) scan_desktop_dir(p);
  }
  if (home && home[0]) {
    char p[512];
    if (fmt_path(p, sizeof(p), "%s/.local/share/flatpak/exports/share/applications", home, NULL)) scan_desktop_dir(p);
  }

  const char *xdg_data_dirs = getenv("XDG_DATA_DIRS");
  if (xdg_data_dirs && xdg_data_dirs[0]) {
    char *dup = strdup(xdg_data_dirs);
    if (dup) {
      char *save = NULL;
      for (char *tok = strtok_r(dup, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        if (tok[0] != '/') continue;
        char p[512];
        if (fmt_path(p, sizeof(p), "%s/applications", tok, NULL)) scan_desktop_dir(p);
      }
      free(dup);
    }
  } else {
    scan_desktop_dir("/usr/local/share/applications");
    scan_desktop_dir("/usr/share/applications");
  }
  scan_desktop_dir("/var/lib/flatpak/exports/share/applications");

  if (include_path) {
    scan_path_bins();
  }
  if (g_entry_count > 1) {
    qsort(g_entries, (size_t)g_entry_count, sizeof(g_entries[0]), cmp_entries_name);
  }
}

static void find_terminal_command(char *out, size_t cap) {
  static const char *const terms[] = {
      "foot", "kitty", "alacritty", "wezterm", "xterm", NULL};
  const char *path_env = getenv("PATH");
  if (path_env) {
    for (int i = 0; terms[i]; i++) {
      char *dup = strdup(path_env);
      if (!dup) break;
      char *save = NULL;
      bool found = false;
      for (char *tok = strtok_r(dup, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        char probe[512];
        if (!fmt_path(probe, sizeof(probe), "%s/%s", tok, terms[i])) continue; /* truncated */
        if (access(probe, X_OK) == 0) {
          found = true;
          break;
        }
      }
      free(dup);
      if (found) {
        safe_copy(out, cap, terms[i]);
        return;
      }
    }
  }
  safe_copy(out, cap, "foot");
}

/* Direct (unsandboxed) exec is allowed only explicitly: the user opted in via
 * MODERNWM_ALLOW_UNSANDBOXED_LAUNCH=1, or there is no ModernWM session at all
 * (MODERNWM_IPC_SOCK unset -- standalone use outside ModernWM, where no
 * workspace sandbox policy could apply). When an IPC socket IS configured the
 * compositor was expected to apply sandbox policy, so an IPC failure must
 * refuse the launch instead of falling back to a host-side execvp. */
static bool unsandboxed_launch_allowed(void) {
  const char *ov = getenv("MODERNWM_ALLOW_UNSANDBOXED_LAUNCH");
  if (ov && strcmp(ov, "1") == 0) return true;
  const char *sock = getenv("MODERNWM_IPC_SOCK");
  return !sock || !sock[0];
}

/* Route command execution through ModernWM compositor IPC so active workspace
 * msandbox isolation is always honored. Returns true if compositor accepted. */
/* IPC session token (audit F4; see src/common/mwm_ipc_proto.h): the compositor
 * writes a 128-bit token 0600 next to the IPC socket
 * (modernwm-ipc-<pid>.token), or at $MODERNWM_IPC_TOKEN_FILE. Fail closed if
 * the file is missing, is not a private regular file owned by us, or does not
 * contain exactly 32 hex chars. */
static bool ipc_load_token(const char *sock, char *out, size_t cap) {
  if (!sock || !out || cap < 33) return false;
  char path[512];
  const char *ov = getenv("MODERNWM_IPC_TOKEN_FILE");
  if (ov && ov[0]) {
    if (strlen(ov) >= sizeof(path)) return false;
    memcpy(path, ov, strlen(ov) + 1);
  } else {
    size_t slen = strlen(sock);
    size_t base = slen;
    if (slen > 5 && strcmp(sock + slen - 5, ".sock") == 0) base = slen - 5;
    if (base + 7 > sizeof(path)) return false;
    memcpy(path, sock, base);
    memcpy(path + base, ".token", 7);
  }
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
      (st.st_mode & 0077) != 0) return false;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[80];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return false;
  buf[n] = '\0';
  size_t len = (size_t)n;
  while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
                     buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
    buf[--len] = '\0';
  }
  if (len != 32) return false;
  for (size_t i = 0; i < 32; i++) {
    char c = buf[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
      return false;
    }
  }
  memcpy(out, buf, 33);
  return true;
}

static bool try_modernwm_ipc_exec(const char *cmd) {
  const char *sock = getenv("MODERNWM_IPC_SOCK");
  if (!sock || !sock[0] || !cmd || !cmd[0]) return false;
  /* reject CR/LF to prevent injecting extra line-delimited IPC commands */
  if (strchr(cmd, '\n') != NULL || strchr(cmd, '\r') != NULL) return false;
  /* verify the socket path is a real socket owned by this uid before connect() */
  struct stat sst;
  if (lstat(sock, &sst) != 0 || !S_ISSOCK(sst.st_mode) || sst.st_uid != getuid()) return false;
  char token[33];
  if (!ipc_load_token(sock, token, sizeof(token))) return false;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  struct timeval tv = {.tv_sec = 0, .tv_usec = 400000};
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(sock) >= sizeof(addr.sun_path)) {
    close(fd);
    return false;
  }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return false;
  }

  char payload[960];
  int nw = snprintf(payload, sizeof(payload), "MWM1 %s exec %s\n", token, cmd);
  bool ok = false;
  if (nw > 0 && (size_t)nw < sizeof(payload)) {
    if (send(fd, payload, (size_t)nw, MSG_NOSIGNAL) == nw) {
      char resp[256];
      ssize_t nr = recv(fd, resp, sizeof(resp) - 1, 0);
      if (nr > 0) {
        resp[nr] = '\0';
        if (strstr(resp, "\"ok\":true") != NULL || strstr(resp, "\"ok\": true") != NULL) {
          ok = true;
        }
      }
    }
  }
  close(fd);
  return ok;
}

/* Append shell-safe single-quoted arg to buf. Returns false if no room. */
static bool shell_quote_append(char *buf, size_t cap, size_t *off, const char *arg) {
  size_t o = *off;
  #define PUT(ch) do { if (o + 1 >= cap) return false; buf[o++] = (char)(ch); } while (0)
  PUT('\'');
  for (const char *p = arg; *p; p++) {
    if (*p == '\'') {
      PUT('\''); PUT('\\'); PUT('\''); PUT('\'');
    } else {
      PUT(*p);
    }
  }
  PUT('\'');
  #undef PUT
  buf[o] = '\0';
  *off = o;
  return true;
}

/* Tokenize command line into argv[] without invoking /bin/sh */
static int split_exec_argv(const char *cmd, char *buf, size_t buf_cap,
                           char **argv_out, int max_args) {
  if (!cmd || !buf || !argv_out || max_args < 2) return 0;
  int argc = 0;
  size_t o = 0;
  const char *p = cmd;

  while (*p) {
    while (*p == ' ' || *p == '\t') p++;
    if (!*p) break;
    /* fail rather than silently truncate: arg count or buffer capacity */
    if (argc >= max_args - 1) return -1;
    if (o + 1 >= buf_cap) return -1;

    argv_out[argc++] = buf + o;
    char quote = 0;
    while (*p) {
      if (quote) {
        if (*p == quote) {
          quote = 0;
          p++;
          continue;
        }
        if (quote == '"' && *p == '\\' && p[1]) {
          p++;
        }
        if (o + 1 >= buf_cap) return -1; /* fail, don't truncate */
        buf[o++] = *p;
        p++;
      } else {
        if (*p == ' ' || *p == '\t') break;
        if (*p == '\'' || *p == '"') {
          quote = *p++;
          continue;
        }
        if (*p == '\\' && p[1]) {
          p++;
        }
        if (o + 1 >= buf_cap) return -1; /* fail, don't truncate */
        buf[o++] = *p;
        p++;
      }
    }
    if (o >= buf_cap) return -1; /* no room for NUL */
    buf[o++] = '\0';
  }
  argv_out[argc] = NULL;
  return argc;
}

/* Fork + execvp an argv array detached (double-fork, stdio->/dev/null). */
static int spawn_argv_detached(const char *const *argv) {
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 < 0) _exit(127);
    if (pid2 > 0) _exit(0);
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDOUT_FILENO);
      dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) close(devnull);
    }
    execvp(argv[0], (char *const *)argv);
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return 0;
}

/* --run path: reject CR/LF, shell-quote for IPC, pass argv+2 straight to execvp. */
static int launch_run_argv(const char *const *argv, int argc) {
  for (int i = 0; i < argc; i++) {
    if (strchr(argv[i], '\n') != NULL || strchr(argv[i], '\r') != NULL) return -1;
  }
  /* IPC: shell-quote each arg */
  char quoted[1024];
  size_t off = 0; quoted[0] = '\0';
  bool quoted_ok = true;
  for (int i = 0; i < argc; i++) {
    if (i > 0) { if (off + 1 >= sizeof(quoted)) { quoted_ok=false; break; } quoted[off++]=' '; quoted[off]='\0'; }
    if (!shell_quote_append(quoted, sizeof(quoted), &off, argv[i])) { quoted_ok=false; break; }
  }
  if (quoted_ok && off < sizeof(quoted)) {
    if (try_modernwm_ipc_exec(quoted)) return 0;
  }
  if (!unsandboxed_launch_allowed()) {
    fprintf(stderr,
            "[modernwm-launcher] refusing unsandboxed launch: compositor IPC exec failed "
            "(set MODERNWM_ALLOW_UNSANDBOXED_LAUNCH=1 to allow direct exec)\n");
    return -1;
  }
  /* standalone: argv+2 directly, no re-tokenization */
  return spawn_argv_detached(argv);
}

static int launch_detached(const char *command, bool in_terminal) {
  if (!command || !command[0]) return -1;
  char full_cmd[768];
  int nw;
  if (in_terminal) {
    char term[64];
    find_terminal_command(term, sizeof(term));
    /* terminal-specific exec flag: wezterm `start --`, gnome `--`, else `-e` */
    const char *flag;
    if (strcmp(term, "wezterm") == 0) flag = "start --";
    else if (strcmp(term, "gnome-terminal") == 0 || strcmp(term, "kgx") == 0 ||
             strcmp(term, "ptyxis") == 0) flag = "--";
    else flag = "-e";
    nw = snprintf(full_cmd, sizeof(full_cmd), "%s %s %s", term, flag, command);
  } else {
    nw = snprintf(full_cmd, sizeof(full_cmd), "%s", command);
  }
  if (nw <= 0 || (size_t)nw >= sizeof(full_cmd)) return -1;

  /* Prefer compositor IPC so active sandboxed workspaces enforce msandbox */
  if (try_modernwm_ipc_exec(full_cmd)) {
    return 0;
  }

  if (!unsandboxed_launch_allowed()) {
    fprintf(stderr,
            "[modernwm-launcher] refusing unsandboxed launch of '%s': compositor IPC exec "
            "failed (set MODERNWM_ALLOW_UNSANDBOXED_LAUNCH=1 to allow direct exec)\n",
            full_cmd);
    return -1;
  }
  /* Standalone fallback: direct argv tokenization + execvp() (never /bin/sh -c) */
  char arg_storage[1024];
  char *exec_argv[64];
  int n_args = split_exec_argv(full_cmd, arg_storage, sizeof(arg_storage), exec_argv, 64);
  if (n_args <= 0 || !exec_argv[0] || !exec_argv[0][0]) return -1;

  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    setsid();
    pid_t pid2 = fork();
    if (pid2 < 0) _exit(127);
    if (pid2 > 0) _exit(0);

    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDOUT_FILENO);
      dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) close(devnull);
    }
    execvp(exec_argv[0], exec_argv);
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  return 0;
}

static void restore_termios(void) {
  if (g_raw_active) {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios);
    const char *show = "\033[?25h\033[0m\n";
    ssize_t ignored = write(STDOUT_FILENO, show, strlen(show));
    (void)ignored;
    g_raw_active = 0;
  }
}

static void on_term_signal(int sig) {
  restore_termios();
  _exit(128 + sig);
}

static bool enable_raw_termios(void) {
  if (!isatty(STDIN_FILENO)) return false;
  if (tcgetattr(STDIN_FILENO, &g_orig_termios) < 0) return false;
  struct termios raw = g_orig_termios;
  raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN);
  raw.c_iflag &= (tcflag_t)~(IXON | ICRNL);
  raw.c_cc[VMIN] = 1;
  raw.c_cc[VTIME] = 0;
  if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) < 0) return false;
  g_raw_active = 1;
  atexit(restore_termios);
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_term_signal;
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  struct sigaction sa_stp; memset(&sa_stp, 0, sizeof(sa_stp)); sa_stp.sa_handler = on_sigtstp;
  sigaction(SIGTSTP, &sa_stp, NULL);
  struct sigaction sa_cont; memset(&sa_cont, 0, sizeof(sa_cont)); sa_cont.sa_handler = on_sigcont;
  sigaction(SIGCONT, &sa_cont, NULL);
  struct sigaction sa_win; memset(&sa_win, 0, sizeof(sa_win)); sa_win.sa_handler = on_sigwinch;
  sigaction(SIGWINCH, &sa_win, NULL);
  return true;
}

typedef struct {
  int idx;
  int score;
} MatchItem;

static int cmp_match_item(const void *a, const void *b) {
  const MatchItem *ma = (const MatchItem *)a;
  const MatchItem *mb = (const MatchItem *)b;
  if (ma->score != mb->score) return (mb->score - ma->score);
  return strcasecmp(g_entries[ma->idx].name, g_entries[mb->idx].name);
}

static int filter_entries(const char *query, MatchItem *out, int max_out) {
  int count = 0;
  for (int i = 0; i < g_entry_count && count < max_out; i++) {
    int sc = fuzzy_score(&g_entries[i], query);
    if (sc >= 0) {
      out[count].idx = i;
      out[count].score = sc;
      count++;
    }
  }
  if (count > 1) {
    qsort(out, (size_t)count, sizeof(out[0]), cmp_match_item);
  }
  return count;
}

static void render_tui(const char *query, const MatchItem *matches, int match_count,
                       int selected, int scroll) {
  struct winsize ws;
  int rows = 24, cols = 80;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 6 && ws.ws_col > 20) {
    rows = ws.ws_row;
    cols = ws.ws_col;
  }
  int list_rows = rows - 7;
  if (list_rows < 3) list_rows = 3;

  printf("\033[H\033[2J\033[?25l");
  printf("\033[1;38;2;229;154;36m  MODERNWM \033[38;2;56;189;248m// App Launcher v%s\033[0m\r\n",
         LAUNCHER_VERSION);
  printf("\033[38;2;158;143;121m  Up/Down: Select  |  Enter: Launch  |  Esc: Cancel  |  %d matches\033[0m\r\n",
         match_count);
  printf("\033[38;2;48;39;27m  ");
  for (int c = 2; c < cols - 2 && c < 76; c++) putchar('-');
  printf("\033[0m\r\n");

  printf("  \033[1;38;2;229;154;36m>\033[0m \033[1;38;2;245;239;230m%s\033[38;2;56;189;248m_\033[0m\r\n\r\n",
         query);

  if (match_count == 0) {
    printf("  \033[38;2;251;113;133mNo matching applications. Press Enter to run command \"%s\".\033[0m\r\n",
           query);
  } else {
    for (int r = 0; r < list_rows && (scroll + r) < match_count; r++) {
      int mi = scroll + r;
      const LauncherEntry *e = &g_entries[matches[mi].idx];
      bool sel = (mi == selected);
      if (sel) {
        printf("  \033[48;2;229;154;36m\033[38;2;8;7;5m * %-28.28s  %-34.34s %s \033[0m\r\n",
               e->name, e->exec, e->from_desktop ? "[APP]" : "[BIN]");
      } else {
        printf("    \033[38;2;245;239;230m%-28.28s\033[0m  \033[38;2;158;143;121m%-34.34s\033[0m \033[38;2;56;189;248m%s\033[0m\r\n",
               e->name, e->exec, e->from_desktop ? "[APP]" : "[BIN]");
      }
    }
  }
  fflush(stdout);
}

static void print_usage(void) {
  printf("modernwm-launcher (v%s) — ModernWM CLI Application Launcher\n"
         "Usage:\n"
         "  modernwm-launcher                  Interactive fuzzy launcher (Wayland/TTY)\n"
         "  modernwm-launcher --run <cmd>      Launch command detached directly\n"
         "  modernwm-launcher --list [query]   Print matching apps/commands\n"
         "  modernwm-launcher <query>          Launch best fuzzy match (or print matches if --list)\n"
         "  modernwm-launcher --help           Show help\n"
         "Environment: MODERNWM_ALLOW_UNSANDBOXED_LAUNCH=1 permits direct exec when\n"
         "compositor IPC is unavailable (otherwise launches are refused, not run\n"
         "outside the active workspace sandbox). With no MODERNWM_IPC_SOCK set,\n"
         "the launcher runs standalone and execs directly.\n",
         LAUNCHER_VERSION);
}

int main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);
  if (argc >= 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
    print_usage();
    return 0;
  }
  if (argc >= 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
    printf("modernwm-launcher %s (ModernWM)\n", LAUNCHER_VERSION);
    return 0;
  }
  if (argc >= 2 && strcmp(argv[1], "--run") == 0) {
    if (argc < 3) {
      fprintf(stderr, "modernwm-launcher: --run requires a command argument\n");
      return 1;
    }
    return launch_run_argv((const char *const *)(argv + 2), argc - 2) == 0 ? 0 : 1;
  }

  collect_all_entries(true);

  if (argc >= 2 && strcmp(argv[1], "--list") == 0) {
    const char *q = (argc >= 3) ? argv[2] : "";
    MatchItem *matches = calloc((size_t)(g_entry_count + 1), sizeof(MatchItem));
    if (!matches) return 1;
    int mcnt = filter_entries(q, matches, g_entry_count);
    for (int i = 0; i < mcnt; i++) {
      const LauncherEntry *e = &g_entries[matches[i].idx];
      printf("%s\t%s\t%s\n", e->name, e->exec, e->from_desktop ? "app" : "bin");
    }
    free(matches);
    return 0;
  }

  if (argc >= 2 && argv[1][0] != '-') {
    MatchItem *matches = calloc((size_t)(g_entry_count + 1), sizeof(MatchItem));
    if (!matches) return 1;
    int mcnt = filter_entries(argv[1], matches, g_entry_count);
    int rc = 1;
    if (mcnt > 0) {
      const LauncherEntry *best = &g_entries[matches[0].idx];
      rc = (launch_detached(best->exec, best->terminal) == 0) ? 0 : 1;
    } else {
      rc = (launch_detached(argv[1], false) == 0) ? 0 : 1;
    }
    free(matches);
    return rc;
  }

  if (!enable_raw_termios()) {
    for (int i = 0; i < g_entry_count && i < 25; i++) {
      printf("%s -> %s\n", g_entries[i].name, g_entries[i].exec);
    }
    return 0;
  }

  MatchItem *matches = calloc((size_t)(g_entry_count + 1), sizeof(MatchItem));
  if (!matches) return 1;

  char query[LAUNCHER_MAX_QUERY] = "";
  int selected = 0;
  int scroll = 0;
  int exit_code = 0;

  for (;;) {
    int mcnt = filter_entries(query, matches, g_entry_count);
    if (selected >= mcnt) selected = mcnt > 0 ? mcnt - 1 : 0;
    if (selected < 0) selected = 0;

    struct winsize ws;
    int list_rows = 16;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 7) {
      list_rows = ws.ws_row - 7;
    }
    if (selected < scroll) scroll = selected;
    if (selected >= scroll + list_rows) scroll = selected - list_rows + 1;
    if (scroll < 0) scroll = 0;

    render_tui(query, matches, mcnt, selected, scroll);

    unsigned char ch = 0;
    ssize_t n;
    g_sigwinch = 0;
    do {
      n = read(STDIN_FILENO, &ch, 1);
    } while (n < 0 && errno == EINTR && !g_need_redraw && !g_sigwinch);
    if (n <= 0) {
      if (n < 0 && errno == EINTR && (g_need_redraw || g_sigwinch)) {
        g_need_redraw = 0; g_sigwinch = 0;
        continue; /* re-render (e.g. SIGWINCH/SIGCONT) */
      }
      break;
    }

    if (ch == 27) {
      unsigned char seq[16] = {0};
      struct termios tmp = g_orig_termios;
      tcgetattr(STDIN_FILENO, &tmp);
      tmp.c_cc[VMIN] = 0;
      tmp.c_cc[VTIME] = 1;
      tcsetattr(STDIN_FILENO, TCSANOW, &tmp);
      ssize_t s1;
      do { s1 = read(STDIN_FILENO, &seq[0], 1); } while (s1 < 0 && errno == EINTR);
      size_t slen = 0;
      if (s1 == 1) {
        slen = 1;
        if (seq[0] == '[' || seq[0] == 'O') {
          /* consume full CSI/SS3 until terminating byte 0x40..0x7E */
          for (;;) {
            ssize_t sn;
            unsigned char b;
            do { sn = read(STDIN_FILENO, &b, 1); } while (sn < 0 && errno == EINTR);
            if (sn != 1) break;
            if (slen + 1 < sizeof(seq)) seq[slen++] = b;
            if (b >= 0x40 && b <= 0x7E) break; /* final byte */
          }
        }
      }
      tmp.c_cc[VMIN] = 1;
      tmp.c_cc[VTIME] = 0;
      tcsetattr(STDIN_FILENO, TCSANOW, &tmp);

      if (s1 <= 0) {
        break;
      }
      /* only consume known arrows; ignore other CSI (e.g. ~ terminated) */
      if (seq[0] == '[' && slen >= 2) {
        unsigned char fin = seq[slen - 1];
        if (fin == 'A' && slen == 2 && selected > 0) selected--;
        else if (fin == 'B' && slen == 2 && selected + 1 < mcnt) selected++;
      }
      continue;
    }

    if (ch == 3) {
      break;
    }
    if (ch == '\r' || ch == '\n') {
      restore_termios();
      if (mcnt > 0 && selected >= 0 && selected < mcnt) {
        const LauncherEntry *e = &g_entries[matches[selected].idx];
        exit_code = (launch_detached(e->exec, e->terminal) == 0) ? 0 : 1;
      } else if (query[0]) {
        exit_code = (launch_detached(query, false) == 0) ? 0 : 1;
      }
      free(matches);
      return exit_code;
    }
    if (ch == 127 || ch == '\b') {
      size_t qlen = strlen(query);
      if (qlen > 0) {
        query[qlen - 1] = '\0';
        selected = 0;
        scroll = 0;
      }
      continue;
    }
    if (ch == 21) {
      query[0] = '\0';
      selected = 0;
      scroll = 0;
      continue;
    }
    if (isprint(ch)) {
      size_t qlen = strlen(query);
      if (qlen + 1 < sizeof(query)) {
        query[qlen] = (char)ch;
        query[qlen + 1] = '\0';
        selected = 0;
        scroll = 0;
      }
    }
  }

  restore_termios();
  free(matches);
  return 0;
}
