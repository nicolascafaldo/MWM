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
 * mnotify — Native Wayland wlr-layer-shell + sd-bus Notification Daemon for ModernWM.
 * Replaces external mako with first-party C23 code implementing Desktop Notifications v1.2
 * (org.freedesktop.Notifications) over libsystemd sd-bus + Cairo/PangoCairo.
 * Automatically inherits palette, rounding, and border styling from modernwm.config
 * and supports live reload via SIGUSR2.
 */

#include "modernwm-common.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cairo/cairo.h>
#include <limits.h>
#include <pango/pangocairo.h>
#include <systemd/sd-bus.h>
#include <wayland-client.h>
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#ifndef BTN_LEFT
#define BTN_LEFT 0x110
#endif
#ifndef BTN_RIGHT
#define BTN_RIGHT 0x112
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MNOTIFY_MAX_VISIBLE 5
#define MNOTIFY_CARD_W 360
#define MNOTIFY_CARD_GAP 10
#define MNOTIFY_PAD_X 14
#define MNOTIFY_PAD_Y 11
#define MNOTIFY_DEFAULT_TIMEOUT_MS 5000
#define MNOTIFY_CRITICAL_TIMEOUT_MS 12000

typedef struct {
  double r, g, b;
} MnotifyRgb;

typedef struct {
  MnotifyRgb void_bg;
  MnotifyRgb surface_bg;
  MnotifyRgb panel_bg;
  MnotifyRgb border_col;
  MnotifyRgb accent;
  MnotifyRgb sec;
  MnotifyRgb text;
  MnotifyRgb muted;
  int rounding;
  int border_size;
  bool bar_enabled;
  bool bar_bottom;
} MnotifyConfig;

typedef struct {
  uint32_t id;
  char app_name[64];
  char summary[128];
  char body[512];
  uint8_t urgency; /* 0 = low, 1 = normal, 2 = critical */
  bool has_default_action;
  bool has_value;
  int value_pct;
  char sync_tag[64];
  long long created_ms;
  long long expire_at_ms; /* 0 = persistent until clicked */
  int timeout_ms;
  int card_y;
  int card_h;
} MnotifyItem;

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
  bool surface_mapped;
  bool surface_configured;
  int surface_w;
  int surface_h;
  int target_h;
  int last_top_margin;
  int last_bar_px; /* last progress-bar pixel width (redraw only on change) */
  bool dirty;

  double ptr_x;
  double ptr_y;
  bool ptr_inside;
  int hover_idx;

  sd_bus *bus;
  sd_bus_slot *vtable_slot;

  MnotifyConfig cfg;
  MnotifyItem items[MNOTIFY_MAX_VISIBLE];
  int count;
  uint32_t next_id;
} MnotifyApp;

static volatile sig_atomic_t g_running = 1;
static volatile sig_atomic_t g_reload_cfg = 0;

static void handle_term(int sig) {
  (void)sig;
  g_running = 0;
}

static void handle_usr2(int sig) {
  (void)sig;
  g_reload_cfg = 1;
}

static long long now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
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

static bool parse_hex_rgb(const char *raw, MnotifyRgb *out) {
  if (!raw || !out) return false;
  const char *p = raw;
  if (*p == '#') p++;
  if (strlen(p) != 6) return false; /* require exact length 6 */
  for (int i = 0; i < 6; i++) {
    if (!isxdigit((unsigned char)p[i])) return false; /* all hex characters */
  }
  unsigned int r = 0, g = 0, b = 0;
  if (sscanf(p, "%02x%02x%02x", &r, &g, &b) != 3) return false;
  out->r = (double)r / 255.0;
  out->g = (double)g / 255.0;
  out->b = (double)b / 255.0;
  return true;
}

static bool parse_bool(const char *v) {
  return (strcasecmp(v, "true") == 0 || strcmp(v, "1") == 0 ||
          strcasecmp(v, "yes") == 0 || strcasecmp(v, "on") == 0);
}

/* case-insensitive substring search (NULL-safe) */
static bool ci_str_contains(const char *hay, const char *needle) {
  if (!hay || !needle || !*needle || !*hay) return false;
  size_t nl = strlen(needle);
  size_t hl = strlen(hay);
  for (size_t i = 0; i + nl <= hl; i++) {
    if (strncasecmp(hay + i, needle, nl) == 0) return true;
  }
  return false;
}

static void apply_palette_preset(MnotifyConfig *c, const char *name) {
  /* Accept canonical ids and keyword aliases (see compositor apply_palette_preset) */
  if (name) {
    if (ci_str_contains(name, "amber") || ci_str_contains(name, "phosphor")) name = "phosphor-amber";
    else if (ci_str_contains(name, "emerald") || ci_str_contains(name, "jade") || ci_str_contains(name, "pc98")) name = "pc98-emerald";
    else if (ci_str_contains(name, "crimson") || ci_str_contains(name, "solaris")) name = "solaris-crimson";
    else if (ci_str_contains(name, "nordic") || ci_str_contains(name, "mono")) name = "nordic-mono";
    else name = "astral-cyan";
  }
  if (strcasecmp(name, "phosphor-amber") == 0) {
    parse_hex_rgb("#1f1d1b", &c->void_bg);
    parse_hex_rgb("#282522", &c->surface_bg);
    parse_hex_rgb("#312d29", &c->panel_bg);
    parse_hex_rgb("#4b443d", &c->border_col);
    parse_hex_rgb("#e59a24", &c->accent);
    parse_hex_rgb("#38bdf8", &c->sec);
    parse_hex_rgb("#f5efe6", &c->text);
    parse_hex_rgb("#afa18d", &c->muted);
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
  } else {
    parse_hex_rgb("#1c2027", &c->void_bg);
    parse_hex_rgb("#242933", &c->surface_bg);
    parse_hex_rgb("#2c323e", &c->panel_bg);
    parse_hex_rgb("#414a5c", &c->border_col);
    parse_hex_rgb("#22d3ee", &c->accent);
    parse_hex_rgb("#a78bfa", &c->sec);
    parse_hex_rgb("#e8edf5", &c->text);
    parse_hex_rgb("#96a3b8", &c->muted);
  }
}

