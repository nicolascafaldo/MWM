/*
 * mmenu - ModernWM Standalone System Menu (mwm-menu v0.1.0)
 * Copyright (c) 2026 ModernWM Contributors — MIT License
 *
 * Lightweight Wayland layer-shell overlay client styled identically to ModernWM
 * decorations/palette. Connects via $MODERNWM_IPC_SOCK to switch workspaces,
 * cycle tiling layouts, reload config, launch Launcher/Terminal/Browser/Files/Config,
 * or exit the compositor.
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
#include <unistd.h>
#include <wayland-client.h>

#include <xkbcommon/xkbcommon.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#define MMENU_W 460
#define MMENU_H 430
#define MMENU_MAX_ZONES 32
#define MMENU_MAX_WS 9

typedef struct {
  double r, g, b;
} MmenuRgb;

typedef enum {
  MMENU_ACT_NONE = 0,
  MMENU_ACT_CLOSE,
  MMENU_ACT_LAUNCHER,
  MMENU_ACT_TERMINAL,
  MMENU_ACT_BROWSER,
  MMENU_ACT_FILES,
  MMENU_ACT_CONFIG,
  MMENU_ACT_WALLPAPER,
  MMENU_ACT_CYCLE_LAYOUT,
  MMENU_ACT_RELOAD,
  MMENU_ACT_SWITCH_WS,
  MMENU_ACT_EXIT,
} MmenuActionKind;

typedef struct {
  int x, y, w, h;
  MmenuActionKind kind;
  int arg;
  char title[48];
} MmenuZone;

typedef struct {
  char name[48];
  int index;
  bool active;
  bool sandboxed;
  bool sandbox_persistent;
} MmenuWs;

typedef struct {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct wl_seat *seat;
  struct wl_pointer *pointer;
  struct wl_keyboard *keyboard;
  struct zwlr_layer_shell_v1 *layer_shell;
  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer_surface;

  struct xkb_context *xkb_ctx;
  struct xkb_keymap *xkb_keymap;
  struct xkb_state *xkb_state;

  volatile sig_atomic_t running;
  bool configured;
  bool dirty;
  int surf_w, surf_h;
  double ptr_x, ptr_y;
  int hover_idx;

  bool bar_floating;
  bool bar_bottom;
  int rounding;
  int border_size;
  int border_angle;
  char border_style[28];
  MmenuRgb void_bg, surface_bg, panel_bg, border_col, accent, sec, text, muted;
  MmenuRgb border_a, border_b;
  bool has_ba, has_bb;

  MmenuWs wss[MMENU_MAX_WS];
  int ws_count;
  MmenuZone zones[MMENU_MAX_ZONES];
  int zone_count;
} MmenuApp;

static void safe_copy(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  if (!src) { dst[0] = '\0'; return; }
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

static bool parse_hex(const char *raw, MmenuRgb *out) {
  if (!raw || !out) return false;
  const char *p = (*raw == '#') ? raw + 1 : raw;
  if (strlen(p) != 6) return false; /* require exactly 6 hex digits */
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
 * atoi (whose overflow on a long digit run is UB). False keeps the default. */
static bool parse_config_int(const char *v, int lo, int hi, int *out) {
  if (!v || !out) return false;
  errno = 0;
  char *end = NULL;
  long n = strtol(v, &end, 10);
  if (errno == ERANGE || end == v || !end || *end != '\0' || n < lo || n > hi) return false;
  *out = (int)n;
  return true;
}

static void apply_mmenu_palette_preset(MmenuApp *app, const char *name) {
  if (strcasecmp(name, "phosphor-amber") == 0) {
    parse_hex("#1f1d1b", &app->void_bg);
    parse_hex("#282522", &app->surface_bg);
    parse_hex("#312d29", &app->panel_bg);
    parse_hex("#4b443d", &app->border_col);
    parse_hex("#e59a24", &app->accent);
    parse_hex("#38bdf8", &app->sec);
    parse_hex("#f5efe6", &app->text);
    parse_hex("#afa18d", &app->muted);
  } else if (strcasecmp(name, "astral-cyan") == 0) {
    parse_hex("#1c2027", &app->void_bg);
    parse_hex("#242933", &app->surface_bg);
    parse_hex("#2c323e", &app->panel_bg);
    parse_hex("#414a5c", &app->border_col);
    parse_hex("#22d3ee", &app->accent);
    parse_hex("#a78bfa", &app->sec);
    parse_hex("#e8edf5", &app->text);
    parse_hex("#96a3b8", &app->muted);
  } else if (strcasecmp(name, "pc98-emerald") == 0) {
    parse_hex("#1a211e", &app->void_bg);
    parse_hex("#222b27", &app->surface_bg);
    parse_hex("#2b3631", &app->panel_bg);
    parse_hex("#3e5249", &app->border_col);
    parse_hex("#34d399", &app->accent);
    parse_hex("#fbbf24", &app->sec);
    parse_hex("#e8f4ed", &app->text);
    parse_hex("#8bb29e", &app->muted);
  } else if (strcasecmp(name, "solaris-crimson") == 0) {
    parse_hex("#211b24", &app->void_bg);
    parse_hex("#2a232e", &app->surface_bg);
    parse_hex("#332b38", &app->panel_bg);
    parse_hex("#4f4059", &app->border_col);
    parse_hex("#fb7185", &app->accent);
    parse_hex("#fbbf24", &app->sec);
    parse_hex("#f8edf1", &app->text);
    parse_hex("#b291a6", &app->muted);
  } else if (strcasecmp(name, "nordic-mono") == 0) {
    parse_hex("#1e222a", &app->void_bg);
    parse_hex("#262b35", &app->surface_bg);
    parse_hex("#2f3542", &app->panel_bg);
    parse_hex("#464f63", &app->border_col);
    parse_hex("#60a5fa", &app->accent);
    parse_hex("#cbd5e1", &app->sec);
    parse_hex("#f1f5f9", &app->text);
    parse_hex("#94a3b8", &app->muted);
  }
}

