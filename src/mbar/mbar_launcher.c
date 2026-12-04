/*
 * mbar_launcher.c — Unified App Launcher core for ModernWM Shell (mbar)
 * Copyright (c) 2026 ModernWM Contributors — MIT License
 *
 * Pure C11/POSIX XDG .desktop + $PATH scanner, FNV-1a deduplicator, fuzzy
 * matcher, compositor-IPC detached launcher (honoring active workspace
 * msandbox isolation), and terminal/CLI fallback.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mbar_launcher.h"
#include "modernwm-common.h"
#include "mwm_ipc_proto.h"
#include "mwm_keybind.h"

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
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define DEDUP_HASH_CAP (MBAR_LAUNCHER_MAX_APPS * 4)

static struct termios g_orig_termios;
static volatile sig_atomic_t g_raw_active = 0;
static volatile sig_atomic_t g_need_redraw = 0;
static volatile sig_atomic_t g_sigwinch = 0;
static void restore_termios(void);

static void on_sigtstp(int sig) {
  (void)sig;
  restore_termios();
  signal(SIGTSTP, SIG_DFL);
  raise(SIGTSTP);
}

static void on_sigcont(int sig) {
  (void)sig;
  struct sigaction sa_tstp;
  memset(&sa_tstp, 0, sizeof(sa_tstp));
  sa_tstp.sa_handler = on_sigtstp;
  sigemptyset(&sa_tstp.sa_mask);
  sigaction(SIGTSTP, &sa_tstp, NULL);
  if (isatty(STDIN_FILENO)) {
    struct termios raw = g_orig_termios;
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN);
    raw.c_iflag &= (tcflag_t)~(IXON | ICRNL);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    g_raw_active = 1;
  }
  g_need_redraw = 1;
}

static void on_sigwinch(int sig) {
  (void)sig;
  g_sigwinch = 1;
  g_need_redraw = 1;
}

/* Strip ASCII control/ESC characters (< 0x20, 0x7F) to prevent UI/TUI injection */
static void sanitize_text_copy(char *dst, size_t cap, const char *src) {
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

static int fuzzy_score(const MbarLauncherEntry *e, const char *q) {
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
        out[o++] = '%';
        i++;
        continue;
      }
      if (strchr("fFuUdDnNickvm", (int)code) != NULL) {
        i++;
        continue;
      }
    }
    out[o++] = raw[i];
  }
  out[o] = '\0';
  char *trimmed = modernwm_trim_inplace(out);
  if (trimmed != out) {
    memmove(out, trimmed, strlen(trimmed) + 1);
  }
}

typedef struct {
  char **pair_tbl;
  char **name_tbl;
} DedupState;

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

static void add_entry_unique(MbarLauncherIndex *idx, DedupState *dd,
                             const char *name, const char *exec_cmd,
                             const char *generic, bool terminal, bool from_desktop) {
  if (!idx || !dd || !name || !name[0] || !exec_cmd || !exec_cmd[0]) return;
  char clean_name[96], clean_exec[384], clean_gen[64];
  sanitize_text_copy(clean_name, sizeof(clean_name), name);
  sanitize_text_copy(clean_exec, sizeof(clean_exec), exec_cmd);
  sanitize_text_copy(clean_gen, sizeof(clean_gen), generic ? generic : "");
  char *cn = modernwm_trim_inplace(clean_name);
  char *ce = modernwm_trim_inplace(clean_exec);
  char *cg = modernwm_trim_inplace(clean_gen);
  if (!cn[0] || !ce[0]) return;

  char pair[512];
  snprintf(pair, sizeof(pair), "%s\x01%s", cn, ce);
  if (hash_seen(dd->pair_tbl, pair, false)) return;
  if (!from_desktop && hash_seen(dd->name_tbl, cn, false)) return;

  if (idx->count >= MBAR_LAUNCHER_MAX_APPS) return;
  hash_seen(dd->pair_tbl, pair, true);
  hash_seen(dd->name_tbl, cn, true);

  MbarLauncherEntry *e = &idx->entries[idx->count++];
  memset(e, 0, sizeof(*e));
  modernwm_safe_copy(e->name, sizeof(e->name), cn);
  modernwm_safe_copy(e->exec, sizeof(e->exec), ce);
  modernwm_safe_copy(e->generic, sizeof(e->generic), cg);
  e->terminal = terminal;
  e->from_desktop = from_desktop;
}