static void load_config(MnotifyConfig *c) {
  memset(c, 0, sizeof(*c));
  apply_palette_preset(c, "astral-cyan");
  c->rounding = 10;
  c->border_size = 2;
  c->bar_enabled = true;
  c->bar_bottom = false;

  char path[512] = "";
  modernwm_get_config_path(path, sizeof(path));
  FILE *fp = path[0] ? fopen(path, "r") : NULL;
  if (!fp) return;

  char sec[64] = "";
  char line[512];
  bool has_preset = false;
  char preset[64] = "";
  bool has_void = false, has_surf = false, has_panel = false, has_border = false;
  bool has_acc = false, has_sec = false, has_text = false, has_muted = false;
  MnotifyRgb ov_void = {0}, ov_surf = {0}, ov_panel = {0}, ov_border = {0};
  MnotifyRgb ov_acc = {0}, ov_sec = {0}, ov_text = {0}, ov_muted = {0};

  while (fgets(line, sizeof(line), fp)) {
    char *s = trim_inplace(line);
    if (!s[0] || s[0] == '#') continue;
    if (s[0] == '[') {
      char *e = strchr(s, ']');
      if (e) *e = '\0';
      modernwm_safe_copy(sec, sizeof(sec), s + 1);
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
      if (strcmp(k, "enabled") == 0) c->bar_enabled = parse_bool(v);
      else if (strcmp(k, "position") == 0) c->bar_bottom = (strcasecmp(v, "bottom") == 0);
    } else if (strcmp(sec, "decoration") == 0) {
      if (strcmp(k, "rounding") == 0) {
        int r = atoi(v);
        if (r >= 0 && r <= 24) c->rounding = r;
      } else if (strcmp(k, "border_size") == 0) {
        int b = atoi(v);
        if (b >= 1 && b <= 6) c->border_size = b;
      }
    } else if (strcmp(sec, "palette") == 0) {
      if (strcmp(k, "preset") == 0 || strcmp(k, "id") == 0 || strcmp(k, "theme") == 0) {
        has_preset = true;
        modernwm_safe_copy(preset, sizeof(preset), v);
      } else if (strcmp(k, "void_bg") == 0 && parse_hex_rgb(v, &ov_void)) has_void = true;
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

  if (has_preset && strcasecmp(preset, "custom") != 0) {
    apply_palette_preset(c, preset);
  }
  if (has_void) c->void_bg = ov_void;
  if (has_surf) c->surface_bg = ov_surf;
  if (has_panel) c->panel_bg = ov_panel;
  if (has_border) c->border_col = ov_border;
  if (has_acc) c->accent = ov_acc;
  if (has_sec) c->sec = ov_sec;
  if (has_text) c->text = ov_text;
  if (has_muted) c->muted = ov_muted;
}

/* Strip HTML/Pango tags, decode basic entities, reject C0/C1 controls, and preserve valid UTF-8 */
static void sanitize_notif_text(const char *src, char *dst, size_t cap, bool allow_newlines) {
  if (!dst || cap == 0) return;
  dst[0] = '\0';
  if (!src) return;

  size_t out = 0;
  for (const unsigned char *p = (const unsigned char *)src; *p && out + 1 < cap; ) {
    if (*p == '<') {
      /* strip <...> only when it looks like a tag AND a matching '>' exists ahead;
         a bare '<' in plain text ("Temp < 60C") is emitted literally */
      const unsigned char *after = p + 1;
      bool tag_start = (isalpha((unsigned char)*after) != 0) || *after == '/' ||
                       *after == '!' || *after == '?';
      const unsigned char *close = NULL;
      if (tag_start) {
        close = (const unsigned char *)strchr((const char *)after, '>');
      }
      if (close) { p = close + 1; continue; }
      /* no matching '>': emit '<' literally */
    }
    unsigned char u = *p;
    if (u == '&') {
      const char *cp = (const char *)p;
      char rep = 0;
      size_t adv = 0;
      if (strncmp(cp, "&amp;", 5) == 0) { rep = '&'; adv = 5; }
      else if (strncmp(cp, "&lt;", 4) == 0) { rep = '<'; adv = 4; }
      else if (strncmp(cp, "&gt;", 4) == 0) { rep = '>'; adv = 4; }
      else if (strncmp(cp, "&quot;", 6) == 0) { rep = '"'; adv = 6; }
      else if (strncmp(cp, "&apos;", 6) == 0) { rep = '\''; adv = 6; }
      else if (strncmp(cp, "&#39;", 5) == 0) { rep = '\''; adv = 5; }
      if (adv > 0) {
        dst[out++] = rep;
        p += adv;
        continue;
      }
    }
    if (u == '\n' || u == '\r') {
      dst[out++] = (allow_newlines && u == '\n') ? '\n' : ' ';
      p++;
    } else if (u == '\t') {
      dst[out++] = ' ';
      p++;
    } else if (u < 0x20u || u == 0x7Fu) {
      p++;
    } else if (u < 0x80u) {
      dst[out++] = (char)u;
      p++;
    } else {
      /* Validate multi-byte UTF-8 sequence and reject C1 controls (U+0080..U+009F) */
      size_t seq_len = 0;
      uint32_t cp_val = 0;
      if ((u & 0xE0u) == 0xC0u && (p[1] & 0xC0u) == 0x80u) {
        seq_len = 2;
        cp_val = ((uint32_t)(u & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
        if (cp_val < 0x80u || (cp_val >= 0x80u && cp_val <= 0x9Fu)) seq_len = 0;
      } else if ((u & 0xF0u) == 0xE0u && (p[1] & 0xC0u) == 0x80u && (p[2] & 0xC0u) == 0x80u) {
        seq_len = 3;
        cp_val = ((uint32_t)(u & 0x0Fu) << 12) | ((uint32_t)(p[1] & 0x3Fu) << 6) | (uint32_t)(p[2] & 0x3Fu);
        if (cp_val < 0x800u || (cp_val >= 0xD800u && cp_val <= 0xDFFFu)) seq_len = 0;
      } else if ((u & 0xF8u) == 0xF0u && (p[1] & 0xC0u) == 0x80u &&
                 (p[2] & 0xC0u) == 0x80u && (p[3] & 0xC0u) == 0x80u) {
        seq_len = 4;
        cp_val = ((uint32_t)(u & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3Fu) << 12) |
                 ((uint32_t)(p[2] & 0x3Fu) << 6) | (uint32_t)(p[3] & 0x3Fu);
        if (cp_val < 0x10000u || cp_val > 0x10FFFFu) seq_len = 0;
      }
      if (seq_len == 0) {
        p++;
        continue;
      }
      if (out + seq_len >= cap) break;
      memcpy(dst + out, p, seq_len);
      out += seq_len;
      p += seq_len;
    }
  }
  dst[out] = '\0';
  trim_inplace(dst);
}

/* ---------- Notification Queue & D-Bus Signal Emitters ---------- */

static void emit_notification_closed(MnotifyApp *app, uint32_t id, uint32_t reason) {
  if (!app || !app->bus || id == 0) return;
  sd_bus_emit_signal(app->bus,
                     "/org/freedesktop/Notifications",
                     "org.freedesktop.Notifications",
                     "NotificationClosed",
                     "uu", id, reason);
}

static void emit_action_invoked(MnotifyApp *app, uint32_t id, const char *action_key) {
  if (!app || !app->bus || id == 0 || !action_key) return;
  sd_bus_emit_signal(app->bus,
                     "/org/freedesktop/Notifications",
                     "org.freedesktop.Notifications",
                     "ActionInvoked",
                     "us", id, action_key);
}

static void remove_item_at(MnotifyApp *app, int idx, uint32_t reason) {
  if (!app || idx < 0 || idx >= app->count) return;
  uint32_t id = app->items[idx].id;
  for (int j = idx; j + 1 < app->count; j++) {
    app->items[j] = app->items[j + 1];
  }
  app->count--;
  if (app->hover_idx >= app->count) app->hover_idx = -1;
  app->dirty = true;
  emit_notification_closed(app, id, reason);
}

static void dismiss_all(MnotifyApp *app, uint32_t reason) {
  while (app->count > 0) {
    remove_item_at(app, app->count - 1, reason);
  }
}

/* ---------- D-Bus org.freedesktop.Notifications v1.2 Methods ---------- */

static int dbus_get_capabilities(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)userdata;
  (void)ret_error;
  /* no notification history log is kept, so do NOT advertise "persistence" */
  return sd_bus_reply_method_return(m, "as", 2, "body", "actions");
}

static int dbus_get_server_info(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)userdata;
  (void)ret_error;
  return sd_bus_reply_method_return(m, "ssss", "mnotify", "ModernWM", MODERNWM_VERSION, "1.2");
}

static int dbus_close_notification(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)ret_error;
  MnotifyApp *app = (MnotifyApp *)userdata;
  uint32_t id = 0;
  int r = sd_bus_message_read(m, "u", &id);
  if (r < 0) return r;
  for (int i = 0; i < app->count; i++) {
    if (app->items[i].id == id) {
      remove_item_at(app, i, 3u);
      break;
    }
  }
  return sd_bus_reply_method_return(m, "");
}

static int dbus_notify(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)ret_error;
  MnotifyApp *app = (MnotifyApp *)userdata;
  const char *app_name = NULL;
  uint32_t replaces_id = 0;
  const char *app_icon = NULL;
  const char *summary = NULL;
  const char *body = NULL;

  int r = sd_bus_message_read(m, "susss", &app_name, &replaces_id, &app_icon, &summary, &body);
  if (r < 0) return r;

  /* Parse actions array (pairs of key, label) */
  bool has_default_action = false;
  r = sd_bus_message_enter_container(m, 'a', "s");
  if (r < 0) return r;
  int act_idx = 0;
  const char *act_str = NULL;
  while ((r = sd_bus_message_read(m, "s", &act_str)) > 0) {
    if ((act_idx % 2) == 0 && act_str && strcmp(act_str, "default") == 0) {
      has_default_action = true;
    }
    act_idx++;
  }
  if (r < 0) return r;
  r = sd_bus_message_exit_container(m);
  if (r < 0) return r;

  /* Parse hints dict a{sv} for urgency, OSD value (0..100), and synchronous tag */
  uint8_t urgency = 1;
  bool has_value = false;
  int value_pct = 0;
  char sync_tag[64] = "";
  r = sd_bus_message_enter_container(m, 'a', "{sv}");
  if (r < 0) return r;
  while ((r = sd_bus_message_enter_container(m, 'e', "sv")) > 0) {
    const char *hkey = NULL;
    r = sd_bus_message_read(m, "s", &hkey);
    if (r < 0) return r;
    const char *contents = NULL;
    if (hkey && strcmp(hkey, "urgency") == 0 &&
        sd_bus_message_peek_type(m, NULL, &contents) > 0 && contents) {
      if (strcmp(contents, "y") == 0) {
        uint8_t u = 1;
        if (sd_bus_message_enter_container(m, 'v', "y") >= 0) {
          if (sd_bus_message_read(m, "y", &u) >= 0 && u <= 2) urgency = u;
          sd_bus_message_exit_container(m);
        }
      } else if (strcmp(contents, "i") == 0) {
        int32_t u = 1;
        if (sd_bus_message_enter_container(m, 'v', "i") >= 0) {
          if (sd_bus_message_read(m, "i", &u) >= 0 && u >= 0 && u <= 2) urgency = (uint8_t)u;
          sd_bus_message_exit_container(m);
        }
      } else {
        sd_bus_message_skip(m, "v");
      }
    } else if (hkey && strcmp(hkey, "value") == 0 &&
               sd_bus_message_peek_type(m, NULL, &contents) > 0 && contents) {
      if (strcmp(contents, "i") == 0) {
        int32_t v = 0;
        if (sd_bus_message_enter_container(m, 'v', "i") >= 0) {
          if (sd_bus_message_read(m, "i", &v) >= 0) {
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            value_pct = (int)v;
            has_value = true;
          }
          sd_bus_message_exit_container(m);
        }
      } else if (strcmp(contents, "u") == 0) {
        uint32_t v = 0;
        if (sd_bus_message_enter_container(m, 'v', "u") >= 0) {
          if (sd_bus_message_read(m, "u", &v) >= 0) {
            if (v > 100u) v = 100u;
            value_pct = (int)v;
            has_value = true;
          }
          sd_bus_message_exit_container(m);
        }
      } else {
        sd_bus_message_skip(m, "v");
      }
    } else if (hkey &&
               (strcmp(hkey, "x-canonical-private-synchronous") == 0 ||
                strcmp(hkey, "synchronous") == 0) &&
               sd_bus_message_peek_type(m, NULL, &contents) > 0 && contents &&
               strcmp(contents, "s") == 0) {
      if (sd_bus_message_enter_container(m, 'v', "s") >= 0) {
        const char *sv = NULL;
        if (sd_bus_message_read(m, "s", &sv) >= 0 && sv) {
          sanitize_notif_text(sv, sync_tag, sizeof(sync_tag), false);
        }
        sd_bus_message_exit_container(m);
      }
    } else {
      sd_bus_message_skip(m, "v");
    }
    r = sd_bus_message_exit_container(m);
    if (r < 0) return r;
  }
  if (r < 0) return r;
  r = sd_bus_message_exit_container(m);
  if (r < 0) return r;

  int32_t expire_timeout = -1;
  r = sd_bus_message_read(m, "i", &expire_timeout);
  if (r < 0) return r;

  /* Locate replacement slot (by replaces_id or synchronous OSD tag) or allocate new slot */
  int slot = -1;
  uint32_t id = 0;
  if (replaces_id != 0) {
    for (int i = 0; i < app->count; i++) {
      if (app->items[i].id == replaces_id) {
        slot = i;
        id = replaces_id;
        break;
      }
    }
  }
  if (slot < 0 && sync_tag[0]) {
    for (int i = 0; i < app->count; i++) {
      if (app->items[i].sync_tag[0] && strcmp(app->items[i].sync_tag, sync_tag) == 0) {
        slot = i;
        id = app->items[i].id;
        break;
      }
    }
  }
  if (slot < 0) {
    if (app->count >= MNOTIFY_MAX_VISIBLE) {
      int evict = app->count - 1;
      for (int i = app->count - 1; i >= 0; i--) {
        if (app->items[i].urgency < 2) {
          evict = i;
          break;
        }
      }
      remove_item_at(app, evict, 4u);
    }
    /* Insert newest notification at top (index 0) */
    for (int j = app->count; j > 0; j--) {
      app->items[j] = app->items[j - 1];
    }
    app->count++;
    slot = 0;
    if (app->next_id == 0) app->next_id = 1;
    id = app->next_id++;
  }

  MnotifyItem *it = &app->items[slot];
  memset(it, 0, sizeof(*it));
  it->id = id;
  sanitize_notif_text(app_name, it->app_name, sizeof(it->app_name), false);
  sanitize_notif_text(summary, it->summary, sizeof(it->summary), false);
  sanitize_notif_text(body, it->body, sizeof(it->body), true);
  if (!it->summary[0] && it->app_name[0]) {
    modernwm_safe_copy(it->summary, sizeof(it->summary), it->app_name);
  }
  if (!it->summary[0]) {
    modernwm_safe_copy(it->summary, sizeof(it->summary), "Notification");
  }
  it->urgency = urgency;
  it->has_default_action = has_default_action;
  it->has_value = has_value;
  it->value_pct = value_pct;
  modernwm_safe_copy(it->sync_tag, sizeof(it->sync_tag), sync_tag);
  it->created_ms = now_ms();

  if (expire_timeout == 0) {
    it->timeout_ms = 0;
    it->expire_at_ms = 0;
  } else if (expire_timeout > 0) {
    int clamped = expire_timeout < 1000 ? 1000 : (expire_timeout > 60000 ? 60000 : expire_timeout);
    it->timeout_ms = clamped;
    it->expire_at_ms = it->created_ms + (long long)clamped;
  } else {
    int def_ms = (urgency == 2) ? MNOTIFY_CRITICAL_TIMEOUT_MS : MNOTIFY_DEFAULT_TIMEOUT_MS;
    it->timeout_ms = def_ms;
    it->expire_at_ms = it->created_ms + (long long)def_ms;
  }

  app->dirty = true;
  return sd_bus_reply_method_return(m, "u", id);
}