static void load_config(MmenuApp *app) {
  app->bar_floating = true;
  app->bar_bottom = false;
  app->rounding = 10;
  app->border_size = 2;
  app->border_angle = 45;
  safe_copy(app->border_style, sizeof(app->border_style), "chromatic-ring");
  apply_mmenu_palette_preset(app, "astral-cyan");
  app->border_a = app->accent;
  app->border_b = app->sec;

  const char *xdg = getenv("XDG_CONFIG_HOME");
  const char *home = getenv("HOME");
  char path[512] = "";
  if (xdg && xdg[0]) snprintf(path, sizeof(path), "%s/modernwm/modernwm.config", xdg);
  else if (home && home[0]) snprintf(path, sizeof(path), "%s/.config/modernwm/modernwm.config", home);
  FILE *fp = path[0] ? fopen(path, "r") : NULL;
  if (!fp) return;

  char sec[64] = "";
  char line[512];
  bool has_pal_preset = false;
  char pal_preset[64] = "";
  bool has_void = false, has_surf = false, has_panel = false, has_border = false;
  bool has_acc = false, has_sec = false, has_text = false, has_muted = false;
  MmenuRgb ov_void = {0}, ov_surf = {0}, ov_panel = {0}, ov_border = {0};
  MmenuRgb ov_acc = {0}, ov_sec = {0}, ov_text = {0}, ov_muted = {0};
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
      if (strcmp(k, "floating") == 0) app->bar_floating = parse_bool(v);
      else if (strcmp(k, "position") == 0) app->bar_bottom = (strcasecmp(v, "bottom") == 0);
    } else if (strcmp(sec, "decoration") == 0) {
      if (strcmp(k, "rounding") == 0) { int n; if (parse_config_int(v, 0, 64, &n)) app->rounding = n; }
      else if (strcmp(k, "border_size") == 0) { int n; if (parse_config_int(v, 0, 64, &n)) app->border_size = n; }
      else if (strcmp(k, "border_angle") == 0) { int n; if (parse_config_int(v, -360, 360, &n)) app->border_angle = n; }
      else if (strcmp(k, "border_style") == 0) safe_copy(app->border_style, sizeof(app->border_style), v);
      else if (strcmp(k, "border_color_a") == 0 && parse_hex(v, &app->border_a)) app->has_ba = true;
      else if (strcmp(k, "border_color_b") == 0 && parse_hex(v, &app->border_b)) app->has_bb = true;
    } else if (strcmp(sec, "palette") == 0) {
      if (strcmp(k, "preset") == 0 || strcmp(k, "id") == 0 || strcmp(k, "theme") == 0) {
        has_pal_preset = true;
        safe_copy(pal_preset, sizeof(pal_preset), v);
      }
      else if (strcmp(k, "void_bg") == 0 && parse_hex(v, &ov_void)) has_void = true;
      else if (strcmp(k, "surface_bg") == 0 && parse_hex(v, &ov_surf)) has_surf = true;
      else if (strcmp(k, "panel_bg") == 0 && parse_hex(v, &ov_panel)) has_panel = true;
      else if (strcmp(k, "border_color") == 0 && parse_hex(v, &ov_border)) has_border = true;
      else if (strcmp(k, "accent_color") == 0 && parse_hex(v, &ov_acc)) has_acc = true;
      else if (strcmp(k, "secondary_color") == 0 && parse_hex(v, &ov_sec)) has_sec = true;
      else if (strcmp(k, "text_color") == 0 && parse_hex(v, &ov_text)) has_text = true;
      else if (strcmp(k, "muted_color") == 0 && parse_hex(v, &ov_muted)) has_muted = true;
    }
  }
  fclose(fp);
  if (has_pal_preset && strcasecmp(pal_preset, "custom") != 0) {
    apply_mmenu_palette_preset(app, pal_preset);
  }
  if (has_void) app->void_bg = ov_void;
  if (has_surf) app->surface_bg = ov_surf;
  if (has_panel) app->panel_bg = ov_panel;
  if (has_border) app->border_col = ov_border;
  if (has_acc) app->accent = ov_acc;
  if (has_sec) app->sec = ov_sec;
  if (has_text) app->text = ov_text;
  if (has_muted) app->muted = ov_muted;
  if (!app->has_ba) app->border_a = app->accent;
  if (!app->has_bb) app->border_b = app->sec;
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

/* A candidate socket must be UID-owned AND accept a real connect(); a stale
   socket from a dead compositor would otherwise break all menu actions. */
static bool ipc_socket_live(const char *path) {
  if (!is_owned_ipc_socket(path)) return false;
  if (strlen(path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) return false;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%.107s", path);
  bool ok = (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
  close(fd);
  return ok;
}

static bool find_ipc_socket(char *out, size_t cap) {
  const char *env = getenv("MODERNWM_IPC_SOCK");
  if (env && env[0] && ipc_socket_live(env)) {
    safe_copy(out, cap, env);
    return true;
  }
  /* no /tmp fallback: only the per-user XDG runtime directory is trusted */
  const char *rt = getenv("XDG_RUNTIME_DIR");
  if (!rt || !rt[0]) return false;
  DIR *d = opendir(rt);
  if (!d) return false;
  struct dirent *ent;
  bool ok = false;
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
          if (ipc_socket_live(cand)) {
            safe_copy(out, cap, cand);
            ok = true;
            break;
          }
        }
      }
    }
  }
  closedir(d);
  return ok;
}

static int64_t mmenu_monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static bool ipc_cmd(const char *cmd, char *reply, size_t cap) {
  if (reply && cap > 0) reply[0] = '\0';
  char sock[512];
  if (!find_ipc_socket(sock, sizeof(sock))) return false;
  char token[33];
  if (!ipc_load_token(sock, token, sizeof(token))) return false;
  if (strlen(sock) >= sizeof(((struct sockaddr_un *)0)->sun_path)) return false;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  struct timeval tv = {.tv_sec = 0, .tv_usec = 300000};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%.107s", sock);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    close(fd);
    return false;
  }
  char req[320];
  int rlen = snprintf(req, sizeof(req), "MWM1 %s %s\n", token, cmd);
  if (rlen <= 0 || (size_t)rlen >= sizeof(req)) {
    close(fd);
    return false;
  }
  ssize_t wn = send(fd, req, (size_t)rlen, MSG_NOSIGNAL);
  if (wn < 0) {
    close(fd);
    return false;
  }
  if (reply && cap > 1) {
    /* Overall 300 ms read deadline (not per-recv): a peer dripping one byte
     * every <300 ms must not stall us indefinitely. Re-arm SO_RCVTIMEO with
     * the remaining budget before each recv. */
    size_t off = 0;
    int64_t deadline = mmenu_monotonic_ms() + 300;
    while (off + 1 < cap) {
      int64_t rem = deadline - mmenu_monotonic_ms();
      if (rem <= 0) break;
      struct timeval rtv = {.tv_sec = (time_t)(rem / 1000),
                            .tv_usec = (suseconds_t)((rem % 1000) * 1000)};
      (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
      ssize_t rn = recv(fd, reply + off, cap - 1 - off, 0);
      if (rn <= 0) break;
      off += (size_t)rn;
    }
    reply[off] = '\0';
  }
  close(fd);
  return true;
}

/* ---- Minimal JSON string/object-aware scanning (handles \\", \\\\, \\uXXXX, braces) ---- */

static const char *json_skip_string(const char *p) {
  /* p at opening quote; return pointer to closing quote (or NUL) */
  if (*p == '"') p++;
  while (*p) {
    if (*p == '\\') { if (p[1]) p += 2; else return p; }
    else if (*p == '"') return p;
    else p++;
  }
  return p;
}

static const char *json_match_brace(const char *p) {
  /* p at '{'; return matching '}' respecting strings + nesting (or end) */
  int depth = 0;
  while (*p) {
    if (*p == '"') { p = json_skip_string(p); if (!*p) break; p++; continue; }
    if (*p == '{') depth++;
    else if (*p == '}') { depth--; if (depth == 0) return p; }
    p++;
  }
  return p;
}