static bool fmt_path(char *dst, size_t cap, const char *fmt, const char *a, const char *b) {
  int n = b ? snprintf(dst, cap, fmt, a, b) : snprintf(dst, cap, fmt, a);
  return n > 0 && (size_t)n < cap;
}

static void parse_desktop_file(MbarLauncherIndex *idx, DedupState *dd, const char *path) {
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
    char *s = modernwm_trim_inplace(line);
    if (!s[0] || s[0] == '#') continue;
    if (s[0] == '[') {
      in_desktop_entry = (strcmp(s, "[Desktop Entry]") == 0);
      continue;
    }
    if (!in_desktop_entry) continue;
    char *eq = strchr(s, '=');
    if (!eq) continue;
    *eq = '\0';
    char *k = modernwm_trim_inplace(s);
    char *v = modernwm_trim_inplace(eq + 1);

    if (strcmp(k, "Type") == 0) {
      modernwm_safe_copy(type_str, sizeof(type_str), v);
    } else if (strcmp(k, "NoDisplay") == 0) {
      no_display = (strcasecmp(v, "true") == 0);
    } else if (strcmp(k, "Hidden") == 0) {
      hidden = (strcasecmp(v, "true") == 0);
    } else if (strcmp(k, "Terminal") == 0) {
      terminal = (strcasecmp(v, "true") == 0);
    } else if (strcmp(k, "Name") == 0 && !name[0]) {
      sanitize_text_copy(name, sizeof(name), v);
    } else if (strcmp(k, "GenericName") == 0 && !generic[0]) {
      sanitize_text_copy(generic, sizeof(generic), v);
    } else if (strcmp(k, "Exec") == 0 && !exec_raw[0]) {
      strip_desktop_field_codes(v, exec_raw, sizeof(exec_raw));
    }
  }
  fclose(fp);

  if (no_display || hidden) return;
  if (type_str[0] && strcmp(type_str, "Application") != 0) return;
  if (!name[0] || !exec_raw[0]) return;
  add_entry_unique(idx, dd, name, exec_raw, generic, terminal, true);
}

static void scan_desktop_dir(MbarLauncherIndex *idx, DedupState *dd, const char *dir_path) {
  DIR *d = opendir(dir_path);
  if (!d) return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.') continue;
    size_t len = strlen(ent->d_name);
    if (len < 9 || strcmp(ent->d_name + len - 8, ".desktop") != 0) continue;
    char full[1024];
    if (!fmt_path(full, sizeof(full), "%s/%s", dir_path, ent->d_name)) continue;
    parse_desktop_file(idx, dd, full);
  }
  closedir(d);
}

static void scan_path_bins(MbarLauncherIndex *idx, DedupState *dd) {
  const char *path_env = getenv("PATH");
  if (!path_env || !path_env[0]) return;
  char *dup = strdup(path_env);
  if (!dup) return;

  char *save = NULL;
  for (char *tok = strtok_r(dup, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
    DIR *d = opendir(tok);
    if (!d) continue;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && idx->count < MBAR_LAUNCHER_MAX_APPS) {
      if (ent->d_name[0] == '.') continue;
      char full[1024];
      if (!fmt_path(full, sizeof(full), "%s/%s", tok, ent->d_name)) continue;
      struct stat st;
      if (stat(full, &st) == 0 && S_ISREG(st.st_mode) && access(full, X_OK) == 0) {
        add_entry_unique(idx, dd, ent->d_name, ent->d_name, "CLI Binary", false, false);
      }
    }
    closedir(d);
  }
  free(dup);
}

static int cmp_entries_name(const void *a, const void *b) {
  const MbarLauncherEntry *ea = (const MbarLauncherEntry *)a;
  const MbarLauncherEntry *eb = (const MbarLauncherEntry *)b;
  if (ea->from_desktop != eb->from_desktop) {
    return ea->from_desktop ? -1 : 1;
  }
  return strcasecmp(ea->name, eb->name);
}