static const sd_bus_vtable k_notify_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("GetCapabilities", "", "as", dbus_get_capabilities, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Notify", "susssasa{sv}i", "u", dbus_notify, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CloseNotification", "u", "", dbus_close_notification, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetServerInformation", "", "ssss", dbus_get_server_info, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("NotificationClosed", "uu", 0),
    SD_BUS_SIGNAL("ActionInvoked", "us", 0),
    SD_BUS_VTABLE_END
};

/* ---------- Pango helpers: persistent measurement ctx + cached fonts ---------- */

/* small cache of reusable PangoFontDescription (never freed per call) */
#define MNOTIFY_FONT_CACHE_MAX 16
static PangoFontDescription *g_font_cache[MNOTIFY_FONT_CACHE_MAX];
static char g_font_cache_name[MNOTIFY_FONT_CACHE_MAX][64];
static int g_font_cache_count;

static PangoFontDescription *cached_font_desc(const char *font_str) {
  if (!font_str) font_str = "Sans 10";
  for (int i = 0; i < g_font_cache_count; i++) {
    if (strcmp(g_font_cache_name[i], font_str) == 0) return g_font_cache[i];
  }
  PangoFontDescription *desc = pango_font_description_from_string(font_str);
  if (!desc) return NULL; /* NULL-checked by callers */
  if (g_font_cache_count < MNOTIFY_FONT_CACHE_MAX) {
    modernwm_safe_copy(g_font_cache_name[g_font_cache_count],
                       sizeof(g_font_cache_name[0]), font_str);
    g_font_cache[g_font_cache_count++] = desc;
  } /* else: return uncached; caller does not free */
  return desc;
}

