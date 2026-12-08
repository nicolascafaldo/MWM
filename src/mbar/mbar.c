/*
 * mbar - ModernWM Standalone Status Bar & System Tray (mwm-bar v0.1.0)
 * Copyright (c) 2026 ModernWM Contributors — MIT License
 *
 * Lightweight Wayland layer-shell client (namespace "mbar") using wl_shm +
 * PangoCairo. Reads ~/.config/modernwm/modernwm.config, supports SIGUSR2 reload,
 * communicates with modernwm-compositor via $MODERNWM_IPC_SOCK, and renders live
 * workspaces, hardware telemetry, and dual-chromatic borders.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <cairo.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#include "mwm_backlight.h"
#include "mwm_mpris.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MBAR_HEIGHT 34
#define MBAR_MARGIN_X 10
#define MBAR_MARGIN_Y 6
#define MBAR_MAX_WORKSPACES 16
#define MBAR_MAX_ZONES 32

typedef struct {
  double r, g, b;
} MbarRgb;

typedef enum {
  MBAR_ACT_NONE = 0,
  MBAR_ACT_START_MENU,
  MBAR_ACT_APPS,
  MBAR_ACT_WORKSPACE,
  MBAR_ACT_LAYOUT,
  MBAR_ACT_CPU_MEM,
  MBAR_ACT_GPU,
  MBAR_ACT_NET,
  MBAR_ACT_BT,
  MBAR_ACT_VOL_TOGGLE,
  MBAR_ACT_BRIGHTNESS,
  MBAR_ACT_MEDIA,
  MBAR_ACT_BATTERY,
  MBAR_ACT_CFG,
  MBAR_ACT_CLOCK,
} MbarActionKind;

typedef struct {
  int x, y, w, h;
  MbarActionKind kind;
  int arg;
} MbarHitZone;

typedef struct {
  char name[48];
  int index;
  bool active;
  bool sandboxed;
  bool sandbox_persistent;
} MbarWorkspace;

typedef struct {
  bool floating;
  bool bottom;
  bool enabled;
  bool show_workspaces;
  bool show_clock;
  bool show_layout;
  bool show_cfg;
  bool show_cpu_mem;
  bool show_gpu;
  bool show_battery;
  bool show_network;
  bool show_bluetooth;
  bool show_volume;
  bool show_brightness;
  bool show_media;
  int rounding;
  int border_size;
  int border_angle;
  char border_style[28];

  MbarRgb void_bg;
  MbarRgb surface_bg;
  MbarRgb panel_bg;
  MbarRgb border_col;
  MbarRgb accent;
  MbarRgb sec;
  MbarRgb text;
  MbarRgb muted;
  MbarRgb border_a;
  MbarRgb border_b;
  bool has_border_a;
  bool has_border_b;
} MbarConfig;

typedef struct {
  int cpu_pct;
  double mem_used_gb;
  double mem_total_gb;
  int gpu_pct;
  bool has_gpu;
  bool net_up;
  bool net_is_wifi;
  char net_label[24];
  bool bt_present;
  bool bt_powered;
  int bat_pct;
  bool has_battery;
  bool bat_charging;
  int vol_pct;
  bool vol_muted;
  bool has_vol;
  int bright_pct;
  bool has_brightness;
  bool has_media;
  bool media_playing;
  char media_title[64];
  char layout_label[16];
  char clock_str[32];
  uint64_t prev_cpu_total;
  uint64_t prev_cpu_idle;
} MbarMetrics;

typedef struct {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct wl_seat *seat;
  struct wl_pointer *pointer;
  struct zwlr_layer_shell_v1 *layer_shell;

  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer_surface;

  int width;
  int height;
  bool configured;
  bool running;
  bool dirty;

  double ptr_x;
  double ptr_y;
  int hover_zone;

  MbarConfig cfg;
  MbarMetrics metrics;
  MbarWorkspace workspaces[MBAR_MAX_WORKSPACES];
  int workspace_count;

  MbarHitZone zones[MBAR_MAX_ZONES];
  int zone_count;

  time_t last_metric_sec;
} MbarApp;

static volatile sig_atomic_t g_reload_req = 0;
static volatile sig_atomic_t g_quit_req = 0;

static void handle_sigusr2(int sig) {
  (void)sig;
  g_reload_req = 1;
}

static void handle_sigterm(int sig) {
  (void)sig;
  g_quit_req = 1;
}

static void safe_copy(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t len = strnlen(src, cap - 1);
  memcpy(dst, src, len);
  dst[len] = '\0';
}

static char *trim_inplace(char *s) {
  if (!s) return s;
  size_t n = strlen(s);
  while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' ||
                   s[n - 1] == ' ' || s[n - 1] == '\t')) {
    s[--n] = '\0';
  }
  size_t st = 0;
  while (s[st] == ' ' || s[st] == '\t') st++;
  if (st > 0) memmove(s, s + st, n - st + 1);
  return s;
}

static bool parse_hex_rgb(const char *raw, MbarRgb *out) {
  if (!raw || !out) return false;
  const char *p = raw;
  if (*p == '#') p++;
  if (strlen(p) != 6) return false; /* exactly 6 hex digits, no trailing garbage */
  for (int i = 0; i < 6; i++) {
    if (!isxdigit((unsigned char)p[i])) return false;
  }
  unsigned int r = 0, g = 0, b = 0;
  if (sscanf(p, "%02x%02x%02x", &r, &g, &b) != 3) return false;
  out->r = r / 255.0;
  out->g = g / 255.0;
  out->b = b / 255.0;
  return true;
}

static bool parse_bool(const char *v) {
  return (strcasecmp(v, "true") == 0 || strcmp(v, "1") == 0 ||
          strcasecmp(v, "yes") == 0 || strcasecmp(v, "on") == 0);
}

/* Bounded config integer: strtol + ERANGE/endptr/range checks instead of
 * atoi (overflow on a long digit run is UB). False keeps the default. */
static bool parse_config_int(const char *v, int lo, int hi, int *out) {
  if (!v || !out) return false;
  errno = 0;
  char *end = NULL;
  long n = strtol(v, &end, 10);
  if (errno == ERANGE || end == v || !end || *end != '\0' || n < lo || n > hi) return false;
  *out = (int)n;
  return true;
}

static void cfg_set_defaults(MbarConfig *c) {
  memset(c, 0, sizeof(*c));
  c->enabled = true;
  c->floating = true;
  c->bottom = false;
  c->show_workspaces = true;
  c->show_clock = true;
  c->show_layout = false;
  c->show_cfg = false;
  c->show_cpu_mem = false;
  c->show_gpu = false;
  c->show_battery = false;
  c->show_network = false;
  c->show_bluetooth = false;
  c->show_volume = false;
  c->show_brightness = false;
  c->show_media = false;
  c->rounding = 10;
  c->border_size = 2;
  c->border_angle = 45;
  safe_copy(c->border_style, sizeof(c->border_style), "chromatic-ring");

  parse_hex_rgb("#1c2027", &c->void_bg);
  parse_hex_rgb("#242933", &c->surface_bg);
  parse_hex_rgb("#2c323e", &c->panel_bg);
  parse_hex_rgb("#414a5c", &c->border_col);
  parse_hex_rgb("#22d3ee", &c->accent);
  parse_hex_rgb("#a78bfa", &c->sec);
  parse_hex_rgb("#e8edf5", &c->text);
  parse_hex_rgb("#96a3b8", &c->muted);
  c->border_a = c->accent;
  c->border_b = c->sec;
}

static void apply_palette_preset(MbarConfig *c, const char *name) {
  if (strcasecmp(name, "phosphor-amber") == 0) {
    parse_hex_rgb("#1f1d1b", &c->void_bg);
    parse_hex_rgb("#282522", &c->surface_bg);
    parse_hex_rgb("#312d29", &c->panel_bg);
    parse_hex_rgb("#4b443d", &c->border_col);
    parse_hex_rgb("#e59a24", &c->accent);
    parse_hex_rgb("#38bdf8", &c->sec);
    parse_hex_rgb("#f5efe6", &c->text);
    parse_hex_rgb("#afa18d", &c->muted);
  } else if (strcasecmp(name, "astral-cyan") == 0) {
    parse_hex_rgb("#1c2027", &c->void_bg);
    parse_hex_rgb("#242933", &c->surface_bg);
    parse_hex_rgb("#2c323e", &c->panel_bg);
    parse_hex_rgb("#414a5c", &c->border_col);
    parse_hex_rgb("#22d3ee", &c->accent);
    parse_hex_rgb("#a78bfa", &c->sec);
    parse_hex_rgb("#e8edf5", &c->text);
    parse_hex_rgb("#96a3b8", &c->muted);
  } else if (strcasecmp(name, "pc98-emerald") == 0) {
    parse_hex_rgb("#1a211e", &c->void_bg);
    parse_hex_rgb("#222b27", &c->surface_bg);
    parse_hex_rgb("#2b3631", &c->panel_bg);
    parse_hex_rgb("#3e5249", &c->border_col);
    parse_hex_rgb("#34d399", &c->accent);
    parse_hex_rgb("#fbbf24", &c->sec);
    parse_hex_rgb("#e8f4ed", &c->text);
    parse_hex_rgb("#8bb29e", &c->muted);
  } else if (strcasecmp(name, "solaris-crimson") == 0) {
    parse_hex_rgb("#211b24", &c->void_bg);
    parse_hex_rgb("#2a232e", &c->surface_bg);
    parse_hex_rgb("#332b38", &c->panel_bg);
    parse_hex_rgb("#4f4059", &c->border_col);
    parse_hex_rgb("#fb7185", &c->accent);
    parse_hex_rgb("#fbbf24", &c->sec);
    parse_hex_rgb("#f8edf1", &c->text);
    parse_hex_rgb("#b291a6", &c->muted);
  } else if (strcasecmp(name, "nordic-mono") == 0) {
    parse_hex_rgb("#1e222a", &c->void_bg);
    parse_hex_rgb("#262b35", &c->surface_bg);
    parse_hex_rgb("#2f3542", &c->panel_bg);
    parse_hex_rgb("#464f63", &c->border_col);
    parse_hex_rgb("#60a5fa", &c->accent);
    parse_hex_rgb("#cbd5e1", &c->sec);
    parse_hex_rgb("#f1f5f9", &c->text);
    parse_hex_rgb("#94a3b8", &c->muted);
  }
}