static void json_unescape(const char *start, const char *end, char *out, size_t cap) {
  size_t o = 0;
  if (cap == 0) return;
  while (start < end && o + 1 < cap) {
    char c = *start;
    if (c == '\\' && start + 1 < end) {
      char e = start[1];
      const char *adv = start + 2;
      if (e == 'u' && start + 5 < end) {
        unsigned int cp = 0;
        int ok = 1;
        for (int i = 2; i < 6; i++) {
          char h = start[i];
          unsigned int v;
          if (h >= '0' && h <= '9') v = (unsigned int)(h - '0');
          else if (h >= 'a' && h <= 'f') v = (unsigned int)(h - 'a' + 10);
          else if (h >= 'A' && h <= 'F') v = (unsigned int)(h - 'A' + 10);
          else { ok = 0; break; }
          cp = (cp << 4) | v;
        }
        if (ok) {
          adv = start + 6;
          /* UTF-8 encode BMP code point; \u0000 becomes U+FFFD so the
           * value never embeds a NUL into the C string (see F10 fix in
           * modernwm-common.c) */
          if (cp == 0) {
            if (o + 3 < cap) { out[o++] = (char)0xEF; out[o++] = (char)0xBF; out[o++] = (char)0xBD; }
          } else if (cp < 0x80) {
            if (o + 1 < cap) out[o++] = (char)cp;
          } else if (cp < 0x800) {
            if (o + 2 < cap) { out[o++] = (char)(0xC0 | (cp >> 6)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
          } else {
            if (o + 3 < cap) { out[o++] = (char)(0xE0 | (cp >> 12)); out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[o++] = (char)(0x80 | (cp & 0x3F)); }
          }
          start = adv;
          continue;
        }
      }
      switch (e) {
        case '"': out[o++] = '"'; break;
        case '\\': out[o++] = '\\'; break;
        case '/': out[o++] = '/'; break;
        case 'b': out[o++] = '\b'; break;
        case 'f': out[o++] = '\f'; break;
        case 'n': out[o++] = '\n'; break;
        case 'r': out[o++] = '\r'; break;
        case 't': out[o++] = '\t'; break;
        default: out[o++] = e; break;
      }
      start = adv;
    } else {
      out[o++] = c;
      start++;
    }
  }
  out[o] = '\0';
}

/* Find `key` value inside object [obj,obj_end); value pointer out. depth-1 keys only. */
static const char *json_find_value(const char *obj, const char *obj_end, const char *key) {
  size_t klen = strlen(key);
  const char *p = obj;
  int depth = 0;
  while (p < obj_end && *p) {
    if (*p == '"') {
      const char *str_start = p + 1;
      const char *str_end = json_skip_string(p);
      if (depth == 1 && (size_t)(str_end - str_start) == klen &&
          strncmp(str_start, key, klen) == 0) {
        const char *q = str_end + 1;
        while (q < obj_end && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) q++;
        if (q < obj_end && *q == ':') {
          q++;
          while (q < obj_end && (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r')) q++;
          return q;
        }
      }
      p = str_end + 1;
      continue;
    }
    if (*p == '{') depth++;
    else if (*p == '}') depth--;
    p++;
  }
  return NULL;
}

static bool json_get_int(const char *obj, const char *end, const char *key, int *out) {
  const char *v = json_find_value(obj, end, key);
  if (!v) return false;
  /* strict integer: bounded strtol instead of atoi (atoi overflow on a
   * long digit run supplied by a fake IPC peer is UB) */
  const char *q = v;
  if (*q == '-') q++;
  if (!isdigit((unsigned char)*q)) return false;
  while (isdigit((unsigned char)*q)) q++;
  errno = 0;
  char *endp = NULL;
  long n = strtol(v, &endp, 10);
  if (errno == ERANGE || !endp || endp != q || n < INT_MIN || n > INT_MAX) return false;
  *out = (int)n;
  return true;
}

static bool json_get_bool(const char *obj, const char *end, const char *key, bool *out) {
  const char *v = json_find_value(obj, end, key);
  if (!v) return false;
  if (strncmp(v, "true", 4) == 0) { *out = true; return true; }
  if (strncmp(v, "false", 5) == 0) { *out = false; return true; }
  return false;
}

static bool json_get_string(const char *obj, const char *end, const char *key, char *out, size_t cap) {
  const char *v = json_find_value(obj, end, key);
  if (!v || *v != '"') return false;
  const char *vs = v + 1;
  const char *ve = json_skip_string(v);
  json_unescape(vs, ve, out, cap);
  return true;
}

static void fetch_workspaces(MmenuApp *app) {
  char buf[8192];
  if (!ipc_cmd("get_workspaces", buf, sizeof(buf))) return;
  app->ws_count = 0;

  /* locate "workspaces" array (or accept a bare top-level array) */
  const char *arr = NULL;
  const char *wa = strstr(buf, "\"workspaces\"");
  if (wa) {
    const char *q = wa + 12;
    while (*q && *q != '[') q++;
    if (*q == '[') arr = q + 1;
  } else {
    const char *q = buf;
    while (*q && *q != '[') q++;
    if (*q == '[') arr = q + 1;
  }
  if (!arr) return;

  const char *p = arr;
  while (app->ws_count < MMENU_MAX_WS && *p && *p != ']') {
    while (*p && *p != '{' && *p != ']') p++;
    if (*p != '{') break;
    const char *obj_end = json_match_brace(p);
    const char *obj = p;

    int idx = 0;
    (void)json_get_int(obj, obj_end, "index", &idx);
    if (idx < 0 || idx >= MMENU_MAX_WS) idx = app->ws_count; /* bogus IPC index: use position */
    char name[48] = "";
    if (!json_get_string(obj, obj_end, "name", name, sizeof(name))) name[0] = '\0';
    bool active = false;
    (void)json_get_bool(obj, obj_end, "active", &active);
    char sandbox_mode[32] = "";
    bool has_sandbox = json_get_string(obj, obj_end, "sandbox_mode", sandbox_mode, sizeof(sandbox_mode));

    MmenuWs *ws = &app->wss[app->ws_count];
    safe_copy(ws->name, sizeof(ws->name), name);
    ws->index = idx;
    ws->active = active;
    if (has_sandbox) {
      ws->sandboxed = (strcmp(sandbox_mode, "off") != 0);
      ws->sandbox_persistent = (strcmp(sandbox_mode, "persistent") == 0);
    } else {
      ws->sandboxed = false;
      ws->sandbox_persistent = false;
    }
    app->ws_count++;

    p = (*obj_end == '}') ? obj_end + 1 : obj_end;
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

/* IPC exec tokens must never carry CR/LF or other controls: the IPC wire
 * is one line per request, and a newline inside $TERMINAL/$HOME would
 * split/inject requests even though the compositor now refuses shell
 * syntax (audit F4). */
static bool ipc_token_safe(const char *s) {
  if (!s || !s[0]) return false;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    if (*p < 0x20u || *p == 0x7Fu) return false;
  }
  return true;
}

/* Append one shell-safe single-quoted token (same scheme as the launcher's
 * shell_quote_append: ' -> '\'' ). The compositor tokenizes this argv form
 * without a shell, so metacharacters inside the quotes stay literal. */
static bool shell_quote_append(char *buf, size_t cap, size_t *off, const char *arg) {
  size_t o = *off;
#define MMENU_PUT(ch) do { if (o + 1 >= cap) return false; buf[o++] = (char)(ch); } while (0)
  MMENU_PUT('\'');
  for (const char *p = arg; *p; p++) {
    if (*p == '\'') {
      MMENU_PUT('\''); MMENU_PUT('\\'); MMENU_PUT('\''); MMENU_PUT('\'');
    } else {
      MMENU_PUT(*p);
    }
  }
  MMENU_PUT('\'');
#undef MMENU_PUT
  buf[o] = '\0';
  *off = o;
  return true;
}

/* Build `exec 'tok0' 'tok1' ...` from an argv array. Every interpolated
 * value ($TERMINAL, $HOME, program names) is quoted and CR/LF-checked;
 * returns false (fail closed, no IPC sent) on unsafe input or overflow. */
static bool build_ipc_exec_cmd(char *out, size_t cap, char *const argv[]) {
  if (!out || cap == 0 || !argv || !argv[0]) return false;
  size_t off = 0;
  static const char k_prefix[] = "exec";
  for (size_t i = 0; i < sizeof(k_prefix) - 1; i++) {
    if (off + 1 >= cap) return false;
    out[off++] = k_prefix[i];
  }
  out[off] = '\0';
  for (int i = 0; argv[i]; i++) {
    if (!ipc_token_safe(argv[i])) return false;
    if (off + 1 >= cap) return false;
    out[off++] = ' ';
    out[off] = '\0';
    if (!shell_quote_append(out, cap, &off, argv[i])) return false;
  }
  return off > 0 && off < cap;
}

static const char *detect_terminal(void) {
  const char *env = getenv("TERMINAL");
  if (env && env[0] && ipc_token_safe(env) && has_executable(env)) return env;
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
  if (p > 0) { while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {} }
}

/* Terminal exec-flag style, consolidated for ALL call sites.
   1 = wezterm `start --`, 2 = gnome-terminal/kgx/ptyxis `--`, 0 = `-e`. */
enum { TERM_EXEC_DASH_E = 0, TERM_EXEC_WEZTERM = 1, TERM_EXEC_GNOME_DD = 2 };

static int terminal_exec_style(const char *term) {
  if (!term) return TERM_EXEC_DASH_E;
  if (strcmp(term, "wezterm") == 0) return TERM_EXEC_WEZTERM;
  if (strcmp(term, "gnome-terminal") == 0 || strcmp(term, "kgx") == 0 ||
      strcmp(term, "ptyxis") == 0) return TERM_EXEC_GNOME_DD;
  return TERM_EXEC_DASH_E;
}

/* Append the exec-flag prefix for `term`; returns updated argv index. */
static int terminal_exec_prefix(const char *term, char **argv, int idx, int max) {
  int style = terminal_exec_style(term);
  if (style == TERM_EXEC_WEZTERM) {
    if (idx < max) argv[idx++] = "start";
    if (idx < max) argv[idx++] = "--";
  } else if (style == TERM_EXEC_GNOME_DD) {
    if (idx < max) argv[idx++] = "--";
  } else {
    if (idx < max) argv[idx++] = "-e";
  }
  return idx;
}

/* (IPC exec strings are built argv-style by build_ipc_exec_cmd(); the old
 * string-prefix helper interpolated $TERMINAL unquoted and is gone.) */

static void spawn_in_terminal(char *const inner_argv[]) {
  const char *term = detect_terminal();
  char *argv[16];
  int idx = 0;
  argv[idx++] = (char *)term;
  idx = terminal_exec_prefix(term, argv, idx, 14);
  for (int i = 0; inner_argv[i] && idx < 15; i++) {
    argv[idx++] = inner_argv[i];
  }
  argv[idx] = NULL;
  spawn_argv(argv);
}

/* mmenu only runs attached to this compositor (layer-shell), so there is no
 * standalone mode: a failed IPC exec must not silently exec outside the
 * active workspace sandbox. Direct exec is allowed only on explicit opt-in
 * via MODERNWM_ALLOW_UNSANDBOXED_LAUNCH=1 (same override as the launcher). */
static bool unsandboxed_launch_allowed(void) {
  const char *ov = getenv("MODERNWM_ALLOW_UNSANDBOXED_LAUNCH");
  return ov && strcmp(ov, "1") == 0;
}

static bool ipc_exec_or_fallback(char *const exec_argv[]) {
  char cmd[1024];
  char reply[128] = "";
  /* argv-style construction: every token is single-quoted and CR/LF-checked
   * by build_ipc_exec_cmd(), so $HOME/$TERMINAL values cannot break out
   * into shell syntax (audit F4). */
  if (build_ipc_exec_cmd(cmd, sizeof(cmd), exec_argv) &&
      ipc_cmd(cmd, reply, sizeof(reply))) {
    if (strstr(reply, "\"ok\":true") != NULL || strstr(reply, "\"ok\": true") != NULL)
      return true;
  }
  if (exec_argv && exec_argv[0] && unsandboxed_launch_allowed()) {
    spawn_argv(exec_argv);
    return true;
  }
  fprintf(stderr,
          "[mmenu] refusing unsandboxed launch of '%s': compositor IPC exec failed "
          "(set MODERNWM_ALLOW_UNSANDBOXED_LAUNCH=1 to allow direct exec)\n",
          (exec_argv && exec_argv[0]) ? exec_argv[0] : "<invalid>");
  return false;
}

static void execute_zone(MmenuApp *app, const MmenuZone *z) {
  /* Keep the menu open when a launch was refused (IPC exec failed and no
   * unsandboxed override), so the click is not silently swallowed as a
   * successful launch; the refusal is reported on stderr by the helper. */
  bool keep_open = false;
  switch (z->kind) {
  case MMENU_ACT_CLOSE:
    break;
  case MMENU_ACT_LAUNCHER: {
    char *const inner[] = {"modernwm-launcher", NULL};
    spawn_in_terminal(inner);
    break;
  }
  case MMENU_ACT_TERMINAL: {
    const char *term = detect_terminal();
    char *const fb[] = {(char *)term, NULL};
    if (!ipc_exec_or_fallback(fb)) keep_open = true;
    break;
  }
  case MMENU_ACT_BROWSER: {
    const char *br = has_executable("firefox") ? "firefox"
                   : (has_executable("chromium") ? "chromium"
                   : (has_executable("brave") ? "brave" : NULL));
    if (br) {
      char *const fb[] = {(char *)br, NULL};
      if (!ipc_exec_or_fallback(fb)) keep_open = true;
    } else {
      char *const fb[] = {"xdg-open", "https://", NULL};
      if (!ipc_exec_or_fallback(fb)) keep_open = true;
    }
    break;
  }
  case MMENU_ACT_FILES: {
    static const char *const gui_fms[] = {"dolphin", "thunar", "nautilus", "nemo",
                                          "pcmanfm-qt", "pcmanfm", "caja",
                                          "cosmic-files", "spacefm", NULL};
    static const char *const tui_fms[] = {"yazi", "lf", "ranger", "nnn", "mc", "vifm", NULL};
    const char *gui_fm = NULL;
    for (int i = 0; gui_fms[i]; i++) {
      if (has_executable(gui_fms[i])) {
        gui_fm = gui_fms[i];
        break;
      }
    }
    const char *tui_fm = NULL;
    if (!gui_fm) {
      for (int i = 0; tui_fms[i]; i++) {
        if (has_executable(tui_fms[i])) {
          tui_fm = tui_fms[i];
          break;
        }
      }
    }
    if (gui_fm) {
      char *const fb[] = {(char *)gui_fm, NULL};
      if (!ipc_exec_or_fallback(fb)) keep_open = true;
    } else if (tui_fm) {
      const char *term = detect_terminal();
      char *argv[8];
      int idx = 0;
      argv[idx++] = (char *)term;
      idx = terminal_exec_prefix(term, argv, idx, 7);
      argv[idx++] = (char *)tui_fm;
      argv[idx] = NULL;
      if (!ipc_exec_or_fallback(argv)) keep_open = true;
    } else {
      const char *home = getenv("HOME");
      if (!home || !home[0]) home = "/";
      char *const fb[] = {"xdg-open", (char *)home, NULL};
      if (!ipc_exec_or_fallback(fb)) keep_open = true;
    }
    break;
  }
  case MMENU_ACT_CONFIG: {
    char *const argv[] = {"mwm-config-cli", NULL};
    spawn_argv(argv);
    break;
  }
  case MMENU_ACT_WALLPAPER: {
    char *const argv[] = {"mwm-config-cli", "--tab", "wallpaper", NULL};
    spawn_argv(argv);
    break;
  }
  case MMENU_ACT_CYCLE_LAYOUT:
    ipc_cmd("cycle_layout", NULL, 0);
    break;
  case MMENU_ACT_RELOAD:
    ipc_cmd("reload", NULL, 0);
    break;
  case MMENU_ACT_SWITCH_WS: {
    char cmd[48];
    snprintf(cmd, sizeof(cmd), "switch_workspace %d", z->arg);
    ipc_cmd(cmd, NULL, 0);
    break;
  }
  case MMENU_ACT_EXIT:
    ipc_cmd("exit", NULL, 0);
    break;
  default:
    break;
  }
  if (!keep_open) app->running = false;
}

static void draw_styled_rect(cairo_t *cr, const MmenuApp *app,
                             double x, double y, double w, double h,
                             MmenuRgb fill, MmenuRgb ca, MmenuRgb cb, double bw) {
  cairo_rectangle(cr, x, y, w, h);
  cairo_set_source_rgba(cr, fill.r, fill.g, fill.b, 0.98);
  cairo_fill_preserve(cr);
  if (bw > 0) {
    double ang_rad = (double)app->border_angle * (3.14159265358979323846 / 180.0);
    double dx = cos(ang_rad), dy = sin(ang_rad);
    double cx = x + w * 0.5, cy = y + h * 0.5;
    double span = 0.5 * (fabs(dx) * w + fabs(dy) * h);
    if (span < 1.0) span = 1.0;
    double gx0 = cx - dx * span, gy0 = cy - dy * span;
    double gx1 = cx + dx * span, gy1 = cy + dy * span;

    if (strcasecmp(app->border_style, "solid") == 0) {
      cairo_set_source_rgba(cr, ca.r, ca.g, ca.b, 1.0);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
    } else if (strcasecmp(app->border_style, "double-frame") == 0) {
      cairo_set_source_rgba(cr, ca.r, ca.g, ca.b, 1.0);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      double off = bw + 2.0;
      if (w - off * 2.0 > 6.0 && h - off * 2.0 > 6.0) {
        cairo_rectangle(cr, x + off, y + off, w - off * 2.0, h - off * 2.0);
        cairo_set_source_rgba(cr, cb.r, cb.g, cb.b, 0.85);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
      }
    } else if (strcasecmp(app->border_style, "chromatic-ring") == 0) {
      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(pat, 0.00, 1.00, 0.16, 0.33, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 0.20, 1.00, 0.72, 0.00, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 0.40, 0.22, 0.90, 0.30, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 0.60, 0.00, 0.83, 1.00, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 0.80, 0.36, 0.42, 1.00, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 1.00, 0.85, 0.27, 0.94, 1.0);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else if (strcasecmp(app->border_style, "chromatic-gradient") == 0) {
      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(pat, 0.0, ca.r, ca.g, ca.b, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 0.5, fmin(1.0, (ca.r + cb.r) * 0.6), fmin(1.0, (ca.g + cb.g) * 0.6), fmin(1.0, (ca.b + cb.b) * 0.6), 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 1.0, cb.r, cb.g, cb.b, 1.0);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else if (strcasecmp(app->border_style, "neon-glow") == 0) {
      cairo_pattern_t *halo = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(halo, 0.0, ca.r, ca.g, ca.b, 0.38);
      cairo_pattern_add_color_stop_rgba(halo, 1.0, cb.r, cb.g, cb.b, 0.38);
      cairo_set_source(cr, halo);
      cairo_set_line_width(cr, bw + 2.4);
      cairo_stroke_preserve(cr);
      cairo_pattern_destroy(halo);

      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(pat, 0.0, fmin(1.0, ca.r + 0.18), fmin(1.0, ca.g + 0.18), fmin(1.0, ca.b + 0.18), 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 1.0, fmin(1.0, cb.r + 0.18), fmin(1.0, cb.g + 0.18), fmin(1.0, cb.b + 0.18), 1.0);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else if (strcasecmp(app->border_style, "dual-split") == 0) {
      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(pat, 0.0, ca.r, ca.g, ca.b, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 0.49, ca.r, ca.g, ca.b, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 0.51, cb.r, cb.g, cb.b, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 1.0, cb.r, cb.g, cb.b, 1.0);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else if (strcasecmp(app->border_style, "bevel") == 0) {
      cairo_pattern_t *pat = cairo_pattern_create_linear(x, y, x + w, y + h);
      cairo_pattern_add_color_stop_rgba(pat, 0.0, fmin(1.0, ca.r + 0.30), fmin(1.0, ca.g + 0.30), fmin(1.0, ca.b + 0.30), 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 1.0, cb.r * 0.48, cb.g * 0.48, cb.b * 0.48, 1.0);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    } else {
      cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
      cairo_pattern_add_color_stop_rgba(pat, 0.0, ca.r, ca.g, ca.b, 1.0);
      cairo_pattern_add_color_stop_rgba(pat, 1.0, cb.r, cb.g, cb.b, 1.0);
      cairo_set_source(cr, pat);
      cairo_set_line_width(cr, bw);
      cairo_stroke(cr);
      cairo_pattern_destroy(pat);
    }
  } else {
    cairo_new_path(cr);
  }
}

static void draw_shield_badge(cairo_t *cr, double cx, double cy, double sz, MmenuRgb col) {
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
  cairo_set_line_width(cr, 1.2);
  cairo_stroke(cr);
  cairo_restore(cr);
}

/* Cache the small set of font descriptions used by render_mmenu(). */
#define MMENU_FONT_CACHE_MAX 16
static PangoFontDescription *g_font_cache[MMENU_FONT_CACHE_MAX];
static char g_font_cache_name[MMENU_FONT_CACHE_MAX][64];
static int g_font_cache_count;

static PangoFontDescription *cached_font_desc(const char *font) {
  if (!font) font = "monospace 10";
  for (int i = 0; i < g_font_cache_count; i++) {
    if (strcmp(g_font_cache_name[i], font) == 0) return g_font_cache[i];
  }
  PangoFontDescription *d = pango_font_description_from_string(font);
  if (!d) return NULL;
  if (g_font_cache_count < MMENU_FONT_CACHE_MAX) {
    safe_copy(g_font_cache_name[g_font_cache_count], sizeof(g_font_cache_name[0]), font);
    g_font_cache[g_font_cache_count++] = d;
  } /* else: return uncached (caller must not free) */
  return d;
}

static void draw_label(cairo_t *cr, PangoLayout *l, const char *font,
                       int x, int y, MmenuRgb col, const char *txt) {
  if (!cr || !l) return;
  PangoFontDescription *d = cached_font_desc(font); /* not freed; cached */
  if (d) pango_layout_set_font_description(l, d);
  pango_layout_set_text(l, txt ? txt : "", -1);
  cairo_set_source_rgba(cr, col.r, col.g, col.b, 1.0);
  cairo_move_to(cr, x, y);
  pango_cairo_show_layout(cr, l);
}

static void add_zone(MmenuApp *app, int x, int y, int w, int h,
                     MmenuActionKind k, int arg, const char *title) {
  if (app->zone_count >= MMENU_MAX_ZONES) return;
  MmenuZone *z = &app->zones[app->zone_count++];
  z->x = x; z->y = y; z->w = w; z->h = h;
  z->kind = k; z->arg = arg;
  safe_copy(z->title, sizeof(z->title), title);
}

static int create_shm_file(size_t size) {
  int fd = -1;
#ifdef SYS_memfd_create
  fd = (int)syscall(SYS_memfd_create, "modernwm-mmenu", 0x0001U);
#endif
  if (fd < 0) {
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || !dir[0]) dir = "/tmp";
    char tmpl[512];
    snprintf(tmpl, sizeof(tmpl), "%.460s/modernwm-mmenu-XXXXXX", dir);
    fd = mkostemp(tmpl, O_CLOEXEC); /* atomic CLOEXEC */
    if (fd < 0) return -1;
    unlink(tmpl);
  }
  if (ftruncate(fd, (off_t)size) < 0) { close(fd); return -1; }
  return fd;
}

static void buf_release(void *d, struct wl_buffer *b) { (void)d; wl_buffer_destroy(b); }
static const struct wl_buffer_listener g_buf_listener = { .release = buf_release };

static void render_mmenu(MmenuApp *app) {
  if (!app->configured || !app->shm) return;
  int w = app->surf_w > 0 ? app->surf_w : MMENU_W;
  int h = app->surf_h > 0 ? app->surf_h : MMENU_H;
  if (w > 8192 || h > 8192) return; /* pre-multiply bound (configure clamp is 8192) */
  int stride = w * 4;
  size_t size = (size_t)stride * (size_t)h;
  int fd = create_shm_file(size);
  if (fd < 0) return;
  uint8_t *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) { close(fd); return; }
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

  app->zone_count = 0;

  /* Outer border & frame */
  draw_styled_rect(cr, app, 1, 1, w - 2, h - 2,
                   app->surface_bg, app->border_a, app->border_b, 2.0);
  draw_styled_rect(cr, app, 2, 2, w - 4, 52,
                   app->panel_bg, app->border_col, app->border_col, 0.0);

  /* [M] badge */
  draw_styled_rect(cr, app, 12, 13, 28, 28, app->accent, app->border_a, app->border_b, 1.5);
  draw_label(cr, layout, "monospace bold 12", 20, 17, app->void_bg, "M");
  draw_label(cr, layout, "monospace bold 11", 50, 11, app->text, "MODERNWM");
  draw_label(cr, layout, "monospace 8", 50, 30, app->sec, "SYSTEM MENU * MMENU");

  /* [X] close */
  bool hov_close = (app->hover_idx == 0);
  draw_styled_rect(cr, app, w - 34, 15, 22, 22,
                   hov_close ? app->accent : app->void_bg,
                   app->border_a, app->border_b, 1.0);
  draw_label(cr, layout, "monospace bold 9", w - 27, 19,
             hov_close ? app->void_bg : app->accent, "X");
  add_zone(app, w - 34, 15, 22, 22, MMENU_ACT_CLOSE, 0, "Close");

  int left_w = 250;
  int body_y = 56;
  int footer_y = h - 38;
  draw_styled_rect(cr, app, 2, body_y, left_w, footer_y - body_y,
                   app->void_bg, app->border_col, app->border_col, 0.0);
  draw_styled_rect(cr, app, 3 + left_w, body_y, w - 5 - left_w, footer_y - body_y,
                   app->panel_bg, app->border_col, app->border_col, 0.0);

  static const struct {
    const char *title;
    const char *sub;
    MmenuActionKind kind;
  } left_items[5] = {
      {"MODERNWM LAUNCHER", "CLI & App Fuzzy Search", MMENU_ACT_LAUNCHER},
      {"TERMINAL", "Wayland Shell / Tmux", MMENU_ACT_TERMINAL},
      {"WEB BROWSER", "Default Browser", MMENU_ACT_BROWSER},
      {"FILE MANAGER", "Browse Home & Shortcuts", MMENU_ACT_FILES},
      {"MODERNWM CONFIG", "mwm-config-cli Studio", MMENU_ACT_CONFIG},
  };

  for (int i = 0; i < 5; i++) {
    int ry = 66 + i * 54;
    int zid = app->zone_count;
    bool hov = (app->hover_idx == zid);
    draw_styled_rect(cr, app, 10, ry, left_w - 16, 46,
                     hov ? app->accent : app->panel_bg,
                     hov ? app->border_a : app->border_col,
                     hov ? app->border_b : app->border_col, 1.0);
    draw_label(cr, layout, "monospace bold 9", 18, ry + 8,
               hov ? app->void_bg : app->text, left_items[i].title);
    draw_label(cr, layout, "monospace 8", 18, ry + 24,
               hov ? app->void_bg : app->muted, left_items[i].sub);
    add_zone(app, 10, ry, left_w - 16, 46, left_items[i].kind, i, left_items[i].title);
  }

  int rx = left_w + 10;
  int rw = w - rx - 10;
  draw_label(cr, layout, "monospace bold 8", rx, 62, app->sec, "WORKSPACES");

  int shown = app->ws_count < MMENU_MAX_WS ? app->ws_count : MMENU_MAX_WS;
  int cols = 3;
  int gap = 6;
  int cw = (rw - gap * (cols - 1)) / cols;
  int ch = 46;
  for (int i = 0; i < shown; i++) {
    int col = i % cols;
    int row = i / cols;
    int bx = rx + col * (cw + gap);
    int by = 82 + row * (ch + gap);
    int zid = app->zone_count;
    bool hov = (app->hover_idx == zid);
    bool sb = app->wss[i].sandboxed;
    MmenuRgb sb_col = app->wss[i].sandbox_persistent
                          ? (MmenuRgb){0.06, 0.73, 0.51}
                          : (MmenuRgb){0.96, 0.62, 0.04};
    char lbl[32];
    snprintf(lbl, sizeof(lbl), "WS %d", app->wss[i].index + 1);
    MmenuRgb border_c = sb ? sb_col : (app->wss[i].active ? app->accent : app->border_col);
    draw_styled_rect(cr, app, bx, by, cw, ch,
                     hov ? app->accent : (app->wss[i].active ? app->surface_bg : app->void_bg),
                     border_c, sb ? sb_col : app->border_b, (app->wss[i].active || sb) ? 1.4 : 1.0);
    if (sb) {
      draw_shield_badge(cr, bx + cw - 11.0, by + 11.0, 9.5, hov ? app->void_bg : sb_col);
    }
    MmenuRgb txt_c = hov ? app->void_bg : (sb ? sb_col : (app->wss[i].active ? app->accent : app->text));
    draw_label(cr, layout, "monospace bold 9", bx + 8, by + 14, txt_c, lbl);
    add_zone(app, bx, by, cw, ch, MMENU_ACT_SWITCH_WS, app->wss[i].index, lbl);
  }

  static const struct {
    const char *label;
    MmenuActionKind kind;
    bool highlight;
  } right_acts[3] = {
      {"CYCLE TILING LAYOUT", MMENU_ACT_CYCLE_LAYOUT, false},
      {"RELOAD CONFIG", MMENU_ACT_RELOAD, false},
      {"WALLPAPER PICKER", MMENU_ACT_WALLPAPER, true},
  };

  int ay0 = footer_y - 96;
  for (int i = 0; i < 3; i++) {
    int ay = ay0 + i * 28;
    int zid = app->zone_count;
    bool hov = (app->hover_idx == zid);
    MmenuRgb f = hov ? app->accent : app->void_bg;
    MmenuRgb tc = hov ? app->void_bg : (right_acts[i].highlight ? app->accent : app->text);
    draw_styled_rect(cr, app, rx, ay, rw, 24, f,
                     right_acts[i].highlight ? app->accent : app->border_col,
                     app->border_b, 1.0);
    draw_label(cr, layout, "monospace bold 8", rx + 8, ay + 6, tc, right_acts[i].label);
    add_zone(app, rx, ay, rw, 24, right_acts[i].kind, i, right_acts[i].label);
  }

  /* Footer */
  draw_styled_rect(cr, app, 2, footer_y, w - 4, h - footer_y - 2,
                   app->panel_bg, app->border_col, app->border_col, 0.0);
  draw_label(cr, layout, "monospace 8", 12, footer_y + 12, app->muted, "MODERNWM WAYLAND SESSION");

  int ez = app->zone_count;
  bool hov_exit = (app->hover_idx == ez);
  draw_styled_rect(cr, app, w - 134, footer_y + 7, 122, 24,
                   hov_exit ? app->accent : app->void_bg, app->border_a, app->border_b, 1.0);
  draw_label(cr, layout, "monospace bold 8", w - 122, footer_y + 13,
             hov_exit ? app->void_bg : app->accent, "EXIT COMPOSITOR");
  add_zone(app, w - 134, footer_y + 7, 122, 24, MMENU_ACT_EXIT, 0, "EXIT");

  cairo_surface_flush(cs);
  g_object_unref(layout);
  cairo_destroy(cr);
  cairo_surface_destroy(cs);
  munmap(data, size);

  struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
  if (!pool) { close(fd); return; }
  struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  if (!buf) return; /* no wl_buffer_add_listener(NULL,...) / attach(NULL,...) */
  wl_buffer_add_listener(buf, &g_buf_listener, NULL);
  wl_surface_attach(app->surface, buf, 0, 0);
  wl_surface_damage_buffer(app->surface, 0, 0, w, h);
  wl_surface_commit(app->surface);
  app->dirty = false;
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                            uint32_t serial, uint32_t w, uint32_t h) {
  MmenuApp *app = data;
  /* adopt non-zero compositor-provided size; otherwise keep requested default */
  if (w > 0 && w <= 8192) app->surf_w = (int)w;
  if (h > 0 && h <= 8192) app->surf_h = (int)h;
  zwlr_layer_surface_v1_ack_configure(ls, serial);
  app->configured = true;
  app->dirty = true;
}
static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
  (void)ls;
  ((MmenuApp *)data)->running = false;
}
static const struct zwlr_layer_surface_v1_listener g_layer_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
};

static void ptr_enter(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *surf,
                      wl_fixed_t x, wl_fixed_t y) {
  (void)p; (void)s; (void)surf;
  MmenuApp *app = d;
  app->ptr_x = wl_fixed_to_double(x);
  app->ptr_y = wl_fixed_to_double(y);
}
static void ptr_leave(void *d, struct wl_pointer *p, uint32_t s, struct wl_surface *surf) {
  (void)p; (void)s; (void)surf;
  MmenuApp *app = d;
  app->hover_idx = -1;
  app->dirty = true;
}
static void ptr_motion(void *d, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
  (void)p; (void)t;
  MmenuApp *app = d;
  app->ptr_x = wl_fixed_to_double(x);
  app->ptr_y = wl_fixed_to_double(y);
  int nh = -1;
  for (int i = 0; i < app->zone_count; i++) {
    const MmenuZone *z = &app->zones[i];
    if (app->ptr_x >= z->x && app->ptr_x <= z->x + z->w &&
        app->ptr_y >= z->y && app->ptr_y <= z->y + z->h) {
      nh = i;
      break;
    }
  }
  if (nh != app->hover_idx) {
    app->hover_idx = nh;
    app->dirty = true;
  }
}
static void ptr_button(void *d, struct wl_pointer *p, uint32_t s, uint32_t t,
                       uint32_t btn, uint32_t state) {
  (void)p; (void)s; (void)t;
  MmenuApp *app = d;
  if (btn != BTN_LEFT || state != WL_POINTER_BUTTON_STATE_PRESSED) return;
  for (int i = 0; i < app->zone_count; i++) {
    const MmenuZone *z = &app->zones[i];
    if (app->ptr_x >= z->x && app->ptr_x <= z->x + z->w &&
        app->ptr_y >= z->y && app->ptr_y <= z->y + z->h) {
      execute_zone(app, z);
      return;
    }
  }
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) { (void)d; (void)p; (void)t; (void)a; (void)v; }
static void ptr_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void ptr_axis_src(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void ptr_axis_disc(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void ptr_axis_120(void *d, struct wl_pointer *p, uint32_t a, int32_t v) { (void)d; (void)p; (void)a; (void)v; }
static void ptr_axis_rel(void *d, struct wl_pointer *p, uint32_t a, uint32_t r) { (void)d; (void)p; (void)a; (void)r; }

static const struct wl_pointer_listener g_ptr_listener = {
    .enter = ptr_enter, .leave = ptr_leave, .motion = ptr_motion, .button = ptr_button,
    .axis = ptr_axis, .frame = ptr_frame, .axis_source = ptr_axis_src,
    .axis_stop = ptr_axis_stop, .axis_discrete = ptr_axis_disc,
    .axis_value120 = ptr_axis_120, .axis_relative_direction = ptr_axis_rel,
};

static void kbd_keymap(void *d, struct wl_keyboard *k, uint32_t f, int fd, uint32_t s) {
  (void)k;
  MmenuApp *app = d;
  /* only consume XKB keymap; close fd regardless */
  if (f != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || s == 0 || !app->xkb_ctx) { close(fd); return; }
  char *map_shm = mmap(NULL, s, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map_shm == MAP_FAILED) return;
  if (app->xkb_state) { xkb_state_unref(app->xkb_state); app->xkb_state = NULL; }
  if (app->xkb_keymap) { xkb_keymap_unref(app->xkb_keymap); app->xkb_keymap = NULL; }
  app->xkb_keymap = xkb_keymap_new_from_string(
      app->xkb_ctx, map_shm, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map_shm, s);
  if (app->xkb_keymap) app->xkb_state = xkb_state_new(app->xkb_keymap);
}
static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) {
  (void)d; (void)k; (void)s; (void)sf; (void)keys;
}
static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) {
  (void)k; (void)s; (void)sf;
  ((MmenuApp *)d)->running = false;
}
static void kbd_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t key, uint32_t st) {
  (void)k; (void)s; (void)t;
  MmenuApp *app = d;
  if (st != WL_KEYBOARD_KEY_STATE_PRESSED) return;
  xkb_keysym_t sym = XKB_KEY_NoSymbol;
  if (app->xkb_state) sym = xkb_state_key_get_one_sym(app->xkb_state, key + 8);
  /* xkbcommon translation (Q on non-QWERTY != raw KEY_Q); ESC is layout-independent */
  if (sym == XKB_KEY_Escape || sym == XKB_KEY_q || sym == XKB_KEY_Q ||
      (sym == XKB_KEY_NoSymbol && key == KEY_ESC)) {
    app->running = false;
  }
}
static void kbd_mods(void *d, struct wl_keyboard *k, uint32_t s, uint32_t md, uint32_t ml, uint32_t lo, uint32_t g) {
  (void)k; (void)s;
  MmenuApp *app = d;
  if (app->xkb_state) xkb_state_update_mask(app->xkb_state, md, ml, lo, 0, 0, g);
}
static void kbd_rep(void *d, struct wl_keyboard *k, int32_t r, int32_t dl) {
  (void)d; (void)k; (void)r; (void)dl;
}
static const struct wl_keyboard_listener g_kbd_listener = {
    .keymap = kbd_keymap, .enter = kbd_enter, .leave = kbd_leave,
    .key = kbd_key, .modifiers = kbd_mods, .repeat_info = kbd_rep,
};

static void seat_caps(void *d, struct wl_seat *seat, uint32_t caps) {
  MmenuApp *app = d;
  if (caps & WL_SEAT_CAPABILITY_POINTER) {
    if (!app->pointer) {
      app->pointer = wl_seat_get_pointer(seat); /* NULL-checked */
      if (app->pointer) wl_pointer_add_listener(app->pointer, &g_ptr_listener, app);
    }
  } else if (app->pointer) {
    wl_pointer_destroy(app->pointer); /* capability removed */
    app->pointer = NULL;
  }
  if (caps & WL_SEAT_CAPABILITY_KEYBOARD) {
    if (!app->keyboard) {
      app->keyboard = wl_seat_get_keyboard(seat); /* NULL-checked */
      if (app->keyboard) wl_keyboard_add_listener(app->keyboard, &g_kbd_listener, app);
    }
  } else if (app->keyboard) {
    wl_keyboard_destroy(app->keyboard); /* capability removed */
    app->keyboard = NULL;
  }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener g_seat_listener = { .capabilities = seat_caps, .name = seat_name };

static void reg_global(void *d, struct wl_registry *reg, uint32_t n, const char *i, uint32_t v) {
  MmenuApp *app = d;
  if (strcmp(i, wl_compositor_interface.name) == 0 && !app->compositor) {
    app->compositor = wl_registry_bind(reg, n, &wl_compositor_interface, v < 4 ? v : 4);
  } else if (strcmp(i, wl_shm_interface.name) == 0 && !app->shm) {
    app->shm = wl_registry_bind(reg, n, &wl_shm_interface, 1);
  } else if (strcmp(i, wl_seat_interface.name) == 0 && !app->seat) {
    /* match bound version to listener version (v9 stubs populated) */
    app->seat = wl_registry_bind(reg, n, &wl_seat_interface, v < 9 ? v : 9);
    if (app->seat) wl_seat_add_listener(app->seat, &g_seat_listener, app);
  } else if (strcmp(i, zwlr_layer_shell_v1_interface.name) == 0 && !app->layer_shell) {
    app->layer_shell = wl_registry_bind(reg, n, &zwlr_layer_shell_v1_interface, 1);
  }
}
static void reg_rem(void *d, struct wl_registry *r, uint32_t n) { (void)d; (void)r; (void)n; }
static const struct wl_registry_listener g_reg_listener = { .global = reg_global, .global_remove = reg_rem };

/* signal-safe quit: clear app.running (volatile sig_atomic_t) */
static MmenuApp *g_app_for_signal;
static void on_term_signal(int sig) {
  (void)sig;
  if (g_app_for_signal) g_app_for_signal->running = 0;
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
      printf("mmenu 0.1.0 (mwm-menu)\n");
      return 0;
    }
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      printf("mmenu (mwm-menu v0.1.0) \xe2\x80\x94 ModernWM Wayland System Menu\n");
      return 0;
    }
  }

  signal(SIGPIPE, SIG_IGN);

  MmenuApp app;
  memset(&app, 0, sizeof(app));
  app.running = 1;
  app.hover_idx = -1;
  app.surf_w = MMENU_W;
  app.surf_h = MMENU_H;
  g_app_for_signal = &app;

  /* catch SIGTERM/SIGINT for clean Wayland teardown when killed externally */
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_term_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGINT, &sa, NULL);

  app.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS); /* NULL-checked downstream */

  int exit_code = 1;

  load_config(&app);
  fetch_workspaces(&app);

  app.display = wl_display_connect(NULL);
  if (!app.display) {
    fprintf(stderr, "mmenu: failed to connect to Wayland display\n");
    goto cleanup; /* nothing bound yet */
  }
  app.registry = wl_display_get_registry(app.display);
  if (app.registry) wl_registry_add_listener(app.registry, &g_reg_listener, &app);
  wl_display_roundtrip(app.display);

  if (!app.compositor || !app.shm || !app.layer_shell) {
    fprintf(stderr, "mmenu: compositor lacks required layer-shell interfaces\n");
    goto cleanup;
  }

  app.surface = wl_compositor_create_surface(app.compositor);
  if (!app.surface) goto cleanup;
  app.layer_surface = zwlr_layer_shell_v1_get_layer_surface(
      app.layer_shell, app.surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "mmenu");
  if (!app.layer_surface) goto cleanup;
  zwlr_layer_surface_v1_add_listener(app.layer_surface, &g_layer_listener, &app);
  zwlr_layer_surface_v1_set_size(app.layer_surface, MMENU_W, MMENU_H);
  uint32_t anchor = (app.bar_bottom ? ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
                                    : ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) |
                    ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
  int mx = app.bar_floating ? 10 : 8;
  int my = app.bar_floating ? 44 : 38;
  zwlr_layer_surface_v1_set_anchor(app.layer_surface, anchor);
  zwlr_layer_surface_v1_set_margin(app.layer_surface, my, mx, my, mx);
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      app.layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
  wl_surface_commit(app.surface);
  wl_display_roundtrip(app.display);

  render_mmenu(&app);

  int wl_fd = wl_display_get_fd(app.display);
  while (app.running) {
    if (app.dirty && app.configured) render_mmenu(&app);

    /* standard prepare_read / dispatch_pending / poll / read_events loop */
    while (wl_display_prepare_read(app.display) != 0) {
      wl_display_dispatch_pending(app.display);
    }
    int fl = wl_display_flush(app.display);
    if (fl < 0 && errno != EAGAIN) { wl_display_cancel_read(app.display); break; }

    struct pollfd pfd = {.fd = wl_fd,
                         .events = POLLIN | ((fl < 0 && errno == EAGAIN) ? POLLOUT : 0),
                         .revents = 0};
    int pr = poll(&pfd, 1, 100);
    if (pr < 0) {
      wl_display_cancel_read(app.display);
      if (errno == EINTR) continue;
      break;
    }
    if (pr > 0 && (pfd.revents & (POLLIN | POLLOUT))) {
      if (pfd.revents & POLLIN) {
        if (wl_display_read_events(app.display) < 0) break;
      } else {
        wl_display_cancel_read(app.display);
      }
      wl_display_dispatch_pending(app.display);
      if (pfd.revents & POLLOUT) (void)wl_display_flush(app.display);
    } else {
      wl_display_cancel_read(app.display);
      if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP))) break;
    }
  }

  exit_code = 0;

cleanup:
  /* destroy ALL bound proxies before disconnecting */
  if (app.layer_surface) zwlr_layer_surface_v1_destroy(app.layer_surface);
  if (app.surface) wl_surface_destroy(app.surface);
  if (app.pointer) wl_pointer_destroy(app.pointer);
  if (app.keyboard) wl_keyboard_destroy(app.keyboard);
  if (app.seat) wl_seat_destroy(app.seat);
  if (app.layer_shell) zwlr_layer_shell_v1_destroy(app.layer_shell);
  if (app.shm) wl_shm_destroy(app.shm);
  if (app.compositor) wl_compositor_destroy(app.compositor);
  if (app.registry) wl_registry_destroy(app.registry);
  if (app.display) wl_display_disconnect(app.display);

  if (app.xkb_state) xkb_state_unref(app.xkb_state);
  if (app.xkb_keymap) xkb_keymap_unref(app.xkb_keymap);
  if (app.xkb_ctx) xkb_context_unref(app.xkb_ctx);
  g_app_for_signal = NULL;

  return exit_code;
}