/* reuse a persistent measurement context (1x1 surface + cairo + layout) */
static cairo_surface_t *g_meas_surf;
static cairo_t *g_meas_cr;
static PangoLayout *g_meas_layout;
static int g_meas_ready = -1; /* -1 = untried, 0 = failed, 1 = ok */

static PangoLayout *measure_layout(void) {
  if (g_meas_ready == 0) return NULL;
  if (g_meas_ready < 0) {
    g_meas_ready = 0;
    g_meas_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 1, 1);
    if (!g_meas_surf || cairo_surface_status(g_meas_surf) != CAIRO_STATUS_SUCCESS) return NULL;
    g_meas_cr = cairo_create(g_meas_surf);
    if (!g_meas_cr || cairo_status(g_meas_cr) != CAIRO_STATUS_SUCCESS) return NULL;
    g_meas_layout = pango_cairo_create_layout(g_meas_cr);
    if (!g_meas_layout) return NULL; /* NULL-checked */
    g_meas_ready = 1;
  }
  return g_meas_layout;
}

/* ---------- Wayland Layer-Shell Surface & Cairo/Pango Rendering ---------- */

static int create_shm_file(size_t size) {
  int fd = (int)syscall(SYS_memfd_create, "mnotify-shm", MFD_CLOEXEC);
  if (fd < 0) {
    /* prefer $XDG_RUNTIME_DIR; atomic O_CLOEXEC via mkostemp */
    char tmpl[512];
    const char *dir = getenv("XDG_RUNTIME_DIR");
    if (!dir || !dir[0]) dir = "/tmp";
    snprintf(tmpl, sizeof(tmpl), "%.460s/mnotify-shm-XXXXXX", dir);
    fd = mkostemp(tmpl, O_CLOEXEC);
    if (fd >= 0) unlink(tmpl);
  }
  if (fd < 0) return -1;
  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
  if (r > w * 0.5) r = w * 0.5;
  if (r > h * 0.5) r = h * 0.5;
  if (r < 0.0) r = 0.0;
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0);
  cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI * 0.5);
  cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
  cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
  cairo_close_path(cr);
}

static int measure_text_height(const char *font_str, const char *text, int max_w, int max_lines) {
  if (!text || !text[0]) return 0;
  PangoLayout *layout = measure_layout(); /* persistent; NULL-checked */
  if (!layout) return 0;
  PangoFontDescription *desc = cached_font_desc(font_str); /* cached; NULL-checked */
  if (desc) pango_layout_set_font_description(layout, desc);
  pango_layout_set_width(layout, max_w * PANGO_SCALE);
  pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
  pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
  pango_layout_set_height(layout, -max_lines);
  pango_layout_set_text(layout, text, -1);
  int tw = 0, th = 0;
  pango_layout_get_pixel_size(layout, &tw, &th);
  return th; /* layout/surface are reused; not destroyed per call */
}

static int compute_stack_layout(MnotifyApp *app) {
  int y = 0;
  int text_w = MNOTIFY_CARD_W - (MNOTIFY_PAD_X * 2) - 10;
  for (int i = 0; i < app->count; i++) {
    MnotifyItem *it = &app->items[i];
    int app_h = it->app_name[0] ? 15 : 0;
    int sum_h = measure_text_height("Plus Jakarta Sans Bold 10.5", it->summary, text_w, 2);
    int body_h = it->body[0] ? measure_text_height("Plus Jakarta Sans 9.5", it->body, text_w, 4) : 0;
    int bar_h = it->has_value ? 16 : 0;
    int h = MNOTIFY_PAD_Y * 2 + app_h + sum_h + (body_h > 0 ? (4 + body_h) : 0) + bar_h + 6;
    if (h < 58) h = 58;
    if (h > 206) h = 206;
    it->card_y = y;
    it->card_h = h;
    y += h + MNOTIFY_CARD_GAP;
  }
  if (y > MNOTIFY_CARD_GAP) y -= MNOTIFY_CARD_GAP;
  return y;
}

static void destroy_overlay_surface(MnotifyApp *app) {
  if (app->layer_surface) {
    zwlr_layer_surface_v1_destroy(app->layer_surface);
    app->layer_surface = NULL;
  }
  if (app->surface) {
    wl_surface_destroy(app->surface);
    app->surface = NULL;
  }
  app->surface_mapped = false;
  app->surface_configured = false;
  app->surface_w = 0;
  app->surface_h = 0;
  app->target_h = 0;
  app->last_top_margin = -1;
  app->ptr_inside = false;
  app->hover_idx = -1;
}

static void buffer_release(void *data, struct wl_buffer *buffer) {
  (void)data;
  wl_buffer_destroy(buffer);
}

static const struct wl_buffer_listener k_buf_listener = {
    .release = buffer_release,
};