static void load_modernwm_config(MbarConfig *c) {
  cfg_set_defaults(c);
  const char *xdg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  char path[512] = "";
  if (xdg && xdg[0]) {
    snprintf(path, sizeof(path), "%s/modernwm/modernwm.config", xdg);
  } else if (home && home[0]) {
    snprintf(path, sizeof(path), "%s/.config/modernwm/modernwm.config", home);
  }
  FILE *fp = path[0] ? fopen(path, "r") : NULL;
  if (!fp) return;

  char sec[64] = "";
  char line[512];
  bool has_pal_preset = false;
  char pal_preset[64] = "";
  bool has_void = false, has_surf = false, has_panel = false, has_border = false;
  bool has_acc = false, has_sec = false, has_text = false, has_muted = false;
  MbarRgb ov_void = {0}, ov_surf = {0}, ov_panel = {0}, ov_border = {0};
  MbarRgb ov_acc = {0}, ov_sec = {0}, ov_text = {0}, ov_muted = {0};
  while (fgets(line, sizeof(line), fp)) {
    char *s = trim_inplace(line);
    if (!s[0] || s[0] == '#') continue;
    if (s[0] == '[') {
      char *e = strchr(s, ']');
      if (e) *e = '\0';
      safe_copy(sec, sizeof(sec), s + 1);
      continue;
    }
    char *eq = strchr(s, '=');
    if (!eq) continue;
    *eq = '\0';
    char *k = trim_inplace(s);
    char *v = trim_inplace(eq + 1);
    size_t vlen = strlen(v);
    if (vlen >= 2 && v[0] == '"' && v[vlen - 1] == '"') {
      v[vlen - 1] = '\0';
      v++;
    }

    if (strcmp(sec, "status_bar") == 0) {
      if (strcmp(k, "enabled") == 0) c->enabled = parse_bool(v);
      else if (strcmp(k, "floating") == 0) c->floating = parse_bool(v);
      else if (strcmp(k, "position") == 0) c->bottom = (strcasecmp(v, "bottom") == 0);
      else if (strcmp(k, "show_workspaces") == 0) c->show_workspaces = parse_bool(v);
      else if (strcmp(k, "show_clock") == 0) c->show_clock = parse_bool(v);
      else if (strcmp(k, "show_layout") == 0) c->show_layout = parse_bool(v);
      else if (strcmp(k, "show_cfg") == 0) c->show_cfg = parse_bool(v);
      else if (strcmp(k, "show_cpu_mem") == 0) c->show_cpu_mem = parse_bool(v);
      else if (strcmp(k, "show_gpu") == 0) c->show_gpu = parse_bool(v);
      else if (strcmp(k, "show_battery") == 0) c->show_battery = parse_bool(v);
      else if (strcmp(k, "show_network") == 0) c->show_network = parse_bool(v);
      else if (strcmp(k, "show_bluetooth") == 0) c->show_bluetooth = parse_bool(v);
      else if (strcmp(k, "show_volume") == 0) c->show_volume = parse_bool(v);
      else if (strcmp(k, "show_brightness") == 0) c->show_brightness = parse_bool(v);
      else if (strcmp(k, "show_media") == 0) c->show_media = parse_bool(v);
    } else if (strcmp(sec, "decoration") == 0) {
      if (strcmp(k, "rounding") == 0) { int n; if (parse_config_int(v, 0, 64, &n)) c->rounding = n; }
      else if (strcmp(k, "border_size") == 0) { int n; if (parse_config_int(v, 0, 64, &n)) c->border_size = n; }
      else if (strcmp(k, "border_angle") == 0) { int n; if (parse_config_int(v, -360, 360, &n)) c->border_angle = n; }
      else if (strcmp(k, "border_style") == 0) safe_copy(c->border_style, sizeof(c->border_style), v);
      else if (strcmp(k, "border_color_a") == 0 && parse_hex_rgb(v, &c->border_a)) c->has_border_a = true;
      else if (strcmp(k, "border_color_b") == 0 && parse_hex_rgb(v, &c->border_b)) c->has_border_b = true;
    } else if (strcmp(sec, "palette") == 0) {
      if (strcmp(k, "preset") == 0 || strcmp(k, "id") == 0 || strcmp(k, "theme") == 0) {
        has_pal_preset = true;
        safe_copy(pal_preset, sizeof(pal_preset), v);
      }
      else if (strcmp(k, "void_bg") == 0 && parse_hex_rgb(v, &ov_void)) has_void = true;
      else if (strcmp(k, "surface_bg") == 0 && parse_hex_rgb(v, &ov_surf)) has_surf = true;
      else if (strcmp(k, "panel_bg") == 0 && parse_hex_rgb(v, &ov_panel)) has_panel = true;
      else if (strcmp(k, "border_color") == 0 && parse_hex_rgb(v, &ov_border)) has_border = true;
      else if (strcmp(k, "accent_color") == 0 && parse_hex_rgb(v, &ov_acc)) has_acc = true;
      else if (strcmp(k, "secondary_color") == 0 && parse_hex_rgb(v, &ov_sec)) has_sec = true;
      else if (strcmp(k, "text_color") == 0 && parse_hex_rgb(v, &ov_text)) has_text = true;
      else if (strcmp(k, "muted_color") == 0 && parse_hex_rgb(v, &ov_muted)) has_muted = true;
    }
  }
  fclose(fp);
  if (has_pal_preset && strcasecmp(pal_preset, "custom") != 0) {
    apply_palette_preset(c, pal_preset);
  }
  if (has_void) c->void_bg = ov_void;
  if (has_surf) c->surface_bg = ov_surf;
  if (has_panel) c->panel_bg = ov_panel;
  if (has_border) c->border_col = ov_border;
  if (has_acc) c->accent = ov_acc;
  if (has_sec) c->sec = ov_sec;
  if (has_text) c->text = ov_text;
  if (has_muted) c->muted = ov_muted;
  if (!c->has_border_a) c->border_a = c->accent;
  if (!c->has_border_b) c->border_b = c->sec;
}

static bool is_owned_ipc_socket(const char *path) {
  if (!path || !path[0]) return false;
  struct stat st;
  if (lstat(path, &st) != 0) return false;
  return S_ISSOCK(st.st_mode) && st.st_uid == getuid();
}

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

/* probe a candidate socket with a real connect() to skip stale leftovers */
static bool ipc_socket_live(const char *path) {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof(addr.sun_path)) { close(fd); return false; }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
  bool ok = (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
  close(fd);
  return ok;
}

static bool find_ipc_socket(char *out, size_t cap) {
  const char *env = getenv("MODERNWM_IPC_SOCK");
  if (env && env[0] && is_owned_ipc_socket(env) && ipc_socket_live(env)) {
    safe_copy(out, cap, env);
    return true;
  }
  const char *rt = getenv("XDG_RUNTIME_DIR");
  if (!rt || !rt[0]) return false; /* no /tmp fallback */
  DIR *d = opendir(rt);
  if (!d) return false;
  struct dirent *ent;
  bool found = false;
  while ((ent = readdir(d)) != NULL) {
    if (strncmp(ent->d_name, "modernwm-ipc-", 13) == 0 &&
        strstr(ent->d_name, ".sock")) {
      size_t rlen = strlen(rt);
      size_t nlen = strlen(ent->d_name);
      if (rlen + 1 + nlen < cap) {
        char cand[512];
        if (rlen + 1 + nlen < sizeof(cand)) {
          memcpy(cand, rt, rlen);
          cand[rlen] = '/';
          memcpy(cand + rlen + 1, ent->d_name, nlen + 1);
          if (is_owned_ipc_socket(cand) && ipc_socket_live(cand)) {
            safe_copy(out, cap, cand);
            found = true;
            break;
          }
        }
      }
    }
  }
  closedir(d);
  return found;
}

/* Nonblocking IPC read with a total deadline; dynamically sized accumulation. */
static bool ipc_request(const char *cmd, char *reply, size_t cap) {
  if (reply && cap > 0) reply[0] = '\0';
  char sock[512];
  if (!find_ipc_socket(sock, sizeof(sock))) return false;
  char token[33];
  if (!ipc_load_token(sock, token, sizeof(token))) return false;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return false;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(sock) >= sizeof(addr.sun_path)) { close(fd); return false; }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 && errno != EINPROGRESS) {
    close(fd);
    return false;
  }
  struct timespec deadline;
  clock_gettime(CLOCK_MONOTONIC, &deadline);
  deadline.tv_nsec += 300000000L;
  if (deadline.tv_nsec >= 1000000000L) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000L; }

  /* wait for connect completion + send */
  {
    struct pollfd pf = {.fd = fd, .events = POLLOUT, .revents = 0};
    if (poll(&pf, 1, 300) <= 0) { close(fd); return false; }
  }
  char req[256];
  int rlen = snprintf(req, sizeof(req), "MWM1 %s %s\n", token, cmd);
  if (rlen <= 0 || (size_t)rlen >= sizeof(req)) { close(fd); return false; }
  ssize_t wn = send(fd, req, (size_t)rlen, MSG_NOSIGNAL);
  if (wn < 0 && errno != EAGAIN) { close(fd); return false; }

  /* dynamic accumulation, capped at the caller's reply buffer (or a small
   * bounded drain for fire-and-forget commands): a flooding peer must not
   * grow this without bound inside the deadline window. */
  const size_t acc_limit = (reply && cap > 0) ? cap : 8192;
  char *acc = NULL;
  size_t off = 0, acc_cap = 0;
  bool done = false;
  while (!done) {
    struct timespec now_ts;
    clock_gettime(CLOCK_MONOTONIC, &now_ts);
    long rem_ms = (deadline.tv_sec - now_ts.tv_sec) * 1000L +
                  (deadline.tv_nsec - now_ts.tv_nsec) / 1000000L;
    if (rem_ms < 0) rem_ms = 0;
    struct pollfd pf = {.fd = fd, .events = POLLIN, .revents = 0};
    int pr = poll(&pf, 1, (int)rem_ms);
    if (pr <= 0) break; /* timeout / error */
    char chunk[4096];
    ssize_t rn;
    do { rn = recv(fd, chunk, sizeof(chunk), 0); } while (rn < 0 && errno == EINTR);
    if (rn == 0) break; /* EOF */
    if (rn < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK) continue; break; }
    size_t room = (off + 1 < acc_limit) ? (acc_limit - 1 - off) : 0;
    if (room == 0) break; /* reply buffer full: truncate as the copy-out below did */
    size_t take = (size_t)rn < room ? (size_t)rn : room;
    if (off + take + 1 > acc_cap) {
      size_t ncap = (acc_cap ? acc_cap * 2 : 8192);
      if (ncap > acc_limit) ncap = acc_limit;
      while (ncap < off + take + 1) {
        size_t grown = ncap * 2;
        if (grown < ncap || grown > acc_limit) { ncap = acc_limit; break; }
        ncap = grown;
      }
      char *na = realloc(acc, ncap);
      if (!na) { free(acc); acc = NULL; off = 0; break; }
      acc = na; acc_cap = ncap;
    }
    memcpy(acc + off, chunk, take);
    off += take;
    if (take < (size_t)rn) break; /* truncated at acc_limit */
    if (pf.revents & (POLLHUP | POLLERR)) { /* drain then EOF */ }
    if (rem_ms <= 0) break;
  }
  close(fd);
  if (acc) {
    acc[off] = '\0';
    if (reply && cap > 0) {
      size_t n = off < cap - 1 ? off : cap - 1;
      memcpy(reply, acc, n);
      reply[n] = '\0';
    }
    free(acc);
  }
  (void)done;
  return true;
}

/* return pointer past a JSON string (opening quote at s), honoring backslash escapes */
static const char *json_str_end(const char *s) {
  if (!s || *s != '"') return s;
  for (const char *p = s + 1; *p; p++) {
    if (*p == '\\') { if (p[1]) p++; continue; }
    if (*p == '"') return p + 1;
  }
  return s + strlen(s);
}

/* return pointer past matching '}' for object starting at s ('{'), string+brace aware */
static const char *json_obj_end(const char *s) {
  if (!s || *s != '{') return NULL;
  int depth = 0;
  for (const char *p = s; *p; p++) {
    if (*p == '"') { p = json_str_end(p); if (!*p) return NULL; p--; continue; }
    if (*p == '{') depth++;
    else if (*p == '}') { depth--; if (depth == 0) return p + 1; }
  }
  return NULL;
}

/* unescape a JSON string body (between quotes) into dst */
static void json_unescape(const char *start, const char *end, char *dst, size_t cap) {
  size_t o = 0;
  for (const char *p = start; p < end && o + 1 < cap; p++) {
    char c = *p;
    if (c == '\\' && p + 1 < end) {
      p++;
      switch (*p) {
        case 'n': c = '\n'; break;
        case 't': c = '\t'; break;
        case 'r': c = '\r'; break;
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        case 'u': /* skip 4 hex digits; emit replacement */ p += (end - p >= 5) ? 4 : (end - p - 1); c = '?'; break;
        default: c = *p; break;
      }
    }
    dst[o++] = c;
  }
  dst[o] = '\0';
}