void mbar_launcher_index_load(MbarLauncherIndex *idx, bool include_path) {
  if (!idx) return;
  idx->count = 0;
  idx->loaded = false;

  DedupState dd;
  dd.pair_tbl = calloc(DEDUP_HASH_CAP, sizeof(char *));
  dd.name_tbl = calloc(DEDUP_HASH_CAP, sizeof(char *));
  if (!dd.pair_tbl || !dd.name_tbl) {
    free(dd.pair_tbl);
    free(dd.name_tbl);
    return;
  }

  const char *xdg_data_home = getenv("XDG_DATA_HOME");
  const char *home = getenv("HOME");
  if (xdg_data_home && xdg_data_home[0] == '/') {
    char p[512];
    if (fmt_path(p, sizeof(p), "%s/applications", xdg_data_home, NULL)) scan_desktop_dir(idx, &dd, p);
  } else if (home && home[0]) {
    char p[512];
    if (fmt_path(p, sizeof(p), "%s/.local/share/applications", home, NULL)) scan_desktop_dir(idx, &dd, p);
  }
  if (home && home[0]) {
    char p[512];
    if (fmt_path(p, sizeof(p), "%s/.local/share/flatpak/exports/share/applications", home, NULL)) {
      scan_desktop_dir(idx, &dd, p);
    }
  }

  const char *xdg_data_dirs = getenv("XDG_DATA_DIRS");
  if (xdg_data_dirs && xdg_data_dirs[0]) {
    char *dup = strdup(xdg_data_dirs);
    if (dup) {
      char *save = NULL;
      for (char *tok = strtok_r(dup, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        if (tok[0] != '/') continue;
        char p[512];
        if (fmt_path(p, sizeof(p), "%s/applications", tok, NULL)) scan_desktop_dir(idx, &dd, p);
      }
      free(dup);
    }
  } else {
    scan_desktop_dir(idx, &dd, "/usr/local/share/applications");
    scan_desktop_dir(idx, &dd, "/usr/share/applications");
  }
  scan_desktop_dir(idx, &dd, "/var/lib/flatpak/exports/share/applications");

  if (include_path) {
    scan_path_bins(idx, &dd);
  }
  if (idx->count > 1) {
    qsort(idx->entries, (size_t)idx->count, sizeof(idx->entries[0]), cmp_entries_name);
  }

  for (size_t i = 0; i < DEDUP_HASH_CAP; i++) {
    free(dd.pair_tbl[i]);
    free(dd.name_tbl[i]);
  }
  free(dd.pair_tbl);
  free(dd.name_tbl);
  idx->loaded = true;
}

static const MbarLauncherIndex *g_sort_idx = NULL;

static int cmp_match_item(const void *a, const void *b) {
  const MbarLauncherMatch *ma = (const MbarLauncherMatch *)a;
  const MbarLauncherMatch *mb = (const MbarLauncherMatch *)b;
  if (ma->score != mb->score) return mb->score - ma->score;
  if (g_sort_idx) {
    return strcasecmp(g_sort_idx->entries[ma->idx].name,
                      g_sort_idx->entries[mb->idx].name);
  }
  return ma->idx - mb->idx;
}

int mbar_launcher_filter(const MbarLauncherIndex *idx, const char *query,
                         MbarLauncherMatch *out, int max_out) {
  if (!idx || !out || max_out <= 0) return 0;
  int count = 0;
  for (int i = 0; i < idx->count && count < max_out; i++) {
    int sc = fuzzy_score(&idx->entries[i], query);
    if (sc >= 0) {
      out[count].idx = i;
      out[count].score = sc;
      count++;
    }
  }
  if (count > 1) {
    g_sort_idx = idx;
    qsort(out, (size_t)count, sizeof(out[0]), cmp_match_item);
    g_sort_idx = NULL;
  }
  return count;
}

static void find_terminal_command(char *out, size_t cap) {
  const char *env = getenv("TERMINAL");
  if (env && env[0]) {
    modernwm_safe_copy(out, cap, env);
    return;
  }
  static const char *const terms[] = {
      "foot", "kitty", "alacritty", "wezterm", "ptyxis", "xterm", NULL};
  const char *path_env = getenv("PATH");
  if (path_env) {
    for (int i = 0; terms[i]; i++) {
      char *dup = strdup(path_env);
      if (!dup) break;
      char *save = NULL;
      bool found = false;
      for (char *tok = strtok_r(dup, ":", &save); tok; tok = strtok_r(NULL, ":", &save)) {
        char probe[512];
        if (!fmt_path(probe, sizeof(probe), "%s/%s", tok, terms[i])) continue;
        if (access(probe, X_OK) == 0) {
          found = true;
          break;
        }
      }
      free(dup);
      if (found) {
        modernwm_safe_copy(out, cap, terms[i]);
        return;
      }
    }
  }
  modernwm_safe_copy(out, cap, "foot");
}

static bool try_modernwm_ipc_exec(const char *cmd) {
  if (!cmd || !cmd[0]) return false;
  char req[1024];
  int nw = snprintf(req, sizeof(req), "exec %s", cmd);
  if (nw <= 0 || (size_t)nw >= sizeof(req)) return false;
  char resp[256] = "";
  if (mwm_ipc_client_call(req, resp, sizeof(resp), 400) != MWM_OK) {
    return false;
  }
  return (strstr(resp, "\"ok\":true") != NULL || strstr(resp, "\"ok\": true") != NULL);
}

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

static int spawn_argv_detached(const char *const *argv) {
  if (!argv || !argv[0]) return -1;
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

int mbar_launcher_launch_argv(const char *const *argv, int argc) {
  if (!argv || argc <= 0) return -1;
  for (int i = 0; i < argc; i++) {
    if (!argv[i] || strchr(argv[i], '\n') != NULL || strchr(argv[i], '\r') != NULL) {
      return -1;
    }
  }
  char quoted[1024];
  size_t off = 0;
  quoted[0] = '\0';
  bool quoted_ok = true;
  for (int i = 0; i < argc; i++) {
    if (i > 0) {
      if (off + 1 >= sizeof(quoted)) { quoted_ok = false; break; }
      quoted[off++] = ' ';
      quoted[off] = '\0';
    }
    if (!shell_quote_append(quoted, sizeof(quoted), &off, argv[i])) {
      quoted_ok = false;
      break;
    }
  }
  if (quoted_ok && off < sizeof(quoted) && try_modernwm_ipc_exec(quoted)) {
    return 0;
  }
  return spawn_argv_detached(argv);
}

int mbar_launcher_launch(const char *command, bool in_terminal) {
  if (!command || !command[0]) return -1;
  char full_cmd[768];
  int nw;
  if (in_terminal) {
    char term[64];
    find_terminal_command(term, sizeof(term));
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

  if (try_modernwm_ipc_exec(full_cmd)) {
    return 0;
  }

  char arg_storage[1024];
  char *exec_argv[64];
  int n_args = mwm_tokenize_argv(full_cmd, arg_storage, sizeof(arg_storage), exec_argv, 64);
  if (n_args <= 0 || !exec_argv[0] || !exec_argv[0][0]) return -1;
  return spawn_argv_detached((const char *const *)exec_argv);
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

  struct sigaction sa_stp;
  memset(&sa_stp, 0, sizeof(sa_stp));
  sa_stp.sa_handler = on_sigtstp;
  sigaction(SIGTSTP, &sa_stp, NULL);

  struct sigaction sa_cont;
  memset(&sa_cont, 0, sizeof(sa_cont));
  sa_cont.sa_handler = on_sigcont;
  sigaction(SIGCONT, &sa_cont, NULL);

  struct sigaction sa_win;
  memset(&sa_win, 0, sizeof(sa_win));
  sa_win.sa_handler = on_sigwinch;
  sigaction(SIGWINCH, &sa_win, NULL);
  return true;
}

static void render_tui(const MbarLauncherIndex *idx, const char *query,
                       const MbarLauncherMatch *matches, int match_count,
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
         MODERNWM_VERSION);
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
      const MbarLauncherEntry *e = &idx->entries[matches[mi].idx];
      if (mi == selected) {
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

int mbar_launcher_run_cli(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);

  /* Skip leading mode flag if invoked via mbar --launcher / --launcher-cli */
  int arg_start = 1;
  if (arg_start < argc &&
      (strcmp(argv[arg_start], "--launcher") == 0 ||
       strcmp(argv[arg_start], "--toggle-launcher") == 0 ||
       strcmp(argv[arg_start], "--launcher-cli") == 0)) {
    arg_start++;
  }

  if (arg_start < argc && strcmp(argv[arg_start], "--run") == 0) {
    if (arg_start + 1 >= argc) {
      fprintf(stderr, "mbar launcher: --run requires a command argument\n");
      return 1;
    }
    return mbar_launcher_launch_argv((const char *const *)(argv + arg_start + 1),
                                     argc - (arg_start + 1)) == 0
               ? 0
               : 1;
  }

  MbarLauncherIndex *idx = calloc(1, sizeof(*idx));
  if (!idx) return 1;
  mbar_launcher_index_load(idx, true);

  if (arg_start < argc && strcmp(argv[arg_start], "--list") == 0) {
    const char *q = (arg_start + 1 < argc) ? argv[arg_start + 1] : "";
    MbarLauncherMatch *matches = calloc((size_t)(idx->count + 1), sizeof(*matches));
    if (!matches) { free(idx); return 1; }
    int mcnt = mbar_launcher_filter(idx, q, matches, idx->count);
    for (int i = 0; i < mcnt; i++) {
      const MbarLauncherEntry *e = &idx->entries[matches[i].idx];
      printf("%s\t%s\t%s\n", e->name, e->exec, e->from_desktop ? "app" : "bin");
    }
    free(matches);
    free(idx);
    return 0;
  }

  if (arg_start < argc && argv[arg_start][0] != '-') {
    MbarLauncherMatch *matches = calloc((size_t)(idx->count + 1), sizeof(*matches));
    if (!matches) { free(idx); return 1; }
    int mcnt = mbar_launcher_filter(idx, argv[arg_start], matches, idx->count);
    int rc = 1;
    if (mcnt > 0) {
      const MbarLauncherEntry *best = &idx->entries[matches[0].idx];
      rc = (mbar_launcher_launch(best->exec, best->terminal) == 0) ? 0 : 1;
    } else {
      rc = (mbar_launcher_launch(argv[arg_start], false) == 0) ? 0 : 1;
    }
    free(matches);
    free(idx);
    return rc;
  }

  if (!enable_raw_termios()) {
    for (int i = 0; i < idx->count && i < 25; i++) {
      printf("%s -> %s\n", idx->entries[i].name, idx->entries[i].exec);
    }
    free(idx);
    return 0;
  }

  MbarLauncherMatch *matches = calloc((size_t)(idx->count + 1), sizeof(*matches));
  if (!matches) {
    restore_termios();
    free(idx);
    return 1;
  }

  char query[MBAR_LAUNCHER_MAX_QUERY] = "";
  int selected = 0;
  int scroll = 0;
  int exit_code = 0;

  for (;;) {
    int mcnt = mbar_launcher_filter(idx, query, matches, idx->count);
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

    render_tui(idx, query, matches, mcnt, selected, scroll);

    unsigned char ch = 0;
    ssize_t n;
    g_sigwinch = 0;
    do {
      n = read(STDIN_FILENO, &ch, 1);
    } while (n < 0 && errno == EINTR && !g_need_redraw && !g_sigwinch);
    if (n <= 0) {
      if (n < 0 && errno == EINTR && (g_need_redraw || g_sigwinch)) {
        g_need_redraw = 0;
        g_sigwinch = 0;
        continue;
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
          for (;;) {
            ssize_t sn;
            unsigned char b;
            do { sn = read(STDIN_FILENO, &b, 1); } while (sn < 0 && errno == EINTR);
            if (sn != 1) break;
            if (slen + 1 < sizeof(seq)) seq[slen++] = b;
            if (b >= 0x40 && b <= 0x7E) break;
          }
        }
      }
      tmp.c_cc[VMIN] = 1;
      tmp.c_cc[VTIME] = 0;
      tcsetattr(STDIN_FILENO, TCSANOW, &tmp);

      if (s1 <= 0) break;
      if (seq[0] == '[' && slen >= 2) {
        unsigned char fin = seq[slen - 1];
        if (fin == 'A' && slen == 2 && selected > 0) selected--;
        else if (fin == 'B' && slen == 2 && selected + 1 < mcnt) selected++;
      }
      continue;
    }

    if (ch == 3) break;
    if (ch == '\r' || ch == '\n') {
      restore_termios();
      if (mcnt > 0 && selected >= 0 && selected < mcnt) {
        const MbarLauncherEntry *e = &idx->entries[matches[selected].idx];
        exit_code = (mbar_launcher_launch(e->exec, e->terminal) == 0) ? 0 : 1;
      } else if (query[0]) {
        exit_code = (mbar_launcher_launch(query, false) == 0) ? 0 : 1;
      }
      free(matches);
      free(idx);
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
  free(idx);
  return 0;
}