static void render_toasts(MnotifyApp *app) {
  if (!app->surface_configured || !app->surface || !app->shm ||
      app->surface_w <= 0 || app->surface_h <= 0 || app->count <= 0) {
    return;
  }

  int w = app->surface_w;
  int h = app->surface_h;
  /* validate compositor-supplied dims: no signed overflow, bounded shm size */
  if (w <= 0 || h <= 0) return;
  if ((int64_t)w > INT32_MAX / 4) return;             /* stride = w*4 fits int32 */
  if ((uint64_t)(uint32_t)w * 4u > (uint64_t)INT32_MAX) return;
  if ((uint64_t)(uint32_t)w * 4u * (uint64_t)(uint32_t)h > (uint64_t)INT32_MAX) return;
  if (w > 32767 || h > 32767) return;                 /* sane surface bound */
  int stride = w * 4;
  size_t size = (size_t)stride * (size_t)h;
  if (stride <= 0 || size / (size_t)stride != (size_t)h) return;
  int fd = create_shm_file(size);
  if (fd < 0) return;

  void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    close(fd);
    return;
  }
  memset(data, 0, size);

  cairo_surface_t *surf = cairo_image_surface_create_for_data(
      (unsigned char *)data, CAIRO_FORMAT_ARGB32, w, h, stride);
  if (!surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) { /* checked */
    if (surf) cairo_surface_destroy(surf);
    munmap(data, size); close(fd); return;
  }
  cairo_t *cr = cairo_create(surf);
  if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) { /* checked */
    if (cr) cairo_destroy(cr);
    cairo_surface_destroy(surf); munmap(data, size); close(fd); return;
  }

  /* Transparent canvas */
  cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
  cairo_paint(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

  PangoLayout *layout = pango_cairo_create_layout(cr); /* NULL-checked; reused for all cards */
  if (!layout) { cairo_destroy(cr); cairo_surface_destroy(surf); munmap(data, size); close(fd); return; }

  long long t_now = now_ms();
  double rad = (double)(app->cfg.rounding > 0 ? app->cfg.rounding : 10);
  int text_w = MNOTIFY_CARD_W - (MNOTIFY_PAD_X * 2) - 10;

  for (int i = 0; i < app->count; i++) {
    MnotifyItem *it = &app->items[i];
    double cx = 0.0;
    double cy = (double)it->card_y;
    double cw = (double)w;
    double ch = (double)it->card_h;
    bool hovered = (app->ptr_inside && app->hover_idx == i);

    MnotifyRgb stripe = app->cfg.accent;
    if (it->urgency == 0) stripe = app->cfg.muted;
    else if (it->urgency == 2) stripe = (MnotifyRgb){0.98, 0.44, 0.52};

    /* Card background */
    rounded_rect(cr, cx + 1.0, cy + 1.0, cw - 2.0, ch - 2.0, rad);
    if (hovered) {
      cairo_set_source_rgba(cr, app->cfg.panel_bg.r, app->cfg.panel_bg.g,
                            app->cfg.panel_bg.b, 0.96);
    } else {
      cairo_set_source_rgba(cr, app->cfg.surface_bg.r, app->cfg.surface_bg.g,
                            app->cfg.surface_bg.b, 0.94);
    }
    cairo_fill(cr);

    /* Left urgency accent stripe clipped inside card */
    cairo_save(cr);
    rounded_rect(cr, cx + 1.0, cy + 1.0, cw - 2.0, ch - 2.0, rad);
    cairo_clip(cr);
    cairo_set_source_rgba(cr, stripe.r, stripe.g, stripe.b, 0.95);
    cairo_rectangle(cr, cx + 1.0, cy + 1.0, 4.0, ch - 2.0);
    cairo_fill(cr);

    /* Subtle expiration progress bar at bottom edge.
       width is quantized to whole pixels (see render gating in main loop) */
    if (it->expire_at_ms > 0 && it->timeout_ms > 0) {
      double rem = (double)(it->expire_at_ms - t_now) / (double)it->timeout_ms;
      if (rem < 0.0) rem = 0.0;
      if (rem > 1.0) rem = 1.0;
      cairo_set_source_rgba(cr, stripe.r, stripe.g, stripe.b, 0.55);
      cairo_rectangle(cr, cx + 5.0, cy + ch - 3.5, (cw - 6.0) * rem, 2.5);
      cairo_fill(cr);
    }
    cairo_restore(cr);

    /* Outer border */
    rounded_rect(cr, cx + 1.0, cy + 1.0, cw - 2.0, ch - 2.0, rad);
    cairo_set_source_rgba(cr,
                          hovered ? stripe.r : app->cfg.border_col.r,
                          hovered ? stripe.g : app->cfg.border_col.g,
                          hovered ? stripe.b : app->cfg.border_col.b,
                          hovered ? 0.95 : 0.85);
    cairo_set_line_width(cr, app->cfg.border_size > 0 ? (double)app->cfg.border_size : 1.5);
    cairo_stroke(cr);

    /* Text content (strictly plain text via pango_layout_set_text) */
    double ty = cy + MNOTIFY_PAD_Y;
    double tx = cx + MNOTIFY_PAD_X + 6.0;

    if (it->app_name[0]) {
      PangoFontDescription *ad = cached_font_desc("JetBrains Mono Bold 8");
      if (ad) pango_layout_set_font_description(layout, ad);
      pango_layout_set_width(layout, text_w * PANGO_SCALE);
      pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
      pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
      pango_layout_set_height(layout, -1);
      pango_layout_set_text(layout, it->app_name, -1);
      cairo_set_source_rgba(cr, stripe.r, stripe.g, stripe.b, 0.92);
      cairo_move_to(cr, tx, ty);
      pango_cairo_show_layout(cr, layout);
      ty += 15.0;
    }

    {
      PangoFontDescription *sd = cached_font_desc("Plus Jakarta Sans Bold 10.5");
      if (sd) pango_layout_set_font_description(layout, sd);
      pango_layout_set_width(layout, text_w * PANGO_SCALE);
      pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
      pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
      pango_layout_set_height(layout, -2);
      pango_layout_set_text(layout, it->summary, -1);
      int sw = 0, sh = 0;
      pango_layout_get_pixel_size(layout, &sw, &sh);
      cairo_set_source_rgba(cr, app->cfg.text.r, app->cfg.text.g, app->cfg.text.b, 0.98);
      cairo_move_to(cr, tx, ty);
      pango_cairo_show_layout(cr, layout);
      ty += (double)sh + 4.0;
    }

    if (it->body[0]) {
      PangoFontDescription *bd = cached_font_desc("Plus Jakarta Sans 9.5");
      if (bd) pango_layout_set_font_description(layout, bd);
      pango_layout_set_width(layout, text_w * PANGO_SCALE);
      pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
      pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
      pango_layout_set_height(layout, -4);
      pango_layout_set_text(layout, it->body, -1);
      int bw = 0, bh = 0;
      pango_layout_get_pixel_size(layout, &bw, &bh);
      cairo_set_source_rgba(cr, app->cfg.muted.r, app->cfg.muted.g, app->cfg.muted.b, 0.94);
      cairo_move_to(cr, tx, ty);
      pango_cairo_show_layout(cr, layout);
      ty += (double)bh + 6.0;
    }

    if (it->has_value) {
      double bar_w = (double)text_w - 40.0;
      if (bar_w < 60.0) bar_w = 60.0;
      double bar_h = 6.0;
      double bar_y = ty + 3.0;
      double frac = (double)it->value_pct / 100.0;
      if (frac < 0.0) frac = 0.0;
      if (frac > 1.0) frac = 1.0;

      rounded_rect(cr, tx, bar_y, bar_w, bar_h, 3.0);
      cairo_set_source_rgba(cr, app->cfg.void_bg.r, app->cfg.void_bg.g, app->cfg.void_bg.b, 0.90);
      cairo_fill(cr);

      if (frac > 0.005) {
        rounded_rect(cr, tx, bar_y, bar_w * frac, bar_h, 3.0);
        cairo_set_source_rgba(cr, stripe.r, stripe.g, stripe.b, 0.96);
        cairo_fill(cr);
      }

      char pct_str[16];
      snprintf(pct_str, sizeof(pct_str), "%d%%", it->value_pct);
      PangoFontDescription *pd = cached_font_desc("JetBrains Mono Bold 8");
      if (pd) pango_layout_set_font_description(layout, pd);
      pango_layout_set_width(layout, -1);
      pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
      pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_NONE);
      pango_layout_set_height(layout, -1);
      pango_layout_set_text(layout, pct_str, -1);
      cairo_set_source_rgba(cr, app->cfg.text.r, app->cfg.text.g, app->cfg.text.b, 0.92);
      cairo_move_to(cr, tx + bar_w + 8.0, ty);
      pango_cairo_show_layout(cr, layout);
    }
  }

  g_object_unref(layout); /* reused layout released once */
  cairo_destroy(cr);
  cairo_surface_flush(surf);
  cairo_surface_destroy(surf);
  munmap(data, size);

  struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size); /* size validated <= INT32_MAX */
  close(fd);
  if (!pool) return;
  struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  if (!buf) return;

  wl_buffer_add_listener(buf, &k_buf_listener, NULL);
  wl_surface_attach(app->surface, buf, 0, 0);
  wl_surface_damage_buffer(app->surface, 0, 0, w, h);
  wl_surface_commit(app->surface);
  app->dirty = false;
}

static void layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                            uint32_t serial, uint32_t width, uint32_t height) {
  MnotifyApp *app = (MnotifyApp *)data;
  /* clamp compositor-supplied dims to sane bounds before int conversion */
  app->surface_w = (width > 0) ? (int)(width > 32767u ? 32767u : width) : MNOTIFY_CARD_W;
  app->surface_h = (height > 0) ? (int)(height > 32767u ? 32767u : height)
                                : (app->target_h > 0 ? app->target_h : 64);
  app->surface_configured = true;
  zwlr_layer_surface_v1_ack_configure(ls, serial);
  render_toasts(app);
}

static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
  (void)ls;
  MnotifyApp *app = (MnotifyApp *)data;
  destroy_overlay_surface(app);
}