/* find "key" at top level of object chunk and return value start; sets kend */
static const char *json_find_key(const char *obj, size_t len, const char *key, const char **vend) {
  size_t klen = strlen(key);
  int depth = 0;
  for (size_t i = 0; i < len; i++) {
    char c = obj[i];
    if (c == '"') {
      const char *str_end = json_str_end(obj + i);
      size_t adv = (size_t)(str_end - (obj + i));
      if (adv == 0) adv = 1;
      /* string token: check if it's a key at depth 1 followed by ':' */
      if (depth == 1) {
        size_t slen = (str_end > obj + i + 1) ? (size_t)(str_end - (obj + i) - 2) : 0;
        const char *content = obj + i + 1;
        if (slen == klen && strncmp(content, key, klen) == 0) {
          const char *q = str_end;
          while (q < obj + len && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) q++;
          if (q < obj + len && *q == ':') {
            q++;
            while (q < obj + len && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) q++;
            if (vend) *vend = obj + len;
            return q;
          }
        }
      }
      i += adv - 1;
      continue;
    }
    if (c == '{') depth++;
    else if (c == '}') depth--;
  }
  return NULL;
}

static void parse_ipc_workspaces(MbarApp *app, const char *json) {
  if (!json || !json[0]) return;
  MbarWorkspace parsed[MBAR_MAX_WORKSPACES];
  int cnt = 0;
  const char *p = json;
  const char *end = json + strlen(json);
  /* server wraps the list in {"workspaces":[...]}; scan inside the array */
  if (*p == '{') {
    const char *wv = json_find_key(p, (size_t)(end - p), "workspaces", NULL);
    if (wv && *wv == '[') p = wv + 1;
  }
  while (cnt < MBAR_MAX_WORKSPACES && p < end) {
    /* find next object start that contains "index" */
    const char *obj_start = NULL;
    for (const char *q = p; q < end; q++) {
      if (*q == '"') { q = json_str_end(q); if (q >= end) break; q--; continue; }
      if (*q == '{') { obj_start = q; break; }
    }
    if (!obj_start) break;
    const char *obj_end = json_obj_end(obj_start);
    if (!obj_end) break;
    size_t olen = (size_t)(obj_end - obj_start);

    const char *kend = NULL;
    const char *v = json_find_key(obj_start, olen, "index", &kend);
    const char *nkey = json_find_key(obj_start, olen, "name", NULL);
    if (!v || !nkey) { p = obj_end; continue; }

    /* Bounded IPC index parse: reject ERANGE/out-of-range instead of an
     * unchecked long->int cast; fall back to the positional index. */
    errno = 0;
    char *eptr = NULL;
    long idx_long = strtol(v, &eptr, 10);
    int idx = (eptr != v && errno != ERANGE &&
               idx_long >= 0 && idx_long < MBAR_MAX_WORKSPACES) ? (int)idx_long : cnt;
    memset(&parsed[cnt], 0, sizeof(parsed[cnt]));
    parsed[cnt].index = idx;
    /* name must be a string */
    if (*nkey == '"') {
      const char *ns = nkey + 1;
      const char *ne = json_str_end(nkey) - 1; /* before closing quote */
      if (ne >= ns) json_unescape(ns, ne, parsed[cnt].name, sizeof(parsed[cnt].name));
    }
    const char *akey = json_find_key(obj_start, olen, "active", NULL);
    parsed[cnt].active = (akey && strncmp(akey, "true", 4) == 0);
    const char *skey = json_find_key(obj_start, olen, "sandbox_mode", NULL);
    if (skey && *skey == '"') {
      const char *ss = skey + 1;
      const char *se = json_str_end(skey);
      size_t slen = (se > ss + 1) ? (size_t)(se - ss - 1) : 0;
      parsed[cnt].sandboxed = !(slen == 3 && strncmp(ss, "off", 3) == 0);
      parsed[cnt].sandbox_persistent = (slen == 10 && strncmp(ss, "persistent", 10) == 0);
    } else {
      parsed[cnt].sandboxed = false;
      parsed[cnt].sandbox_persistent = false;
    }
    cnt++;
    p = obj_end;
  }
  if (cnt > 0) {
    memcpy(app->workspaces, parsed, (size_t)cnt * sizeof(parsed[0]));
    app->workspace_count = cnt;
  }
}

static void poll_ipc_state(MbarApp *app) {
  char buf[8192];
  if (ipc_request("get_workspaces", buf, sizeof(buf))) {
    parse_ipc_workspaces(app, buf);
  }
  if (ipc_request("get_config", buf, sizeof(buf))) {
    const char *lk = strstr(buf, "\"tiling_layout\":\"");
    if (lk) {
      lk += 17;
    } else {
      lk = strstr(buf, "\"layout\":\"");
      if (lk) lk += 10;
    }
    if (lk) {
      const char *le = strchr(lk, '"');
      if (le && le > lk) {
        char lay[32];
        size_t len = (size_t)(le - lk);
        if (len >= sizeof(lay)) len = sizeof(lay) - 1;
        memcpy(lay, lk, len);
        lay[len] = '\0';
        if (strcasecmp(lay, "fibonacci") == 0) safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "FIBO");
        else if (strcasecmp(lay, "master") == 0) safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "MAST");
        else if (strcasecmp(lay, "centered-master") == 0) safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "CMST");
        else if (strcasecmp(lay, "columns") == 0) safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "COLS");
        else if (strcasecmp(lay, "monocle") == 0) safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "MONO");
        else if (strcasecmp(lay, "float") == 0) safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "FLOAT");
        else safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "DWIN");
      }
    }
  }
  if (!app->metrics.layout_label[0]) {
    safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "DWIN");
  }
}

/* ---- async wpctl job (nonblocking, reaped in main loop) ---- */
static int g_wp_pid = -1;
static int g_wp_fd = -1;
static char g_wp_buf[128];
static size_t g_wp_off = 0;
static struct timespec g_wp_deadline;
static MbarMetrics *g_wp_target = NULL;

static void wp_reap(void) {
  if (g_wp_pid > 0) {
    int st = 0; pid_t r;
    /* don't block; kill if still running, then reap with EINTR retry */
    pid_t w = waitpid(g_wp_pid, &st, WNOHANG);
    if (w == 0) {
      kill(g_wp_pid, SIGKILL);
      do { r = waitpid(g_wp_pid, &st, 0); } while (r < 0 && errno == EINTR);
    } else if (w < 0 && errno == EINTR) {
      do { r = waitpid(g_wp_pid, &st, 0); } while (r < 0 && errno == EINTR);
    }
  }
  g_wp_pid = -1;
}

static void wp_finalize(void) {
  if (g_wp_fd >= 0) { close(g_wp_fd); g_wp_fd = -1; }
  wp_reap();
  g_wp_buf[g_wp_off < sizeof(g_wp_buf) ? g_wp_off : sizeof(g_wp_buf) - 1] = '\0';
  double vol_f = 0.0;
  if (g_wp_target && sscanf(g_wp_buf, "Volume: %lf", &vol_f) == 1) {
    g_wp_target->has_vol = true;
    g_wp_target->vol_pct = (int)llround(vol_f * 100.0);
    g_wp_target->vol_muted = (strstr(g_wp_buf, "MUTED") != NULL);
  }
  g_wp_off = 0;
  g_wp_target = NULL;
}

static void wp_kick(MbarMetrics *m, bool show_volume) {
  if (!show_volume || g_wp_pid > 0) return;
  int pfd[2];
  if (pipe2(pfd, O_CLOEXEC | O_NONBLOCK) != 0) return;
  pid_t pid = fork();
  if (pid == 0) {
    close(pfd[0]);
    int dn = open("/dev/null", O_RDWR);
    if (dn >= 0) { dup2(dn, STDIN_FILENO); dup2(dn, STDERR_FILENO); if (dn > 2) close(dn); }
    dup2(pfd[1], STDOUT_FILENO);
    close(pfd[1]);
    char *const wargv[] = {"wpctl", "get-volume", "@DEFAULT_AUDIO_SINK@", NULL};
    execvp("wpctl", wargv);
    _exit(127);
  }
  if (pid < 0) { close(pfd[0]); close(pfd[1]); return; }
  close(pfd[1]);
  g_wp_pid = pid; g_wp_fd = pfd[0]; g_wp_off = 0; g_wp_buf[0] = '\0'; g_wp_target = m;
  clock_gettime(CLOCK_MONOTONIC, &g_wp_deadline);
  g_wp_deadline.tv_nsec += 200000000L;
  if (g_wp_deadline.tv_nsec >= 1000000000L) { g_wp_deadline.tv_sec++; g_wp_deadline.tv_nsec -= 1000000000L; }
}

/* returns true if volume state changed; called from main poll loop */
static bool wp_collect(short revents) {
  if (g_wp_fd < 0) return false;
  bool eof = false;
  if (revents & (POLLIN | POLLHUP | POLLERR)) {
    for (;;) {
      char tmp[64];
      ssize_t rn = read(g_wp_fd, tmp, sizeof(tmp));
      if (rn > 0) {
        size_t room = sizeof(g_wp_buf) - 1 - g_wp_off;
        size_t cp = (size_t)rn < room ? (size_t)rn : room;
        memcpy(g_wp_buf + g_wp_off, tmp, cp); g_wp_off += cp;
        if (g_wp_off >= sizeof(g_wp_buf) - 1) break;
        continue;
      }
      if (rn < 0 && errno == EINTR) continue;
      if (rn == 0) eof = true; /* child closed pipe */
      break; /* EAGAIN / EOF / error */
    }
  }
  bool hup = (revents & (POLLHUP | POLLERR)) != 0;
  struct timespec now_ts;
  clock_gettime(CLOCK_MONOTONIC, &now_ts);
  bool expired = (now_ts.tv_sec > g_wp_deadline.tv_sec) ||
                 (now_ts.tv_sec == g_wp_deadline.tv_sec && now_ts.tv_nsec >= g_wp_deadline.tv_nsec);
  if (hup || eof || expired) { wp_finalize(); return true; }
  return false;
}