static const struct zwlr_layer_surface_v1_listener k_layer_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
};

static void sync_overlay_surface(MnotifyApp *app) {
  if (app->count <= 0) {
    if (app->surface_mapped) {
      destroy_overlay_surface(app);
    }
    app->dirty = false;
    return;
  }
  if (!app->compositor || !app->layer_shell) return;

  int total_h = compute_stack_layout(app);
  if (total_h < 58) total_h = 58;
  int top_margin = (app->cfg.bar_enabled && !app->cfg.bar_bottom) ? 54 : 14;

  if (!app->surface_mapped) {
    app->surface = wl_compositor_create_surface(app->compositor);
    if (!app->surface) return;
    app->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
        app->layer_shell, app->surface, NULL,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "mnotify");
    if (!app->layer_surface) {
      wl_surface_destroy(app->surface);
      app->surface = NULL;
      return;
    }
    zwlr_layer_surface_v1_set_anchor(
        app->layer_surface,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_margin(app->layer_surface, top_margin, 14, 14, 14);
    zwlr_layer_surface_v1_set_exclusive_zone(app->layer_surface, 0);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        app->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
    zwlr_layer_surface_v1_set_size(app->layer_surface, MNOTIFY_CARD_W, (uint32_t)total_h);
    zwlr_layer_surface_v1_add_listener(app->layer_surface, &k_layer_listener, app);
    app->target_h = total_h;
    app->last_top_margin = top_margin;
    app->surface_mapped = true;
    app->surface_configured = false;
    wl_surface_commit(app->surface);
  } else if (total_h != app->target_h || top_margin != app->last_top_margin) {
    app->target_h = total_h;
    app->last_top_margin = top_margin;
    zwlr_layer_surface_v1_set_margin(app->layer_surface, top_margin, 14, 14, 14);
    zwlr_layer_surface_v1_set_size(app->layer_surface, MNOTIFY_CARD_W, (uint32_t)total_h);
    wl_surface_commit(app->surface);
  } else if (app->dirty && app->surface_configured) {
    render_toasts(app);
  }
}

/* ---------- Pointer Interaction (Click to Dismiss / Invoke Default Action) ---------- */

static int hit_test_item(const MnotifyApp *app, double y) {
  for (int i = 0; i < app->count; i++) {
    if (y >= (double)app->items[i].card_y &&
        y <= (double)(app->items[i].card_y + app->items[i].card_h)) {
      return i;
    }
  }
  return -1;
}

static void ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                      struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
  (void)ptr;
  (void)serial;
  MnotifyApp *app = (MnotifyApp *)data;
  if (surface != app->surface) return;
  app->ptr_inside = true;
  app->ptr_x = wl_fixed_to_double(sx);
  app->ptr_y = wl_fixed_to_double(sy);
  app->hover_idx = hit_test_item(app, app->ptr_y);
  app->dirty = true;
}

static void ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                      struct wl_surface *surface) {
  (void)ptr;
  (void)serial;
  (void)surface;
  MnotifyApp *app = (MnotifyApp *)data;
  app->ptr_inside = false;
  app->hover_idx = -1;
  app->dirty = true;
}

static void ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time_ms,
                       wl_fixed_t sx, wl_fixed_t sy) {
  (void)ptr;
  (void)time_ms;
  MnotifyApp *app = (MnotifyApp *)data;
  app->ptr_x = wl_fixed_to_double(sx);
  app->ptr_y = wl_fixed_to_double(sy);
  int idx = hit_test_item(app, app->ptr_y);
  if (idx != app->hover_idx) {
    app->hover_idx = idx;
    app->dirty = true;
  }
}

static void ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                       uint32_t time_ms, uint32_t button, uint32_t state) {
  (void)ptr;
  (void)serial;
  (void)time_ms;
  MnotifyApp *app = (MnotifyApp *)data;
  if (state != WL_POINTER_BUTTON_STATE_PRESSED || !app->ptr_inside) return;

  if (button == BTN_RIGHT) {
    dismiss_all(app, 2u);
    return;
  }
  if (button == BTN_LEFT) {
    int idx = hit_test_item(app, app->ptr_y);
    if (idx >= 0 && idx < app->count) {
      if (app->items[idx].has_default_action) {
        emit_action_invoked(app, app->items[idx].id, "default");
      }
      remove_item_at(app, idx, 2u);
    }
  }
}

static void ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time_ms,
                     uint32_t axis, wl_fixed_t value) {
  (void)data; (void)ptr; (void)time_ms; (void)axis; (void)value;
}

static void ptr_frame(void *data, struct wl_pointer *ptr) {
  (void)data; (void)ptr;
}

static void ptr_axis_source(void *data, struct wl_pointer *ptr, uint32_t src) {
  (void)data; (void)ptr; (void)src;
}

static void ptr_axis_stop(void *data, struct wl_pointer *ptr, uint32_t time_ms, uint32_t axis) {
  (void)data; (void)ptr; (void)time_ms; (void)axis;
}

static void ptr_axis_discrete(void *data, struct wl_pointer *ptr, uint32_t axis, int32_t discrete) {
  (void)data; (void)ptr; (void)axis; (void)discrete;
}

static const struct wl_pointer_listener k_ptr_listener = {
    .enter = ptr_enter,
    .leave = ptr_leave,
    .motion = ptr_motion,
    .button = ptr_button,
    .axis = ptr_axis,
    .frame = ptr_frame,
    .axis_source = ptr_axis_source,
    .axis_stop = ptr_axis_stop,
    .axis_discrete = ptr_axis_discrete,
};

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
  MnotifyApp *app = (MnotifyApp *)data;
  bool has_ptr = (caps & WL_SEAT_CAPABILITY_POINTER) != 0;
  if (has_ptr && !app->pointer) {
    app->pointer = wl_seat_get_pointer(seat);
    if (app->pointer) wl_pointer_add_listener(app->pointer, &k_ptr_listener, app); /* checked */
  } else if (!has_ptr && app->pointer) {
    wl_pointer_destroy(app->pointer);
    app->pointer = NULL;
  }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
  (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener k_seat_listener = {
    .capabilities = seat_capabilities,
    .name = seat_name,
};

static void registry_global(void *data, struct wl_registry *reg, uint32_t name,
                            const char *interface, uint32_t version) {
  MnotifyApp *app = (MnotifyApp *)data;
  /* ignore duplicate singleton globals */
  if (strcmp(interface, wl_compositor_interface.name) == 0 && !app->compositor) {
    app->compositor = wl_registry_bind(reg, name, &wl_compositor_interface,
                                       version < 4 ? version : 4);
  } else if (strcmp(interface, wl_shm_interface.name) == 0 && !app->shm) {
    app->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
  } else if (strcmp(interface, wl_seat_interface.name) == 0 && !app->seat) {
    app->seat = wl_registry_bind(reg, name, &wl_seat_interface, version < 5 ? version : 5);
    if (app->seat) wl_seat_add_listener(app->seat, &k_seat_listener, app);
  } else if (strcmp(interface, zwlr_layer_shell_v1_interface.name) == 0 && !app->layer_shell) {
    app->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
  }
}

static void registry_global_remove(void *data, struct wl_registry *reg, uint32_t name) {
  (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener k_registry_listener = {
    .global = registry_global,
    .global_remove = registry_global_remove,
};

static void print_usage(void) {
  printf("Usage:\n"
         "  mnotify                              Run ModernWM Wayland notification daemon\n"
         "  mnotify --send SUMMARY [BODY] [OPT]  Send a desktop notification over D-Bus\n\n"
         "Options for --send:\n"
         "  -a, --app NAME       Application name (default: ModernWM)\n"
         "  -t, --timeout MS     Expire timeout in milliseconds (default: 4000)\n"
         "  -u, --urgency LEVEL  low | normal | critical (default: normal)\n"
         "  -i, --icon NAME      Optional icon name\n"
         "  -r, --replace ID     Replace existing notification ID\n"
         "  -V, --value PCT      Optional OSD progress bar value (0-100)\n"
         "  -s, --sync TAG       Replace existing toast matching synchronous tag\n"
         "  -h, --help           Show this help\n"
         "  -v, --version        Show version\n");
}

/* validated numeric CLI parse: endptr + errno; usage error on invalid numbers */
static bool parse_cli_int(const char *arg, long *out) {
  if (!arg || !arg[0]) return false;
  errno = 0;
  char *end = NULL;
  long v = strtol(arg, &end, 10);
  if (errno == ERANGE || !end || end == arg || *end != '\0') return false;
  *out = v;
  return true;
}

static bool parse_cli_uint(const char *arg, unsigned long *out) {
  if (!arg || !arg[0]) return false;
  errno = 0;
  char *end = NULL;
  unsigned long v = strtoul(arg, &end, 10);
  if (errno == ERANGE || !end || end == arg || *end != '\0') return false;
  *out = v;
  return true;
}

static int run_send_cli(int argc, char **argv) {
  const char *app_name = "ModernWM";
  const char *icon_name = "";
  const char *summary = NULL;
  const char *body = "";
  const char *sync_tag = NULL;
  int32_t timeout_ms = 4000;
  uint32_t replace_id = 0;
  uint8_t urgency = 1; /* normal */
  bool has_value = false;
  int32_t value_pct = 0;

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "--send") == 0) continue;
    if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
      print_usage();
      return 0;
    } else if ((strcmp(a, "-a") == 0 || strcmp(a, "--app") == 0) && i + 1 < argc) {
      app_name = argv[++i];
    } else if ((strcmp(a, "-i") == 0 || strcmp(a, "--icon") == 0) && i + 1 < argc) {
      icon_name = argv[++i];
    } else if ((strcmp(a, "-t") == 0 || strcmp(a, "--timeout") == 0) && i + 1 < argc) {
      long v;
      if (!parse_cli_int(argv[++i], &v)) { /* invalid numbers -> usage error */
        fprintf(stderr, "[mnotify] Invalid numeric value for %s: %s\n", a, argv[i]);
        return 2;
      }
      timeout_ms = (int32_t)(v > INT32_MAX ? INT32_MAX : (v < INT32_MIN ? INT32_MIN : v));
    } else if ((strcmp(a, "-r") == 0 || strcmp(a, "--replace") == 0) && i + 1 < argc) {
      unsigned long v;
      if (!parse_cli_uint(argv[++i], &v)) {
        fprintf(stderr, "[mnotify] Invalid numeric value for %s: %s\n", a, argv[i]);
        return 2;
      }
      replace_id = (uint32_t)(v > UINT32_MAX ? UINT32_MAX : v);
    } else if ((strcmp(a, "-V") == 0 || strcmp(a, "--value") == 0) && i + 1 < argc) {
      long v;
      if (!parse_cli_int(argv[++i], &v)) {
        fprintf(stderr, "[mnotify] Invalid numeric value for %s: %s\n", a, argv[i]);
        return 2;
      }
      if (v < 0) v = 0;
      if (v > 100) v = 100;
      value_pct = (int32_t)v;
      has_value = true;
    } else if ((strcmp(a, "-s") == 0 || strcmp(a, "--sync") == 0) && i + 1 < argc) {
      sync_tag = argv[++i];
    } else if ((strcmp(a, "-u") == 0 || strcmp(a, "--urgency") == 0) && i + 1 < argc) {
      const char *u = argv[++i];
      if (strcmp(u, "low") == 0) urgency = 0;
      else if (strcmp(u, "critical") == 0) urgency = 2;
      else urgency = 1;
    } else if (a[0] == '-') {
      fprintf(stderr, "[mnotify] Unknown option: %s\n", a);
      return 2;
    } else if (!summary) {
      summary = a;
    } else if (body[0] == '\0') {
      body = a;
    }
  }

  if (!summary || !summary[0]) {
    fprintf(stderr, "[mnotify] --send requires at least a SUMMARY argument.\n");
    return 2;
  }

  sd_bus *bus = NULL;
  int r = sd_bus_default_user(&bus);
  if (r < 0) {
    fprintf(stderr, "[mnotify] Failed to connect to user D-Bus session: %s\n", strerror(-r));
    return 1;
  }

  sd_bus_message *msg = NULL;
  sd_bus_message *reply = NULL;
  sd_bus_error err = SD_BUS_ERROR_NULL;

  r = sd_bus_message_new_method_call(bus, &msg,
                                     "org.freedesktop.Notifications",
                                     "/org/freedesktop/Notifications",
                                     "org.freedesktop.Notifications",
                                     "Notify");
  if (r >= 0) r = sd_bus_message_append(msg, "susss", app_name, replace_id, icon_name, summary, body);
  if (r >= 0) r = sd_bus_message_open_container(msg, 'a', "s");
  if (r >= 0) r = sd_bus_message_close_container(msg);
  if (r >= 0) r = sd_bus_message_open_container(msg, 'a', "{sv}");
  if (r >= 0) {
    r = sd_bus_message_open_container(msg, 'e', "sv");
    if (r >= 0) r = sd_bus_message_append(msg, "s", "urgency");
    if (r >= 0) r = sd_bus_message_open_container(msg, 'v', "y");
    if (r >= 0) r = sd_bus_message_append(msg, "y", urgency);
    if (r >= 0) r = sd_bus_message_close_container(msg);
    if (r >= 0) r = sd_bus_message_close_container(msg);
  }
  if (r >= 0 && has_value) {
    r = sd_bus_message_open_container(msg, 'e', "sv");
    if (r >= 0) r = sd_bus_message_append(msg, "s", "value");
    if (r >= 0) r = sd_bus_message_open_container(msg, 'v', "i");
    if (r >= 0) r = sd_bus_message_append(msg, "i", value_pct);
    if (r >= 0) r = sd_bus_message_close_container(msg);
    if (r >= 0) r = sd_bus_message_close_container(msg);
  }
  if (r >= 0 && sync_tag && sync_tag[0]) {
    r = sd_bus_message_open_container(msg, 'e', "sv");
    if (r >= 0) r = sd_bus_message_append(msg, "s", "x-canonical-private-synchronous");
    if (r >= 0) r = sd_bus_message_open_container(msg, 'v', "s");
    if (r >= 0) r = sd_bus_message_append(msg, "s", sync_tag);
    if (r >= 0) r = sd_bus_message_close_container(msg);
    if (r >= 0) r = sd_bus_message_close_container(msg);
  }
  if (r >= 0) r = sd_bus_message_close_container(msg);
  if (r >= 0) r = sd_bus_message_append(msg, "i", timeout_ms);

  if (r >= 0) {
    r = sd_bus_call(bus, msg, 3000000ULL, &err, &reply);
  }
  if (r < 0) {
    fprintf(stderr, "[mnotify] Notify call failed: %s\n",
            err.message ? err.message : strerror(-r));
  } else {
    uint32_t nid = 0;
    if (sd_bus_message_read(reply, "u", &nid) >= 0) {
      printf("%u\n", nid);
    }
  }

  sd_bus_error_free(&err);
  if (reply) sd_bus_message_unref(reply);
  if (msg) sd_bus_message_unref(msg);
  sd_bus_unref(bus);
  return r < 0 ? 1 : 0;
}