static void poll_metrics(MbarMetrics *m, const MbarConfig *cfg) {
  time_t now = time(NULL);
  struct tm tm_now;
  localtime_r(&now, &tm_now);
  strftime(m->clock_str, sizeof(m->clock_str), "%a %b %d · %H:%M", &tm_now);

  /* CPU */
  if (cfg->show_cpu_mem) {
    FILE *fp = fopen("/proc/stat", "r");
    if (fp) {
      unsigned long long u = 0, n = 0, s = 0, id = 0, io = 0, irq = 0, sirq = 0, st = 0;
      if (fscanf(fp, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                 &u, &n, &s, &id, &io, &irq, &sirq, &st) >= 4) {
        uint64_t idle = id + io;
        uint64_t total = u + n + s + idle + irq + sirq + st;
        if (m->prev_cpu_total > 0 && total > m->prev_cpu_total) {
          uint64_t dt = total - m->prev_cpu_total;
          uint64_t di = idle - m->prev_cpu_idle;
          if (di > dt) di = dt;                 /* clamp counter jitter underflow */
          int pct = (int)(((dt - di) * 100) / dt);
          if (pct < 0) pct = 0; else if (pct > 100) pct = 100; /* clamp 0..100 */
          m->cpu_pct = pct;
        }
        m->prev_cpu_total = total;
        m->prev_cpu_idle = idle;
      }
      fclose(fp);
    }

    /* RAM */
    fp = fopen("/proc/meminfo", "r");
    if (fp) {
      unsigned long long tot_kb = 0, avail_kb = 0;
      char line[128];
      while (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "MemTotal: %llu kB", &tot_kb) == 1) continue;
        if (sscanf(line, "MemAvailable: %llu kB", &avail_kb) == 1) continue;
      }
      fclose(fp);
      if (tot_kb > 0) {
        m->mem_total_gb = tot_kb / (1024.0 * 1024.0);
        m->mem_used_gb = (tot_kb > avail_kb ? tot_kb - avail_kb : 0) / (1024.0 * 1024.0);
      }
    }
  }

  /* GPU busy percent via DRM sysfs (skip suspended dGPUs to avoid waking them) */
  m->has_gpu = false;
  if (cfg->show_gpu) {
    for (int card = 0; card < 4; card++) {
      char p[128];
      snprintf(p, sizeof(p), "/sys/class/drm/card%d/device/power/runtime_status", card);
      FILE *rfp = fopen(p, "r");
      if (rfp) {
        char st[32] = "";
        bool susp = (fgets(st, sizeof(st), rfp) && strncmp(st, "suspended", 9) == 0);
        fclose(rfp);
        if (susp) continue;
      }
      snprintf(p, sizeof(p), "/sys/class/drm/card%d/device/gpu_busy_percent", card);
      FILE *fp = fopen(p, "r");
      if (fp) {
        int pct = 0;
        bool got = (fscanf(fp, "%d", &pct) == 1);
        fclose(fp);
        if (got) {           /* only stop scanning if we actually read a value */
          m->has_gpu = true;
          m->gpu_pct = pct;
          break;
        }
      }
    }
  }

  /* Battery */
  m->has_battery = false;
  FILE *fp = NULL;
  if (cfg->show_battery) {
    DIR *ps = opendir("/sys/class/power_supply");
    if (ps) {
      struct dirent *ent;
      while ((ent = readdir(ps)) != NULL) {
        if (strncmp(ent->d_name, "BAT", 3) != 0) continue;
        char p[512];
        snprintf(p, sizeof(p), "/sys/class/power_supply/%s/capacity", ent->d_name);
        fp = fopen(p, "r");
        if (fp) {
          if (fscanf(fp, "%d", &m->bat_pct) == 1) m->has_battery = true;
          fclose(fp);
        }
        snprintf(p, sizeof(p), "/sys/class/power_supply/%s/status", ent->d_name);
        fp = fopen(p, "r");
        if (fp) {
          char st[32] = "";
          if (fgets(st, sizeof(st), fp)) {
            m->bat_charging = (strncasecmp(st, "Charging", 8) == 0);
          }
          fclose(fp);
        }
        break;
      }
      closedir(ps);
    }
  }

  /* Network (WiFi / Ethernet) */
  m->net_up = false;
  m->net_is_wifi = false;
  safe_copy(m->net_label, sizeof(m->net_label), "OFF");
  if (cfg->show_network) {
    DIR *nd = opendir("/sys/class/net");
    if (nd) {
      struct dirent *ent;
      while ((ent = readdir(nd)) != NULL) {
        if (ent->d_name[0] == '.' || strcmp(ent->d_name, "lo") == 0) continue;
        char p[512];
        snprintf(p, sizeof(p), "/sys/class/net/%s/operstate", ent->d_name);
        fp = fopen(p, "r");
        if (fp) {
          char st[32] = "";
          if (fgets(st, sizeof(st), fp) && strncasecmp(st, "up", 2) == 0) {
            m->net_up = true;
            safe_copy(m->net_label, sizeof(m->net_label), ent->d_name);
            char wp[512];
            snprintf(wp, sizeof(wp), "/sys/class/net/%s/wireless", ent->d_name);
            m->net_is_wifi = (access(wp, F_OK) == 0 || strncmp(ent->d_name, "wl", 2) == 0);
            fclose(fp);
            break;
          }
          fclose(fp);
        }
      }
      closedir(nd);
    }
  }

  /* Bluetooth via /sys/class/bluetooth & /sys/class/rfkill */
  m->bt_present = false;
  m->bt_powered = false;
  if (cfg->show_bluetooth) {
    DIR *bd = opendir("/sys/class/bluetooth");
    if (bd) {
      struct dirent *ent;
      while ((ent = readdir(bd)) != NULL) {
        if (strncmp(ent->d_name, "hci", 3) == 0) {
          m->bt_present = true;
          m->bt_powered = true;
          break;
        }
      }
      closedir(bd);
    }
    if (m->bt_present) {
      DIR *rd = opendir("/sys/class/rfkill");
      if (rd) {
        struct dirent *ent;
        while ((ent = readdir(rd)) != NULL) {
          if (strncmp(ent->d_name, "rfkill", 6) != 0) continue;
          char tp[320], tbuf[32] = "";
          snprintf(tp, sizeof(tp), "/sys/class/rfkill/%s/type", ent->d_name);
          FILE *tfp = fopen(tp, "r");
          if (!tfp) continue;
          bool is_bt = (fgets(tbuf, sizeof(tbuf), tfp) && strncmp(tbuf, "bluetooth", 9) == 0);
          fclose(tfp);
          if (is_bt) {
            int soft = 0, hard = 0;
            snprintf(tp, sizeof(tp), "/sys/class/rfkill/%s/soft", ent->d_name);
            FILE *sfp = fopen(tp, "r");
            if (sfp) { if (fscanf(sfp, "%d", &soft) != 1) soft = 0; fclose(sfp); }
            snprintf(tp, sizeof(tp), "/sys/class/rfkill/%s/hard", ent->d_name);
            FILE *hfp = fopen(tp, "r");
            if (hfp) { if (fscanf(hfp, "%d", &hard) != 1) hard = 0; fclose(hfp); }
            m->bt_powered = (soft == 0 && hard == 0);
            break;
          }
        }
        closedir(rd);
      }
    }
  }

  /* PipeWire / WirePlumber Volume: async wpctl via main poll loop (no /bin/sh) */
  if (cfg->show_volume) {
    wp_kick(m, true);
  }

  /* Backlight brightness via sysfs */
  m->has_brightness = false;
  if (cfg->show_brightness) {
    MwmBacklightInfo bl;
    if (mwm_backlight_probe(NULL, &bl) == MWM_OK) {
      m->has_brightness = true;
      m->bright_pct = bl.percent;
    }
  }

  /* MPRIS2 active media track via sd-bus */
  m->has_media = false;
  m->media_playing = false;
  m->media_title[0] = '\0';
  if (cfg->show_media) {
    bool playing = false;
    char title[64] = "";
    if (mwm_mpris_get_status(title, sizeof(title), &playing) == MWM_OK && title[0]) {
      m->has_media = true;
      m->media_playing = playing;
      safe_copy(m->media_title, sizeof(m->media_title), title);
    }
  }
}

static bool has_executable(const char *cmd) {
  if (!cmd || !cmd[0]) return false;
  if (strchr(cmd, '/')) return access(cmd, X_OK) == 0;
  const char *path = getenv("PATH");
  if (!path || !path[0]) path = "/usr/local/bin:/usr/bin:/bin";
  char copy[1024];
  safe_copy(copy, sizeof(copy), path);
  char *save = NULL;
  for (char *dir = strtok_r(copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
    char cand[512];
    int n = snprintf(cand, sizeof(cand), "%s/%s", dir, cmd);
    if (n > 0 && (size_t)n < sizeof(cand) && access(cand, X_OK) == 0) return true;
  }
  return false;
}

static const char *detect_terminal(void) {
  const char *env = getenv("TERMINAL");
  if (env && env[0] && has_executable(env)) return env;
  static const char *const terms[] = {"foot", "kitty", "alacritty", "wezterm", "xterm", NULL};
  for (int i = 0; terms[i]; i++) {
    if (has_executable(terms[i])) return terms[i];
  }
  return "foot";
}

static void spawn_argv(char *const argv[]) {
  if (!argv || !argv[0]) return;
  pid_t p = fork();
  if (p == 0) {
    setsid();
    pid_t p2 = fork();
    if (p2 > 0) _exit(0);
    int dn = open("/dev/null", O_RDWR);
    if (dn >= 0) {
      dup2(dn, STDIN_FILENO);
      dup2(dn, STDOUT_FILENO);
      dup2(dn, STDERR_FILENO);
      if (dn > 2) close(dn);
    }
    execvp(argv[0], argv);
    _exit(127);
  }
  if (p > 0) {
    int st = 0;
    pid_t r;
    do { r = waitpid(p, &st, 0); } while (r < 0 && errno == EINTR);
    (void)r;
  }
}

static void spawn_in_terminal(char *const inner_argv[]) {
  const char *term = detect_terminal();
  char *argv[16];
  int idx = 0;
  argv[idx++] = (char *)term;
  if (strcmp(term, "wezterm") == 0) {
    argv[idx++] = "start";
    argv[idx++] = "--";
  } else if (strcmp(term, "gnome-terminal") == 0 || strcmp(term, "kgx") == 0 ||
             strcmp(term, "ptyxis") == 0) {
    argv[idx++] = "--"; /* these terminals require -- before the command */
  } else {
    argv[idx++] = "-e";
  }
  for (int i = 0; inner_argv[i] && idx < 15; i++) {
    argv[idx++] = inner_argv[i];
  }
  argv[idx] = NULL;
  spawn_argv(argv);
}

static void rounded_rect_path(cairo_t *cr, double x, double y, double w, double h, double r) {
  if (r <= 0.5) {
    cairo_rectangle(cr, x, y, w, h);
    return;
  }
  double max_r = fmin(w, h) * 0.5;
  if (r > max_r) r = max_r;
  double deg = M_PI / 180.0;
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -90 * deg, 0 * deg);
  cairo_arc(cr, x + w - r, y + h - r, r, 0 * deg, 90 * deg);
  cairo_arc(cr, x + r, y + h - r, r, 90 * deg, 180 * deg);
  cairo_arc(cr, x + r, y + r, r, 180 * deg, 270 * deg);
  cairo_close_path(cr);
}

static void rgb_to_hsl(MbarRgb c, double *oh, double *os, double *ol) {
  double r = fmax(0.0, fmin(1.0, c.r));
  double g = fmax(0.0, fmin(1.0, c.g));
  double b = fmax(0.0, fmin(1.0, c.b));
  double mx = fmax(r, fmax(g, b));
  double mn = fmin(r, fmin(g, b));
  double l = (mx + mn) * 0.5;
  double h = 0.0, s = 0.0;
  if (mx != mn) {
    double d = mx - mn;
    s = l > 0.5 ? d / (2.0 - mx - mn) : d / (mx + mn);
    if (mx == r) h = (g - b) / d + (g < b ? 6.0 : 0.0);
    else if (mx == g) h = (b - r) / d + 2.0;
    else h = (r - g) / d + 4.0;
    h /= 6.0;
  }
  *oh = h; *os = s; *ol = l;
}

static double hsl_hue2rgb(double p, double q, double t) {
  if (t < 0.0) t += 1.0;
  if (t > 1.0) t -= 1.0;
  if (t < 1.0 / 6.0) return p + (q - p) * 6.0 * t;
  if (t < 0.5) return q;
  if (t < 2.0 / 3.0) return p + (q - p) * (2.0 / 3.0 - t) * 6.0;
  return p;
}