int main(int argc, char **argv) {
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      print_usage();
      return 0;
    }
    if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--version") == 0) {
      printf("mnotify %s\n", MODERNWM_VERSION); /* lowercase -v; -V is --value in --send */
      return 0;
    }
    if (strcmp(argv[i], "--send") == 0) {
      return run_send_cli(argc, argv);
    }
  }

  /* sigaction without SA_RESTART so signals interrupt poll() immediately */
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = handle_term;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0; /* no SA_RESTART */
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  struct sigaction sa_usr2;
  memset(&sa_usr2, 0, sizeof(sa_usr2));
  sa_usr2.sa_handler = handle_usr2;
  sigemptyset(&sa_usr2.sa_mask);
  sa_usr2.sa_flags = 0;
  sigaction(SIGUSR2, &sa_usr2, NULL);

  struct sigaction sa_ign;
  memset(&sa_ign, 0, sizeof(sa_ign));
  sa_ign.sa_handler = SIG_IGN;
  sigemptyset(&sa_ign.sa_mask);
  sigaction(SIGPIPE, &sa_ign, NULL);

  MnotifyApp app;
  memset(&app, 0, sizeof(app));
  app.hover_idx = -1;
  app.last_top_margin = -1;
  app.next_id = 1;
  load_config(&app.cfg);

  int r = 0;
  int exit_code = 1;

  app.display = wl_display_connect(NULL);
  if (!app.display) {
    fprintf(stderr, "[mnotify] Failed to connect to Wayland display.\n");
    goto cleanup; /* nothing bound yet */
  }
  app.registry = wl_display_get_registry(app.display);
  if (app.registry) wl_registry_add_listener(app.registry, &k_registry_listener, &app);
  wl_display_roundtrip(app.display);
  wl_display_roundtrip(app.display);

  if (!app.compositor || !app.shm || !app.layer_shell) {
    fprintf(stderr, "[mnotify] Compositor does not expose wlr-layer-shell.\n");
    goto cleanup; /* release bound Wayland proxies */
  }

  r = sd_bus_default_user(&app.bus);
  if (r < 0) {
    fprintf(stderr, "[mnotify] Failed to connect to user D-Bus session: %s\n", strerror(-r));
    app.bus = NULL;
    goto cleanup; /* don't leak registry/compositor/shm/seat/pointer/layer_shell */
  }

  r = sd_bus_add_object_vtable(app.bus, &app.vtable_slot,
                               "/org/freedesktop/Notifications",
                               "org.freedesktop.Notifications",
                               k_notify_vtable, &app);
  if (r < 0) {
    fprintf(stderr, "[mnotify] Failed to register Notifications D-Bus vtable: %s\n", strerror(-r));
    goto cleanup;
  }

  r = sd_bus_request_name(app.bus, "org.freedesktop.Notifications", 0);
  if (r < 0) {
    fprintf(stderr, "[mnotify] Another notification daemon already owns org.freedesktop.Notifications (%s).\n",
            strerror(-r));
    goto cleanup;
  }

  int wl_fd = wl_display_get_fd(app.display);
  int bus_fd = sd_bus_get_fd(app.bus);
  if (wl_fd < 0 || bus_fd < 0) {
    fprintf(stderr, "[mnotify] Failed to obtain pollable Wayland/D-Bus file descriptors.\n");
    goto cleanup;
  }

  while (g_running) {
    if (g_reload_cfg) {
      g_reload_cfg = 0;
      load_config(&app.cfg);
      app.dirty = true;
    }

    /* Drain any queued D-Bus messages */
    int pr;
    while ((pr = sd_bus_process(app.bus, NULL)) > 0) {}
    if (pr < 0 || !sd_bus_is_open(app.bus)) break;

    /* Expire timed notifications */
    long long t_now = now_ms();
    bool has_timed = false;
    int bar_px = 0;
    for (int i = app.count - 1; i >= 0; i--) {
      if (app.items[i].expire_at_ms > 0) {
        if (t_now >= app.items[i].expire_at_ms) {
          remove_item_at(&app, i, 1u);
        } else {
          has_timed = true;
          /* compute current expiration progress-bar pixel width (whole pixels,
             matching render_toasts: (cw-6)*rem) */
          double rem = (double)(app.items[i].expire_at_ms - t_now) /
                       (double)(app.items[i].timeout_ms > 0 ? app.items[i].timeout_ms : 1);
          if (rem < 0.0) rem = 0.0;
          if (rem > 1.0) rem = 1.0;
          double bar_span = (double)(app.surface_w > 0 ? app.surface_w : MNOTIFY_CARD_W) - 6.0;
          if (bar_span < 0.0) bar_span = 0.0;
          bar_px += (int)(bar_span * rem);
        }
      }
    }
    /* redraw only when the progress bar pixel width actually changes */
    if (has_timed && bar_px != app.last_bar_px) {
      app.last_bar_px = bar_px;
      app.dirty = true;
    } else if (!has_timed) {
      app.last_bar_px = 0;
    }

    sync_overlay_surface(&app);
    sd_bus_flush(app.bus);

    while (wl_display_prepare_read(app.display) != 0) {
      wl_display_dispatch_pending(app.display);
    }
    int wl_flush = wl_display_flush(app.display);
    if (wl_flush < 0 && errno != EAGAIN) {
      wl_display_cancel_read(app.display);
      break;
    }

    struct pollfd pfds[2];
    pfds[0].fd = wl_fd;
    pfds[0].events = POLLIN;
    /* flush returned EAGAIN: also watch for writability to avoid stalling outbound commits */
    if (wl_flush < 0 && errno == EAGAIN) pfds[0].events |= POLLOUT;
    pfds[0].revents = 0;
    pfds[1].fd = bus_fd;
    pfds[1].events = (short)sd_bus_get_events(app.bus);
    pfds[1].revents = 0;

    /* fold sd_bus_get_timeout() into poll timeout; coarser redraw when timed */
    int timeout_ms = has_timed ? 100 : 1000;
    uint64_t bus_timeout_us = UINT64_MAX;
    if (sd_bus_get_timeout(app.bus, &bus_timeout_us) >= 0 && bus_timeout_us != UINT64_MAX) {
      long long bus_ms = (bus_timeout_us == 0) ? 0
                         : ((long long)(bus_timeout_us / 1000ULL) - now_ms());
      if (bus_ms < 0) bus_ms = 0;
      if (bus_ms < timeout_ms) timeout_ms = (int)bus_ms;
    }
    int pret = poll(pfds, 2, timeout_ms);
    if (pret < 0) {
      wl_display_cancel_read(app.display);
      if (errno == EINTR) continue;
      break;
    }

    if (pfds[0].revents & POLLIN) {
      if (wl_display_read_events(app.display) < 0) break;
      wl_display_dispatch_pending(app.display);
    } else {
      wl_display_cancel_read(app.display);
      if (pfds[0].revents & (POLLERR | POLLHUP)) break;
    }
    if (pfds[0].revents & POLLOUT) (void)wl_display_flush(app.display); /* flush on writability */

    if (pfds[1].revents & (POLLIN | POLLOUT | POLLHUP | POLLERR)) {
      while ((pr = sd_bus_process(app.bus, NULL)) > 0) {}
      if (pr < 0 || !sd_bus_is_open(app.bus)) break;
    }
  }

  exit_code = 0;

cleanup:
  /* unified teardown: every exit path releases all held resources */
  destroy_overlay_surface(&app);
  if (app.vtable_slot) { sd_bus_slot_unref(app.vtable_slot); app.vtable_slot = NULL; }
  if (app.bus) { sd_bus_unref(app.bus); app.bus = NULL; }
  if (app.pointer) { wl_pointer_destroy(app.pointer); app.pointer = NULL; }
  if (app.seat) { wl_seat_destroy(app.seat); app.seat = NULL; }
  if (app.layer_shell) { zwlr_layer_shell_v1_destroy(app.layer_shell); app.layer_shell = NULL; }
  if (app.shm) { wl_shm_destroy(app.shm); app.shm = NULL; }
  if (app.compositor) { wl_compositor_destroy(app.compositor); app.compositor = NULL; }
  if (app.registry) { wl_registry_destroy(app.registry); app.registry = NULL; }
  if (app.display) { wl_display_disconnect(app.display); app.display = NULL; }
  return exit_code;
}