static MbarRgb mix_rgb_smooth(MbarRgb ca, MbarRgb cb, double t) {
  if (t <= 0.0) return ca;
  if (t >= 1.0) return cb;
  double ha, sa, la, hb, sb, lb;
  rgb_to_hsl(ca, &ha, &sa, &la);
  rgb_to_hsl(cb, &hb, &sb, &lb);
  if (sa < 0.03) ha = hb;
  if (sb < 0.03) hb = ha;
  double dh = hb - ha;
  if (dh > 0.5) dh -= 1.0;
  if (dh < -0.5) dh += 1.0;
  double h = ha + dh * t;
  if (h < 0.0) h += 1.0;
  if (h > 1.0) h -= 1.0;
  double s = sa + (sb - sa) * t;
  double l = la + (lb - la) * t;
  double r, g, b;
  if (s <= 0.0001) {
    r = g = b = l;
  } else {
    double q = l < 0.5 ? l * (1.0 + s) : l + s - l * s;
    double p = 2.0 * l - q;
    r = hsl_hue2rgb(p, q, h + 1.0 / 3.0);
    g = hsl_hue2rgb(p, q, h);
    b = hsl_hue2rgb(p, q, h - 1.0 / 3.0);
  }
  return (MbarRgb){r, g, b};
}

static void draw_styled_box(cairo_t *cr, const MbarConfig *cfg,
                            double x, double y, double w, double h, double r,
                            MbarRgb fill, double fill_alpha,
                            MbarRgb ca, MbarRgb cb, double border_alpha, double bw) {
  rounded_rect_path(cr, x, y, w, h, r);
  cairo_set_source_rgba(cr, fill.r, fill.g, fill.b, fill_alpha);
  cairo_fill_preserve(cr);

  if (bw > 0.0 && border_alpha > 0.001) {
    double ang_rad = (double)cfg->border_angle * (3.14159265358979323846 / 180.0);
    double dx = cos(ang_rad), dy = sin(ang_rad);
    double cx = x + w * 0.5, cy = y + h * 0.5;
    double span = 0.5 * (fabs(dx) * w + fabs(dy) * h);
    if (span < 1.0) span = 1.0;
    double gx0 = cx - dx * span, gy0 = cy - dy * span;
    double gx1 = cx + dx * span, gy1 = cy + dy * span;

    if (strcasecmp(cfg->border_style, "solid") == 0) {
      cairo_set_source_rgba(cr, ca.r, ca.g, ca.b, border_alpha);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
    } else if (strcasecmp(cfg->border_style, "double-frame") == 0) {
      cairo_set_source_rgba(cr, ca.r, ca.g, ca.b, border_alpha);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      double off = bw + 1.5;
      if (w - off * 2.0 > 6.0 && h - off * 2.0 > 6.0) {
        rounded_rect_path(cr, x + off, y + off, w - off * 2.0, h - off * 2.0, fmax(0.0, r - off));
        cairo_set_source_rgba(cr, cb.r, cb.g, cb.b, border_alpha * 0.85);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
      }
    } else if (strcasecmp(cfg->border_style, "chromatic-ring") == 0) {
      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(pat, 0.00, 1.00, 0.16, 0.33, border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 0.20, 1.00, 0.72, 0.00, border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 0.40, 0.22, 0.90, 0.30, border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 0.60, 0.00, 0.83, 1.00, border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 0.80, 0.36, 0.42, 1.00, border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 1.00, 0.85, 0.27, 0.94, border_alpha);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else if (strcasecmp(cfg->border_style, "chromatic-gradient") == 0) {
      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      MbarRgb mid = mix_rgb_smooth(ca, cb, 0.5);
      cairo_pattern_add_color_stop_rgba(pat, 0.0, ca.r, ca.g, ca.b, border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 0.5, fmin(1.0, mid.r * 1.15), fmin(1.0, mid.g * 1.15), fmin(1.0, mid.b * 1.15), border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 1.0, cb.r, cb.g, cb.b, border_alpha);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else if (strcasecmp(cfg->border_style, "neon-glow") == 0) {
      cairo_pattern_t *halo = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(halo, 0.0, ca.r, ca.g, ca.b, border_alpha * 0.35);
      cairo_pattern_add_color_stop_rgba(halo, 1.0, cb.r, cb.g, cb.b, border_alpha * 0.35);
      cairo_set_source(cr, halo);
      cairo_set_line_width(cr, bw + 2.4);
      cairo_stroke_preserve(cr);
      cairo_pattern_destroy(halo);

      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(pat, 0.0, fmin(1.0, ca.r + 0.18), fmin(1.0, ca.g + 0.18), fmin(1.0, ca.b + 0.18), border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 1.0, fmin(1.0, cb.r + 0.18), fmin(1.0, cb.g + 0.18), fmin(1.0, cb.b + 0.18), border_alpha);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else if (strcasecmp(cfg->border_style, "dual-split") == 0) {
      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(pat, 0.0, ca.r, ca.g, ca.b, border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 0.49, ca.r, ca.g, ca.b, border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 0.51, cb.r, cb.g, cb.b, border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 1.0, cb.r, cb.g, cb.b, border_alpha);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else if (strcasecmp(cfg->border_style, "bevel") == 0) {
      cairo_pattern_t *pat = cairo_pattern_create_linear(x, y, x + w, y + h);
      cairo_pattern_add_color_stop_rgba(pat, 0.0, fmin(1.0, ca.r + 0.30), fmin(1.0, ca.g + 0.30), fmin(1.0, ca.b + 0.30), border_alpha);
      cairo_pattern_add_color_stop_rgba(pat, 1.0, cb.r * 0.48, cb.g * 0.48, cb.b * 0.48, border_alpha);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else {
      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      const int stops = 4;
      for (int i = 0; i <= stops; i++) {
        double t = (double)i / (double)stops;
        MbarRgb m = mix_rgb_smooth(ca, cb, t);
        cairo_pattern_add_color_stop_rgba(pat, t, m.r, m.g, m.b, border_alpha);
      }
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    }
  } else {
    cairo_new_path(cr);
  }
}

/* cached font descriptions (reused across pills/frames) */
static PangoFontDescription *g_font_reg = NULL;
static PangoFontDescription *g_font_bold = NULL;
static PangoFontDescription *font_desc(bool bold) {
  if (bold) {
    if (!g_font_bold) g_font_bold = pango_font_description_from_string("JetBrains Mono, Monospace Bold 9");
    return g_font_bold;
  }
  if (!g_font_reg) g_font_reg = pango_font_description_from_string("JetBrains Mono, Monospace 9");
  return g_font_reg;
}

/* true if name is exactly the decimal index string (no atoi prefix matching) */
static bool ws_name_is_plain_index(const char *name, int index) {
  char buf[16];
  int n = snprintf(buf, sizeof(buf), "%d", index);
  return n > 0 && (size_t)n < sizeof(buf) && strcmp(name, buf) == 0;
}

static int measure_pill_w(PangoLayout *layout, const char *txt, bool bold) {
  pango_layout_set_font_description(layout, font_desc(bold));
  pango_layout_set_text(layout, txt, -1);
  int tw = 0, th = 0;
  pango_layout_get_pixel_size(layout, &tw, &th);
  return tw + 16;
}

static void draw_shield_icon(cairo_t *cr, double cx, double cy, double sz, MbarRgb col) {
  double hw = sz * 0.42;
  double hh = sz * 0.50;
  cairo_save(cr);
  cairo_new_path(cr);
  cairo_move_to(cr, cx, cy - hh);
  cairo_line_to(cr, cx + hw, cy - hh * 0.55);
  cairo_line_to(cr, cx + hw, cy + hh * 0.12);
  cairo_curve_to(cr, cx + hw, cy + hh * 0.65, cx + hw * 0.35, cy + hh * 0.88, cx, cy + hh);
  cairo_curve_to(cr, cx - hw * 0.35, cy + hh * 0.88, cx - hw, cy + hh * 0.65, cx - hw, cy + hh * 0.12);
  cairo_line_to(cr, cx - hw, cy - hh * 0.55);
  cairo_close_path(cr);
  cairo_set_source_rgba(cr, col.r, col.g, col.b, 0.28);
  cairo_fill_preserve(cr);
  cairo_set_source_rgba(cr, col.r, col.g, col.b, 0.96);
  cairo_set_line_width(cr, 1.3);
  cairo_stroke(cr);
  cairo_restore(cr);
}

/* pixel-block glyph icons drawn inside pill icon slot (like shield) */
typedef enum {
  GLYPH_NONE = 0,
  GLYPH_MENU,
  GLYPH_APPS,
  GLYPH_CPU,
  GLYPH_GPU,
  GLYPH_WIFI,
  GLYPH_CLOCK,
  GLYPH_VOLUME,
} GlyphKind;

static void glyph_px(cairo_t *cr, double x, double y, double w, double h) {
  cairo_rectangle(cr, x, y, w, h);
  cairo_fill(cr);
}

static void draw_glyph_icon(cairo_t *cr, double cx, double cy, GlyphKind kind, MbarRgb col) {
  cairo_save(cr);
  cairo_set_source_rgba(cr, col.r, col.g, col.b, 0.95);
  cairo_set_line_width(cr, 1.4);
  switch (kind) {
    case GLYPH_MENU: /* 2x2 logo squares */
      glyph_px(cr, cx - 5, cy - 5, 4, 4); glyph_px(cr, cx + 1, cy - 5, 4, 4);
      glyph_px(cr, cx - 5, cy + 1, 4, 4); glyph_px(cr, cx + 1, cy + 1, 4, 4);
      break;
    case GLYPH_APPS: /* 3x2 launcher grid */
      for (int r = 0; r < 2; r++)
        for (int i = 0; i < 3; i++)
          glyph_px(cr, cx - 5.5 + i * 4, cy - 3.5 + r * 4, 3, 3);
      break;
    case GLYPH_CPU: { /* chip: outline, core, pins */
      cairo_rectangle(cr, cx - 3.5, cy - 3.5, 7, 7);
      cairo_stroke(cr);
      glyph_px(cr, cx - 1.5, cy - 1.5, 3, 3);
      for (int i = -1; i <= 1; i++) {
        glyph_px(cr, cx + i * 3 - 0.5, cy - 5.5, 1, 2);
        glyph_px(cr, cx + i * 3 - 0.5, cy + 3.5, 1, 2);
        glyph_px(cr, cx - 5.5, cy + i * 3 - 0.5, 2, 1);
        glyph_px(cr, cx + 3.5, cy + i * 3 - 0.5, 2, 1);
      }
      break; }
    case GLYPH_GPU: { /* card + fan */
      cairo_rectangle(cr, cx - 5.5, cy - 3, 11, 6);
      cairo_stroke(cr);
      glyph_px(cr, cx - 4.5, cy - 1, 3, 2);
      cairo_arc(cr, cx + 2.5, cy, 2.2, 0, 2 * M_PI);
      cairo_stroke(cr);
      break; }
    case GLYPH_WIFI: { /* dot + fan arcs */
      cairo_arc(cr, cx, cy + 3.5, 1.3, 0, 2 * M_PI);
      cairo_fill(cr);
      cairo_arc(cr, cx, cy + 3.5, 3.2, -2.35, -0.79);
      cairo_stroke(cr);
      cairo_arc(cr, cx, cy + 3.5, 5.2, -2.35, -0.79);
      cairo_stroke(cr);
      break; }
    case GLYPH_CLOCK: { /* face + hands */
      cairo_arc(cr, cx, cy, 5, 0, 2 * M_PI);
      cairo_stroke(cr);
      cairo_move_to(cr, cx, cy);
      cairo_line_to(cr, cx, cy - 3.2);
      cairo_move_to(cr, cx, cy);
      cairo_line_to(cr, cx + 2.4, cy + 1.2);
      cairo_stroke(cr);
      break; }
    case GLYPH_VOLUME: { /* speaker + waves */
      cairo_new_path(cr);
      cairo_move_to(cr, cx - 5, cy - 1.5);
      cairo_line_to(cr, cx - 2, cy - 1.5);
      cairo_line_to(cr, cx + 1, cy - 4);
      cairo_line_to(cr, cx + 1, cy + 4);
      cairo_line_to(cr, cx - 2, cy + 1.5);
      cairo_line_to(cr, cx - 5, cy + 1.5);
      cairo_close_path(cr);
      cairo_fill(cr);
      cairo_arc(cr, cx + 1, cy, 3, -0.9, 0.9);
      cairo_stroke(cr);
      cairo_arc(cr, cx + 1, cy, 5, -0.9, 0.9);
      cairo_stroke(cr);
      break; }
    default:
      break;
  }
  cairo_restore(cr);
}

static int draw_pill_icon(cairo_t *cr, PangoLayout *layout, const MbarConfig *cfg,
                          int x, int y, int h, double r, const char *txt,
                          bool with_shield, MbarRgb shield_col,
                          MbarRgb fill, double fill_alpha,
                          MbarRgb txt_col, MbarRgb ca, MbarRgb cb, double border_alpha, bool bold) {
  pango_layout_set_font_description(layout, font_desc(bold));
  pango_layout_set_text(layout, txt, -1);
  int tw = 0, th = 0;
  pango_layout_get_pixel_size(layout, &tw, &th);
  int icon_w = with_shield ? 14 : 0;
  int w = tw + 16 + icon_w;
  draw_styled_box(cr, cfg, x + 0.5, y + 0.5, w - 1, h - 1, r,
                  fill, fill_alpha, ca, cb, border_alpha, 1.0);
  if (with_shield) {
    draw_shield_icon(cr, x + 12.0, y + h * 0.5, 11.0, shield_col);
  }
  cairo_set_source_rgba(cr, txt_col.r, txt_col.g, txt_col.b, 0.98);
  cairo_move_to(cr, x + 8 + icon_w, y + (h - th) * 0.5);
  pango_cairo_show_layout(cr, layout);
  return w;
}

static int draw_pill(cairo_t *cr, PangoLayout *layout, const MbarConfig *cfg,
                     int x, int y, int h, double r, const char *txt,
                     MbarRgb fill, double fill_alpha,
                     MbarRgb txt_col, MbarRgb ca, MbarRgb cb, double border_alpha, bool bold) {
  return draw_pill_icon(cr, layout, cfg, x, y, h, r, txt, false, txt_col,
                        fill, fill_alpha, txt_col, ca, cb, border_alpha, bold);
}

#define GLYPH_SLOT_W 14

static int measure_pill_glyph_w(PangoLayout *layout, const char *txt, bool bold) {
  return measure_pill_w(layout, txt, bold) + GLYPH_SLOT_W;
}

static int draw_pill_glyph(cairo_t *cr, PangoLayout *layout, const MbarConfig *cfg,
                           int x, int y, int h, double r, const char *txt, GlyphKind glyph,
                           MbarRgb fill, double fill_alpha,
                           MbarRgb txt_col, MbarRgb ca, MbarRgb cb, double border_alpha, bool bold) {
  pango_layout_set_font_description(layout, font_desc(bold));
  pango_layout_set_text(layout, txt, -1);
  int tw = 0, th = 0;
  pango_layout_get_pixel_size(layout, &tw, &th);
  int w = tw + 16 + GLYPH_SLOT_W;
  draw_styled_box(cr, cfg, x + 0.5, y + 0.5, w - 1, h - 1, r,
                  fill, fill_alpha, ca, cb, border_alpha, 1.0);
  draw_glyph_icon(cr, x + 12.0, y + h * 0.5, glyph, txt_col);
  cairo_set_source_rgba(cr, txt_col.r, txt_col.g, txt_col.b, 0.98);
  cairo_move_to(cr, x + 8 + GLYPH_SLOT_W, y + (h - th) * 0.5);
  pango_cairo_show_layout(cr, layout);
  return w;
}

static void add_zone(MbarApp *app, int x, int y, int w, int h, MbarActionKind kind, int arg) {
  if (app->zone_count >= MBAR_MAX_ZONES) return;
  app->zones[app->zone_count++] = (MbarHitZone){x, y, w, h, kind, arg};
}

static int create_shm_file(size_t size) {
  int fd = -1;
#ifdef SYS_memfd_create
  fd = (int)syscall(SYS_memfd_create, "modernwm-mbar", 0x0001U);
#endif
  if (fd < 0) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || !dir[0]) dir = "/tmp";
    char tmpl[512];
    snprintf(tmpl, sizeof(tmpl), "%.460s/modernwm-mbar-XXXXXX", dir);
    fd = mkostemp(tmpl, O_CLOEXEC); /* atomic CLOEXEC */
    if (fd < 0) return -1;
    unlink(tmpl);
  }
  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static void buffer_release(void *data, struct wl_buffer *buf) {
  (void)data;
  wl_buffer_destroy(buf);
}

static const struct wl_buffer_listener g_buf_listener = {
    .release = buffer_release,
};

static void render_mbar(MbarApp *app) {
  if (!app->configured || !app->shm || app->width <= 0 || app->height <= 0) return;

  int w = app->width;
  int h = app->height;
  /* bound w/h against INT32_MAX/4 stride overflow + size_t overflow */
  if (w > INT32_MAX / 4 || h > INT32_MAX / 4) return;
  int stride = w * 4;
  if ((size_t)h > (size_t)-1 / (size_t)stride) return; /* size_t overflow */
  size_t size = (size_t)stride * (size_t)h;
  if (size == 0 || size > (size_t)INT32_MAX) return;   /* wl_shm int32 size */
  int fd = create_shm_file(size);
  if (fd < 0) return;
  uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    close(fd);
    return;
  }
  memset(data, 0, size);

  cairo_surface_t *cs = cairo_image_surface_create_for_data(data, CAIRO_FORMAT_ARGB32, w, h, stride);
  if (!cs || cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {
    if (cs) cairo_surface_destroy(cs);
    munmap(data, size); close(fd); return;
  }
  cairo_t *cr = cairo_create(cs);
  if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
    if (cr) cairo_destroy(cr);
    cairo_surface_destroy(cs); munmap(data, size); close(fd); return;
  }
  PangoLayout *layout = pango_cairo_create_layout(cr);
  if (!layout) {
    cairo_destroy(cr); cairo_surface_destroy(cs); munmap(data, size); close(fd); return;
  }

  const MbarConfig *c = &app->cfg;
  double bar_r = c->floating ? (c->rounding < 0 ? 0 : (c->rounding > 14 ? 14 : c->rounding)) : 0.0;
  double pill_r = c->floating ? (bar_r > 4 ? 5.0 : bar_r) : 3.0;
  double bw = c->border_size > 0 ? (c->border_size > 4 ? 4.0 : c->border_size) : 1.5;

  draw_styled_box(cr, c, 0.75, 0.75, w - 1.5, h - 1.5, bar_r,
                  c->surface_bg, 0.88, c->border_a, c->border_b, 1.0, bw);
  cairo_save(cr);
  rounded_rect_path(cr, 1.5, 1.5, w - 3.0, h - 3.0, fmax(0.0, bar_r - 1.0));
  cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.06);
  cairo_set_line_width(cr, 1.0);
  cairo_stroke(cr);
  cairo_restore(cr);

  app->zone_count = 0;
  int lx = 8;
  int py = 5;
  int ph = h - 10;

  /* Start menu button */
  {
    int pw = draw_pill_glyph(cr, layout, c, lx, py, ph, pill_r, "Start", GLYPH_MENU,
                             c->accent, 0.96, c->void_bg, c->border_a, c->border_b, 0.90, true);
    add_zone(app, lx, py, pw, ph, MBAR_ACT_START_MENU, 0);
    lx += pw + 6;
  }
  /* Apps (modernwm-launcher) */
  {
    int pw = draw_pill_glyph(cr, layout, c, lx, py, ph, pill_r, "Apps", GLYPH_APPS,
                             c->panel_bg, 0.64, c->text, c->border_a, c->border_b, 0.44, true);
    add_zone(app, lx, py, pw, ph, MBAR_ACT_APPS, 0);
    lx += pw + 6;
  }
  /* Workspaces */
  if (c->show_workspaces) {
    int shown = app->workspace_count > 9 ? 9 : app->workspace_count;
    for (int i = 0; i < shown; i++) {
      bool sb = app->workspaces[i].sandboxed;
      char lbl[64];
      if (strcmp(app->workspaces[i].name, "") != 0 &&
          !ws_name_is_plain_index(app->workspaces[i].name, app->workspaces[i].index + 1)) {
        snprintf(lbl, sizeof(lbl), "%d:%.12s", app->workspaces[i].index + 1, app->workspaces[i].name);
      } else {
        snprintf(lbl, sizeof(lbl), "%d", app->workspaces[i].index + 1);
      }
      bool act = app->workspaces[i].active;
      MbarRgb sb_col = app->workspaces[i].sandbox_persistent
                           ? (MbarRgb){0.06, 0.73, 0.51}
                           : (MbarRgb){0.96, 0.62, 0.04};
      int pw = draw_pill_icon(cr, layout, c, lx, py, ph, pill_r, lbl, sb, sb_col,
                              act ? c->panel_bg : c->void_bg,
                              act ? 0.86 : 0.56,
                              sb ? sb_col : (act ? c->accent : c->muted),
                              sb ? sb_col : (act ? c->accent : c->border_col),
                              sb ? sb_col : (act ? c->sec : c->border_col),
                              (act || sb) ? 0.88 : 0.34, act);
      add_zone(app, lx, py, pw, ph, MBAR_ACT_WORKSPACE, app->workspaces[i].index);
      lx += pw + 4;
    }
  }

  /* Layout indicator pill (optional) */
  if (c->show_layout && app->metrics.layout_label[0]) {
    bool hov = (app->hover_zone == app->zone_count);
    int pw = draw_pill(cr, layout, c, lx, py, ph, pill_r, app->metrics.layout_label,
                       hov ? c->panel_bg : c->void_bg, hov ? 0.88 : 0.60,
                       c->accent, hov ? c->accent : c->border_col, c->sec,
                       hov ? 0.86 : 0.42, true);
    add_zone(app, lx, py, pw, ph, MBAR_ACT_LAYOUT, 0);
    lx += pw + 6;
  }

  /* Right-side telemetry */
  int rx = w - 8;
  if (c->show_clock) {
    int pw = measure_pill_glyph_w(layout, app->metrics.clock_str, true);
    rx -= pw;
    bool hov = (app->hover_zone == app->zone_count);
    draw_pill_glyph(cr, layout, c, rx, py, ph, pill_r, app->metrics.clock_str, GLYPH_CLOCK,
                    c->panel_bg, hov ? 0.88 : 0.66, c->text, c->border_a, c->border_b,
                    hov ? 0.90 : 0.46, true);
    add_zone(app, rx, py, pw, ph, MBAR_ACT_CLOCK, 0);
    rx -= 6;
  }

  /* Cfg button (optional) */
  if (c->show_cfg) {
    int pw = measure_pill_w(layout, "Cfg", true);
    rx -= pw;
    bool hov = (app->hover_zone == app->zone_count);
    draw_pill(cr, layout, c, rx, py, ph, pill_r, "Cfg",
              c->panel_bg, hov ? 0.86 : 0.62, c->sec, c->border_b, c->border_a,
              hov ? 0.90 : 0.44, true);
    add_zone(app, rx, py, pw, ph, MBAR_ACT_CFG, 0);
    rx -= 6;
  }

  if (c->show_battery && app->metrics.has_battery) {
    char bstr[32];
    snprintf(bstr, sizeof(bstr), "BAT %d%%%s", app->metrics.bat_pct,
             app->metrics.bat_charging ? "+" : "");
    int pw = measure_pill_w(layout, bstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill(cr, layout, c, rx, py, ph, pill_r, bstr,
                c->panel_bg, hov ? 0.84 : 0.58, c->text, c->border_col, c->border_a,
                hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_BATTERY, 0);
      rx -= 6;
    }
  }

  if (c->show_brightness && app->metrics.has_brightness) {
    char brstr[24];
    snprintf(brstr, sizeof(brstr), "BRT %d%%", app->metrics.bright_pct);
    int pw = measure_pill_w(layout, brstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill(cr, layout, c, rx, py, ph, pill_r, brstr,
                c->panel_bg, hov ? 0.84 : 0.58, c->accent,
                c->border_col, c->border_a, hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_BRIGHTNESS, 0);
      rx -= 6;
    }
  }

  if (c->show_volume) {
    char vstr[24];
    if (app->metrics.vol_muted) snprintf(vstr, sizeof(vstr), "VOL MUTE");
    else if (app->metrics.has_vol) snprintf(vstr, sizeof(vstr), "VOL %d%%", app->metrics.vol_pct);
    else snprintf(vstr, sizeof(vstr), "VOL --");
    int pw = measure_pill_glyph_w(layout, vstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill_glyph(cr, layout, c, rx, py, ph, pill_r, vstr, GLYPH_VOLUME,
                      c->panel_bg, hov ? 0.84 : 0.58,
                      app->metrics.vol_muted ? c->muted : c->sec,
                      c->border_col, c->border_a, hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_VOL_TOGGLE, 0);
      rx -= 6;
    }
  }

  if (c->show_media) {
    char mstr[48];
    bool has_track = app->metrics.has_media && app->metrics.media_title[0];
    if (has_track) {
      snprintf(mstr, sizeof(mstr), "%s %.26s",
               app->metrics.media_playing ? "▶" : "❚❚", app->metrics.media_title);
    } else {
      snprintf(mstr, sizeof(mstr), "No media playing");
    }
    int pw = measure_pill_w(layout, mstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill(cr, layout, c, rx, py, ph, pill_r, mstr,
                c->panel_bg, hov ? 0.84 : 0.58,
                (has_track && app->metrics.media_playing) ? c->accent : c->muted,
                c->border_col, c->border_b, hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_MEDIA, 0);
      rx -= 6;
    }
  }

  if (c->show_bluetooth) {
    const char *btstr = !app->metrics.bt_present ? "BT --"
                        : (app->metrics.bt_powered ? "BT ON" : "BT OFF");
    int pw = measure_pill_w(layout, btstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill(cr, layout, c, rx, py, ph, pill_r, btstr,
                c->panel_bg, hov ? 0.84 : 0.58,
                (app->metrics.bt_present && app->metrics.bt_powered) ? c->sec : c->muted,
                c->border_col, c->border_b, hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_BT, 0);
      rx -= 6;
    }
  }

  if (c->show_network) {
    char net_short[32];
    if (strlen(app->metrics.net_label) > 10) {
      snprintf(net_short, sizeof(net_short), "%.8s..", app->metrics.net_label);
    } else {
      snprintf(net_short, sizeof(net_short), "%.10s", app->metrics.net_label);
    }
    char nstr[48];
    snprintf(nstr, sizeof(nstr), "%s %s",
             app->metrics.net_up ? (app->metrics.net_is_wifi ? "WIFI" : "ETH") : "NET",
             net_short);
    int pw = measure_pill_glyph_w(layout, nstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill_glyph(cr, layout, c, rx, py, ph, pill_r, nstr, GLYPH_WIFI,
                      c->panel_bg, hov ? 0.84 : 0.58, app->metrics.net_up ? c->sec : c->muted,
                      c->border_col, c->border_b, hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_NET, 0);
      rx -= 6;
    }
  }

  if (c->show_gpu && app->metrics.has_gpu) {
    char gstr[32];
    snprintf(gstr, sizeof(gstr), "GPU %d%%", app->metrics.gpu_pct);
    int pw = measure_pill_glyph_w(layout, gstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill_glyph(cr, layout, c, rx, py, ph, pill_r, gstr, GLYPH_GPU,
                      c->panel_bg, hov ? 0.84 : 0.58, c->sec, c->border_col, c->border_a,
                      hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_GPU, 0);
      rx -= 6;
    }
  }

  if (c->show_cpu_mem) {
    char cstr[64];
    snprintf(cstr, sizeof(cstr), "CPU %d%% · RAM %.1fG",
             app->metrics.cpu_pct, app->metrics.mem_used_gb);
    int pw = measure_pill_glyph_w(layout, cstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill_glyph(cr, layout, c, rx, py, ph, pill_r, cstr, GLYPH_CPU,
                      c->panel_bg, hov ? 0.84 : 0.58, c->text, c->border_col, c->border_a,
                      hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_CPU_MEM, 0);
    }
  }

  g_object_unref(layout);
  cairo_destroy(cr);
  cairo_surface_destroy(cs);
  munmap(data, size);

  struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
  if (!pool) { close(fd); app->dirty = false; return; }
  struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  if (!buf) { app->dirty = false; return; }

  wl_buffer_add_listener(buf, &g_buf_listener, NULL);
  wl_surface_attach(app->surface, buf, 0, 0);
  wl_surface_damage_buffer(app->surface, 0, 0, w, h);
  wl_surface_commit(app->surface);
  app->dirty = false;
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                            uint32_t serial, uint32_t w, uint32_t h) {
  MbarApp *app = data;
  zwlr_layer_surface_v1_ack_configure(ls, serial);
  if (w > 0) app->width = (int)w;
  if (h > 0) app->height = (int)h;
  app->configured = true;
  app->dirty = true;
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
  (void)ls;
  ((MbarApp *)data)->running = false;
}

static const struct zwlr_layer_surface_v1_listener g_layer_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
};

static void pointer_enter(void *data, struct wl_pointer *p, uint32_t serial,
                          struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
  (void)p; (void)serial; (void)s;
  MbarApp *app = data;
  app->ptr_x = wl_fixed_to_double(x);
  app->ptr_y = wl_fixed_to_double(y);
}
static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
  (void)p; (void)serial; (void)s;
  MbarApp *app = data;
  if (app->hover_zone != -1) {
    app->hover_zone = -1;
    app->dirty = true;
  }
}
static void pointer_motion(void *data, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
  (void)p; (void)t;
  MbarApp *app = data;
  app->ptr_x = wl_fixed_to_double(x);
  app->ptr_y = wl_fixed_to_double(y);
  int hz = -1;
  for (int i = 0; i < app->zone_count; i++) {
    const MbarHitZone *z = &app->zones[i];
    if (app->ptr_x >= z->x && app->ptr_x <= z->x + z->w &&
        app->ptr_y >= z->y && app->ptr_y <= z->y + z->h) {
      hz = i;
      break;
    }
  }
  if (hz != app->hover_zone) {
    app->hover_zone = hz;
    app->dirty = true;
  }
}
static void pointer_button(void *data, struct wl_pointer *p, uint32_t serial,
                           uint32_t t, uint32_t button, uint32_t state) {
  (void)p; (void)serial; (void)t;
  MbarApp *app = data;
  if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;
  /* middle click: only the media pill reacts (stop playback) */
  if (button == BTN_MIDDLE) {
    for (int i = 0; i < app->zone_count; i++) {
      const MbarHitZone *z = &app->zones[i];
      if (app->ptr_x >= z->x && app->ptr_x <= z->x + z->w &&
          app->ptr_y >= z->y && app->ptr_y <= z->y + z->h) {
        if (z->kind == MBAR_ACT_MEDIA) {
          mwm_mpris_send(MWM_MPRIS_STOP, NULL, 0);
          app->last_metric_sec = 0;
        }
        break;
      }
    }
    return;
  }
  if (button != BTN_LEFT) return;
  for (int i = 0; i < app->zone_count; i++) {
    const MbarHitZone *z = &app->zones[i];
    if (app->ptr_x >= z->x && app->ptr_x <= z->x + z->w &&
        app->ptr_y >= z->y && app->ptr_y <= z->y + z->h) {
      if (z->kind == MBAR_ACT_START_MENU) {
        char *const argv[] = {"mmenu", NULL};
        spawn_argv(argv);
      } else if (z->kind == MBAR_ACT_APPS) {
        char *const inner[] = {"modernwm-launcher", NULL};
        spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_WORKSPACE) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "switch_workspace %d", z->arg);
        ipc_request(cmd, NULL, 0);
        poll_ipc_state(app);
        app->dirty = true;
      } else if (z->kind == MBAR_ACT_LAYOUT) {
        ipc_request("cycle_layout", NULL, 0);
        poll_ipc_state(app);
        app->dirty = true;
      } else if (z->kind == MBAR_ACT_CPU_MEM) {
        const char *mon = has_executable("btop") ? "btop"
                        : (has_executable("htop") ? "htop" : "top");
        char *const inner[] = {(char *)mon, NULL};
        spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_GPU) {
        const char *mon = has_executable("nvtop") ? "nvtop"
                        : (has_executable("amdgpu_top") ? "amdgpu_top"
                        : (has_executable("btop") ? "btop" : "top"));
        char *const inner[] = {(char *)mon, NULL};
        spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_NET) {
        char *const inner[] = {"nmtui", NULL};
        spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_BT) {
        char *const inner[] = {"bluetoothctl", NULL};
        spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_VOL_TOGGLE) {
        char *const argv[] = {"wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "toggle", NULL};
        spawn_argv(argv);
        app->last_metric_sec = 0;
      } else if (z->kind == MBAR_ACT_MEDIA) {
        mwm_mpris_send(MWM_MPRIS_PLAY_PAUSE, NULL, 0);
        app->last_metric_sec = 0;
      } else if (z->kind == MBAR_ACT_BATTERY) {
        char *const inner[] = {"sh", "-c", "upower -d | less", NULL};
        spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_CFG) {
        char *const argv[] = {"mwm-config-cli", NULL};
        spawn_argv(argv);
      } else if (z->kind == MBAR_ACT_CLOCK) {
        char *const inner[] = {"sh", "-c", "cal -y; echo; read -n1 -r -p 'Press any key...'", NULL};
        spawn_in_terminal(inner);
      }
      break;
    }
  }
}
static void pointer_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {
  (void)p; (void)t;
  MbarApp *app = d;
  if (a != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
  double dv = wl_fixed_to_double(v);
  for (int i = 0; i < app->zone_count; i++) {
    const MbarHitZone *z = &app->zones[i];
    if (app->ptr_x >= z->x && app->ptr_x <= z->x + z->w &&
        app->ptr_y >= z->y && app->ptr_y <= z->y + z->h) {
      if (z->kind == MBAR_ACT_VOL_TOGGLE) {
        if (dv < 0.0) {
          char *const argv[] = {"wpctl", "set-volume", "-l", "1.5", "@DEFAULT_AUDIO_SINK@", "5%+", NULL};
          spawn_argv(argv);
        } else if (dv > 0.0) {
          char *const argv[] = {"wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", "5%-", NULL};
          spawn_argv(argv);
        }
        app->last_metric_sec = 0;
        break;
      } else if (z->kind == MBAR_ACT_BRIGHTNESS) {
        int delta = (dv < 0.0) ? 5 : -5;
        mwm_backlight_adjust(NULL, delta, NULL);
        app->last_metric_sec = 0;
        break;
      } else if (z->kind == MBAR_ACT_MEDIA) {
        /* wheel up advances to the next track, wheel down goes back */
        if (dv < 0.0) {
          mwm_mpris_send(MWM_MPRIS_NEXT, NULL, 0);
        } else if (dv > 0.0) {
          mwm_mpris_send(MWM_MPRIS_PREVIOUS, NULL, 0);
        }
        app->last_metric_sec = 0;
        break;
      }
    }
  }
}
static void pointer_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void pointer_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void pointer_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void pointer_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t dis) { (void)d; (void)p; (void)a; (void)dis; }
static void pointer_axis_value120(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void pointer_axis_relative_direction(void *d, struct wl_pointer *p, uint32_t a, uint32_t dir) { (void)d; (void)p; (void)a; (void)dir; }

static const struct wl_pointer_listener g_ptr_listener = {
    .enter = pointer_enter,
    .leave = pointer_leave,
    .motion = pointer_motion,
    .button = pointer_button,
    .axis = pointer_axis,
    .frame = pointer_frame,
    .axis_source = pointer_axis_source,
    .axis_stop = pointer_axis_stop,
    .axis_discrete = pointer_axis_discrete,
    .axis_value120 = pointer_axis_value120,
    .axis_relative_direction = pointer_axis_relative_direction,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
  MbarApp *app = data;
  if (caps & WL_SEAT_CAPABILITY_POINTER) {
    if (!app->pointer) {
      app->pointer = wl_seat_get_pointer(seat);
      if (app->pointer) wl_pointer_add_listener(app->pointer, &g_ptr_listener, app);
    }
  } else {
    /* capability removed: destroy pointer proxy */
    if (app->pointer) {
      wl_pointer_destroy(app->pointer);
      app->pointer = NULL;
    }
  }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener g_seat_listener = {
    .capabilities = seat_caps,
    .name = seat_name,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t ver) {
  MbarApp *app = data;
  if (strcmp(iface, wl_compositor_interface.name) == 0 && !app->compositor) {
    app->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4 ? ver : 4);
  } else if (strcmp(iface, wl_shm_interface.name) == 0 && !app->shm) {
    app->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
  } else if (strcmp(iface, wl_seat_interface.name) == 0 && !app->seat) {
    /* bind up to v9 to match registered pointer listeners (axis_value120 etc.) */
    app->seat = wl_registry_bind(reg, name, &wl_seat_interface, ver < 9 ? ver : 9);
    if (app->seat) wl_seat_add_listener(app->seat, &g_seat_listener, app);
  } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0 && !app->layer_shell) {
    app->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
  }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener g_reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

static void apply_layer_geometry(MbarApp *app) {
  uint32_t anchor = (app->cfg.bottom ? ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
                                     : ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) |
                    ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                    ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT;
  int mx = app->cfg.floating ? MBAR_MARGIN_X : 0;
  int my = app->cfg.floating ? MBAR_MARGIN_Y : 0;
  zwlr_layer_surface_v1_set_anchor(app->layer_surface, anchor);
  zwlr_layer_surface_v1_set_size(app->layer_surface, 0, MBAR_HEIGHT);
  zwlr_layer_surface_v1_set_margin(app->layer_surface, my, mx, my, mx);
  zwlr_layer_surface_v1_set_exclusive_zone(app->layer_surface, MBAR_HEIGHT + my);
  wl_surface_commit(app->surface);
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
      printf("mbar 0.1.0 (mwm-bar)\n");
      return 0;
    }
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      printf("mbar (mwm-bar v0.1.0) — ModernWM Wayland status bar & tray\n");
      return 0;
    }
  }

  signal(SIGPIPE, SIG_IGN);
  signal(SIGUSR2, handle_sigusr2);
  signal(SIGTERM, handle_sigterm);
  signal(SIGINT, handle_sigterm);

  MbarApp app;
  memset(&app, 0, sizeof(app));
  app.running = true;
  app.hover_zone = -1;
  app.height = MBAR_HEIGHT;
  load_modernwm_config(&app.cfg);
  /* [status_bar] enabled=false: don't map a surface / reserve exclusive zone */
  if (!app.cfg.enabled) {
    return 0;
  }

  int exit_code = 1;
  app.display = wl_display_connect(NULL);
  if (!app.display) {
    fprintf(stderr, "mbar: failed to connect to Wayland display\n");
    return 1;
  }
  app.registry = wl_display_get_registry(app.display);
  if (!app.registry) {
    fprintf(stderr, "mbar: wl_display_get_registry failed\n");
    goto cleanup;
  }
  wl_registry_add_listener(app.registry, &g_reg_listener, &app);
  wl_display_roundtrip(app.display);

  if (!app.compositor || !app.shm || !app.layer_shell) {
    fprintf(stderr, "mbar: compositor lacks required Wayland/wlr-layer-shell interfaces\n");
    goto cleanup;
  }

  app.surface = wl_compositor_create_surface(app.compositor);
  if (!app.surface) {
    fprintf(stderr, "mbar: wl_compositor_create_surface failed\n");
    goto cleanup;
  }
  app.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
      app.layer_shell, app.surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "mbar");
  if (!app.layer_surface) {
    fprintf(stderr, "mbar: zwlr_layer_shell_v1_get_layer_surface failed\n");
    goto cleanup;
  }
  zwlr_layer_surface_v1_add_listener(app.layer_surface, &g_layer_listener, &app);
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      app.layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  apply_layer_geometry(&app);
  wl_display_roundtrip(app.display);

  poll_metrics(&app.metrics, &app.cfg);
  poll_ipc_state(&app);
  render_mbar(&app);

  int wl_fd = wl_display_get_fd(app.display);
  while (app.running && !g_quit_req) {
    if (g_reload_req) {
      g_reload_req = 0;
      bool was_enabled = app.cfg.enabled;
      load_modernwm_config(&app.cfg);
      if (!app.cfg.enabled) {
        /* hide layer surface + drop exclusive zone */
        zwlr_layer_surface_v1_set_exclusive_zone(app.layer_surface, 0);
        wl_surface_attach(app.surface, NULL, 0, 0);
        wl_surface_commit(app.surface);
        app.dirty = false;
        (void)was_enabled;
      } else {
        apply_layer_geometry(&app);
        app.dirty = true;
      }
    }
    time_t now = time(NULL);
    if (now - app.last_metric_sec >= 2) {
      MbarMetrics prev_m = app.metrics;
      MbarWorkspace prev_ws[MBAR_MAX_WORKSPACES];
      int prev_ws_cnt = app.workspace_count;
      memcpy(prev_ws, app.workspaces, sizeof(prev_ws));

      app.last_metric_sec = now;
      poll_metrics(&app.metrics, &app.cfg);
      poll_ipc_state(&app);

      bool changed = (prev_ws_cnt != app.workspace_count) ||
                     (memcmp(prev_ws, app.workspaces, sizeof(prev_ws)) != 0) ||
                     (strcmp(prev_m.clock_str, app.metrics.clock_str) != 0) ||
                     (prev_m.cpu_pct != app.metrics.cpu_pct) ||
                     ((int)llround(prev_m.mem_used_gb * 10.0) != (int)llround(app.metrics.mem_used_gb * 10.0)) ||
                     (prev_m.has_gpu != app.metrics.has_gpu) ||
                     (prev_m.gpu_pct != app.metrics.gpu_pct) ||
                     (prev_m.has_battery != app.metrics.has_battery) ||
                     (prev_m.bat_pct != app.metrics.bat_pct) ||
                     (prev_m.bat_charging != app.metrics.bat_charging) ||
                     (prev_m.net_up != app.metrics.net_up) ||
                     (prev_m.net_is_wifi != app.metrics.net_is_wifi) ||
                     (strcmp(prev_m.net_label, app.metrics.net_label) != 0) ||
                     (prev_m.bt_present != app.metrics.bt_present) ||
                     (prev_m.bt_powered != app.metrics.bt_powered) ||
                     (prev_m.has_vol != app.metrics.has_vol) ||
                     (prev_m.vol_pct != app.metrics.vol_pct) ||
                     (prev_m.vol_muted != app.metrics.vol_muted) ||
                     (prev_m.has_brightness != app.metrics.has_brightness) ||
                     (prev_m.bright_pct != app.metrics.bright_pct) ||
                     (prev_m.has_media != app.metrics.has_media) ||
                     (prev_m.media_playing != app.metrics.media_playing) ||
                     (strcmp(prev_m.media_title, app.metrics.media_title) != 0) ||
                     (strcmp(prev_m.layout_label, app.metrics.layout_label) != 0);
      if (changed) {
        app.dirty = true;
      }
    }
    if (app.cfg.enabled && app.dirty && app.configured) {
      render_mbar(&app);
    }
    /* standard libwayland read pattern: prepare_read + dispatch_pending + flush + poll */
    while (wl_display_prepare_read(app.display) != 0) {
      if (wl_display_dispatch_pending(app.display) < 0) { app.running = false; break; }
    }
    if (!app.running) break;
    int wl_flush = wl_display_flush(app.display);
    bool need_flush = (wl_flush < 0 && errno == EAGAIN);
    if (wl_flush < 0 && !need_flush) {
      wl_display_cancel_read(app.display);
      break;
    }

    struct pollfd pfds[2];
    pfds[0].fd = wl_fd;
    pfds[0].events = POLLIN | (need_flush ? POLLOUT : 0);
    pfds[0].revents = 0;
    int nfds = 1;
    if (g_wp_fd >= 0) { pfds[1].fd = g_wp_fd; pfds[1].events = POLLIN; pfds[1].revents = 0; nfds = 2; }
    int pr = poll(pfds, (nfds_t)nfds, 1000);
    if (pr < 0) {
      wl_display_cancel_read(app.display);
      if (errno == EINTR) continue;
      break;
    }
    /* dispatch already-buffered events + read new ones */
    bool wl_have_data = (pr > 0 && (pfds[0].revents & POLLIN));
    if (wl_have_data) {
      if (wl_display_read_events(app.display) < 0) { break; }
      if (wl_display_dispatch_pending(app.display) < 0) { break; }
    } else {
      wl_display_cancel_read(app.display);
      if (wl_display_dispatch_pending(app.display) < 0) break;
      if (pr > 0 && (pfds[0].revents & (POLLERR | POLLHUP))) break;
    }
    if (pr > 0 && (pfds[0].revents & POLLOUT)) {
      if (wl_display_flush(app.display) < 0 && errno != EAGAIN) break;
    }
    /* async wpctl: collect output / reap; no-op if idle. also enforce deadline. */
    short wp_rev = (nfds == 2) ? pfds[1].revents : 0;
    if (wp_collect(wp_rev)) app.dirty = true;
  }

  exit_code = 0;

cleanup:
  if (g_wp_fd >= 0) { close(g_wp_fd); g_wp_fd = -1; }
  if (g_wp_pid > 0) { kill(g_wp_pid, SIGKILL); wp_reap(); }
  if (g_font_reg) { pango_font_description_free(g_font_reg); g_font_reg = NULL; }
  if (g_font_bold) { pango_font_description_free(g_font_bold); g_font_bold = NULL; }
  if (app.layer_surface) zwlr_layer_surface_v1_destroy(app.layer_surface);
  if (app.surface) wl_surface_destroy(app.surface);
  if (app.pointer) { wl_pointer_destroy(app.pointer); app.pointer = NULL; }
  if (app.seat) { wl_seat_destroy(app.seat); app.seat = NULL; }
  if (app.shm) { wl_shm_destroy(app.shm); app.shm = NULL; }
  if (app.compositor) { wl_compositor_destroy(app.compositor); app.compositor = NULL; }
  if (app.layer_shell) { zwlr_layer_shell_v1_destroy(app.layer_shell); app.layer_shell = NULL; }
  if (app.registry) { wl_registry_destroy(app.registry); app.registry = NULL; }
  if (app.display) wl_display_disconnect(app.display);
  return exit_code;
}
