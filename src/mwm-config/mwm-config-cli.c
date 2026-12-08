#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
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
#include <termios.h>
#include <unistd.h>

#include "modernwm-common.h"
#include "mwm-config-cli.h"

/*
 * ModernWM Configuration (mwm-config-cli v0.1.0)
 * Copyright (c) 2026 ModernWM Contributors — MIT License
 *
 * Launches native Wayland + PangoCairo configurator window by default when
 * WAYLAND_DISPLAY is active, with full-viewport terminal TUI fallback (--cli),
 * plus built-in wallpaper setter CLI flags (--set-wallpaper, --wallpaper-mode,
 * --wallpaper-color, --get-wallpaper, --list-wallpapers).
 */

#define MAX_LINES 256
#define MAX_COLS 320
#define MAX_ROWS 140
#define FRAME_CAP (1024 * 1024)

/* ---------- Terminal 2D TrueColor Cell Framebuffer ---------- */

typedef struct {
  char utf8[16];
  Rgb fg;
  Rgb bg;
  bool bold;
  bool dim;
  bool is_cont;
} TermCell;

typedef struct {
  int cols;
  int rows;
  TermCell *cells;
} Canvas;

typedef struct {
  char *data;
  size_t len;
  size_t cap;
} StrBuf;

/* ---------- Retained Widget / Hitbox Model ---------- */

typedef enum {
  WK_LABEL = 0,
  WK_FRAME,
  WK_PALETTE_CARD,
  WK_TOGGLE_CARD,
  WK_SEGMENT_BTN,
  WK_SLIDER_CARD,
  WK_INPUT_BOX,
  WK_TRISTATE_BTN,
  WK_OPTNUM_BOX,
  WK_ACCENT_BTN,
  WK_DANGER_ICON_BTN,
  WK_INFO_BOX,
} WidgetKind;

typedef struct {
  int id;
  WidgetKind kind;
  bool focusable;
  int x, y, w, h;

  char label[96];
  char sublabel[128];
  char placeholder[96];
  Rgb card_bg;
  bool draw_border;

  bool *bptr;
  int *iptr;
  double *dptr;
  bool *has_ptr;
  bool is_int;
  double step;
  double minv;
  double maxv;

  char *sptr;
  size_t scap;

  TriState *tptr;
  const char *seg_val;
  int int_choice;
  int palette_idx;
  int rule_idx;
  bool is_add_rule;
  bool is_del_rule;
  int keybind_idx;
  bool is_add_keybind;
  bool is_del_keybind;
  bool is_lock_now;
  bool format_duration;
  bool show_passes_suffix;
  int *passes_ptr;
  bool is_hex_opt;
  bool is_palette_hex;
} Widget;

static volatile sig_atomic_t g_resized = 0;
static volatile sig_atomic_t g_quit_sig = 0;
static struct termios g_orig_termios;
static bool g_raw_active = false;
static char g_config_dir[512];
static char g_config_path[600];
static char g_scanned_wallpapers[32][512];
static int g_scanned_wp_count = 0;
static bool g_scanned_wp_done = false;

/* ---------- String & Config Helpers ---------- */

static void safe_copy(char *dst, size_t cap, const char *src) {
  modernwm_safe_copy(dst, cap, src);
}

static char *trim_inplace(char *s) {
  while (*s && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) s++;
  size_t len = strlen(s);
  while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                     s[len - 1] == '\r' || s[len - 1] == '\n')) {
    s[--len] = '\0';
  }
  return s;
}

static void strip_quotes_copy(const char *src, char *dst, size_t cap) {
  char tmp[512];
  safe_copy(tmp, sizeof(tmp), src ? src : "");
  char *t = trim_inplace(tmp);
  size_t len = strlen(t);
  if (len >= 2 && t[0] == '"' && t[len - 1] == '"') {
    t[len - 1] = '\0';
    t++;
  }
  safe_copy(dst, cap, t);
}

static int ci_eq(const char *a, const char *b) {
  if (!a || !b) return 0;
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static double clamp_d(double v, double lo, double hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

/* shared boolean parser across all config sections */
static bool parse_bool(const char *v, bool def) {
  if (!v || !v[0]) return def;
  if (strcasecmp(v, "true") == 0 || strcasecmp(v, "1") == 0 ||
      strcasecmp(v, "on") == 0 || strcasecmp(v, "yes") == 0) return true;
  if (strcasecmp(v, "false") == 0 || strcasecmp(v, "0") == 0 ||
      strcasecmp(v, "off") == 0 || strcasecmp(v, "no") == 0) return false;
  return def;
}

static int clamp_i(int v, int lo, int hi) {
  if (v < lo) return lo;
  if (v > hi) return hi;
  return v;
}

static double parse_double_or(const char *s, double fallback) {
  if (!s || !*s) return fallback;
  errno = 0;
  char *end = NULL;
  double v = strtod(s, &end);
  if (end == s || errno == ERANGE || !isfinite(v)) return fallback;
  return v;
}

static int parse_int_or(const char *s, int fallback) {
  if (!s || !*s) return fallback;
  errno = 0;
  char *end = NULL;
  long v = strtol(s, &end, 10);
  if (end == s || errno == ERANGE || v < INT_MIN || v > INT_MAX) return fallback;
  return (int)v;
}

static Rgb mix_rgb(Rgb a, Rgb b, double t) {
  t = clamp_d(t, 0.0, 1.0);
  Rgb out;
  out.r = (int)lround(a.r + (b.r - a.r) * t);
  out.g = (int)lround(a.g + (b.g - a.g) * t);
  out.b = (int)lround(a.b + (b.b - a.b) * t);
  return out;
}

static void rule_init_empty(DecoRule *r) {
  memset(r, 0, sizeof(*r));
  r->blur = TRI_INHERIT;
  r->glassmorph = TRI_INHERIT;
  r->has_opacity = false;
  r->opacity = 1.0;
  r->has_rounding = false;
  r->rounding = 10;
  r->has_border = false;
  r->border = 2;
  r->shadow = TRI_INHERIT;
}

static void keybind_init_empty(CustomKeybind *kb) {
  memset(kb, 0, sizeof(*kb));
}

static bool parse_custom_keybind_val(const char *raw, CustomKeybind *kb) {
  keybind_init_empty(kb);
  if (!raw || !raw[0]) return false;
  char unesc[384];
  size_t ui = 0;
  for (size_t i = 0; raw[i] != '\0' && ui + 1 < sizeof(unesc); i++) {
    if (raw[i] == '\\' && (raw[i + 1] == '"' || raw[i + 1] == '\\')) {
      unesc[ui++] = raw[++i];
    } else {
      unesc[ui++] = raw[i];
    }
  }
  unesc[ui] = '\0';

  const char *sep = strstr(unesc, "->");
  size_t sep_len = 2;
  if (!sep) {
    sep = strstr(unesc, "=>");
    sep_len = 2;
  }
  if (!sep) {
    sep = strchr(unesc, ',');
    sep_len = 1;
  }
  if (!sep) return false;

  char cbuf[64], xbuf[256];
  size_t clen = (size_t)(sep - unesc);
  if (clen >= sizeof(cbuf)) clen = sizeof(cbuf) - 1;
  memcpy(cbuf, unesc, clen);
  cbuf[clen] = '\0';
  safe_copy(xbuf, sizeof(xbuf), sep + sep_len);

  safe_copy(kb->combo, sizeof(kb->combo), trim_inplace(cbuf));
  safe_copy(kb->command, sizeof(kb->command), trim_inplace(xbuf));
  return kb->combo[0] != '\0' && kb->command[0] != '\0';
}

static void format_escaped_bind_val(const CustomKeybind *kb, char *out, size_t cap) {
  char ctmp[64], xtmp[256];
  safe_copy(ctmp, sizeof(ctmp), kb->combo);
  safe_copy(xtmp, sizeof(xtmp), kb->command);
  char *ct = trim_inplace(ctmp);
  char *xt = trim_inplace(xtmp);
  size_t pos = 0;
  for (size_t i = 0; ct[i] && pos + 2 < cap; i++) {
    if (ct[i] == '"' || ct[i] == '\\') out[pos++] = '\\';
    out[pos++] = ct[i];
  }
  const char *arrow = " -> ";
  for (size_t i = 0; arrow[i] && pos + 1 < cap; i++) out[pos++] = arrow[i];
  for (size_t i = 0; xt[i] && pos + 2 < cap; i++) {
    if (xt[i] == '"' || xt[i] == '\\') out[pos++] = '\\';
    out[pos++] = xt[i];
  }
  out[pos] = '\0';
}

static const char *tristate_str(TriState t) {
  if (t == TRI_ON) return "on";
  if (t == TRI_OFF) return "off";
  return "inherit";
}

static void format_rule_line(const DecoRule *r, char *out, size_t cap) {
  char op_s[16], rd_s[16], bd_s[16];
  if (r->has_opacity) snprintf(op_s, sizeof(op_s), "%.2f", r->opacity);
  else snprintf(op_s, sizeof(op_s), "inherit");
  if (r->has_rounding) snprintf(rd_s, sizeof(rd_s), "%d", r->rounding);
  else snprintf(rd_s, sizeof(rd_s), "inherit");
  if (r->has_border) snprintf(bd_s, sizeof(bd_s), "%d", r->border);
  else snprintf(bd_s, sizeof(bd_s), "inherit");

  char match_clean[128];
  safe_copy(match_clean, sizeof(match_clean), r->match);
  char *mt = trim_inplace(match_clean);
  /* sanitize match: strip ';', '"', CR/LF to prevent rule injection */
  size_t wpos = 0;
  for (size_t ri = 0; mt[ri]; ri++) {
    char c = mt[ri];
    if (c == ';' || c == '"' || c == '\r' || c == '\n') continue;
    match_clean[wpos++] = c;   /* reuse buffer in place; safe (wpos <= ri) */
  }
  match_clean[wpos] = '\0';
  mt = match_clean;

  snprintf(out, cap,
           "match=%.120s; blur=%s; glassmorph=%s; opacity=%s; rounding=%s; border=%s; shadow=%s",
           mt, tristate_str(r->blur), tristate_str(r->glassmorph),
           op_s, rd_s, bd_s, tristate_str(r->shadow));
}

static void parse_rule_line(const char *raw, DecoRule *rule) {
  rule_init_empty(rule);
  if (!raw || !*raw) return;
  char buf[512];
  safe_copy(buf, sizeof(buf), raw);
  const char *delim = strchr(buf, ';') ? ";" : "|";
  char *saveptr = NULL;
  char *tok = strtok_r(buf, delim, &saveptr);
  while (tok) {
    char *eq = strchr(tok, '=');
    if (eq) {
      *eq = '\0';
      char *k = trim_inplace(tok);
      char *v = trim_inplace(eq + 1);
      if (ci_eq(k, "match") || ci_eq(k, "app") || ci_eq(k, "class")) {
        safe_copy(rule->match, sizeof(rule->match), v);
      } else if (ci_eq(k, "blur")) {
        if (ci_eq(v, "on") || ci_eq(v, "true")) rule->blur = TRI_ON;
        else if (ci_eq(v, "off") || ci_eq(v, "false")) rule->blur = TRI_OFF;
      } else if (ci_eq(k, "glassmorph") || ci_eq(k, "glass")) {
        if (ci_eq(v, "on") || ci_eq(v, "true")) rule->glassmorph = TRI_ON;
        else if (ci_eq(v, "off") || ci_eq(v, "false")) rule->glassmorph = TRI_OFF;
      } else if (ci_eq(k, "opacity")) {
        if (!ci_eq(v, "inherit") && v[0] != '\0') {
          char *end = NULL;
          double n = strtod(v, &end);
          if (end != v && isfinite(n)) {
            rule->has_opacity = true;
            rule->opacity = clamp_d(n, 0.30, 1.0);
          }
        }
      } else if (ci_eq(k, "rounding") || ci_eq(k, "round")) {
        if (!ci_eq(v, "inherit") && v[0] != '\0') {
          char *end = NULL;
          double n = strtod(v, &end);
          if (end != v && isfinite(n)) {
            rule->has_rounding = true;
            rule->rounding = clamp_i((int)lround(n), 0, 24);
          }
        }
      } else if (ci_eq(k, "border") || ci_eq(k, "border_size")) {
        if (!ci_eq(v, "inherit") && v[0] != '\0') {
          char *end = NULL;
          double n = strtod(v, &end);
          if (end != v && isfinite(n)) {
            rule->has_border = true;
            rule->border = clamp_i((int)lround(n), 0, 6);
          }
        }
      } else if (ci_eq(k, "shadow")) {
        if (ci_eq(v, "on") || ci_eq(v, "true")) rule->shadow = TRI_ON;
        else if (ci_eq(v, "off") || ci_eq(v, "false")) rule->shadow = TRI_OFF;
      }
    }
    tok = strtok_r(NULL, delim, &saveptr);
  }
}

static const TuiPalette *find_palette(const char *id) {
  for (int i = 0; i < PALETTE_COUNT; i++) {
    if (strcmp(PALETTES[i].id, id) == 0) return &PALETTES[i];
  }
  return &PALETTES[0];
}

static void rgb_to_hex(Rgb c, char *out, size_t cap) {
  snprintf(out, cap, "#%02X%02X%02X",
           clamp_i(c.r, 0, 255), clamp_i(c.g, 0, 255), clamp_i(c.b, 0, 255));
}

bool tui_parse_hex_rgb(const char *raw, Rgb *out) {
  if (!raw || !out) return false;
  char tmp[32];
  safe_copy(tmp, sizeof(tmp), raw);
  char *t = trim_inplace(tmp);
  if (t[0] == '#') t++;
  if (strlen(t) != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (!isxdigit((unsigned char)t[i])) return false;
  }
  unsigned int v = (unsigned int)strtoul(t, NULL, 16);
  out->r = (int)((v >> 16) & 0xFFu);
  out->g = (int)((v >> 8) & 0xFFu);
  out->b = (int)(v & 0xFFu);
  return true;
}

void tui_normalize_hex_opt(const char *raw, char *out, size_t cap, bool allow_empty) {
  if (!out || cap == 0) return;
  if (!raw) {
    if (allow_empty) out[0] = '\0';
    return;
  }
  char tmp[64];
  safe_copy(tmp, sizeof(tmp), raw);
  char *t = trim_inplace(tmp);
  if (!t[0] || ci_eq(t, "inherit") || ci_eq(t, "none") ||
      ci_eq(t, "default") || ci_eq(t, "auto")) {
    if (allow_empty) out[0] = '\0';
    return;
  }
  Rgb c;
  if (tui_parse_hex_rgb(t, &c)) {
    rgb_to_hex(c, out, cap);
  } else if (allow_empty) {
    out[0] = '\0';
  }
}

void tui_sync_palette_hex_from_preset(ModernwmConfigState *s, const char *preset_id) {
  if (!s) return;
  const TuiPalette *p = find_palette(preset_id ? preset_id : "astral-cyan");
  rgb_to_hex(p->void_bg, s->pal_void_bg, sizeof(s->pal_void_bg));
  rgb_to_hex(p->surface_bg, s->pal_surface_bg, sizeof(s->pal_surface_bg));
  rgb_to_hex(p->panel_bg, s->pal_panel_bg, sizeof(s->pal_panel_bg));
  rgb_to_hex(p->border, s->pal_border_color, sizeof(s->pal_border_color));
  rgb_to_hex(p->accent, s->pal_accent_color, sizeof(s->pal_accent_color));
  rgb_to_hex(p->sec, s->pal_secondary_color, sizeof(s->pal_secondary_color));
  rgb_to_hex(p->text, s->pal_text_color, sizeof(s->pal_text_color));
  rgb_to_hex(p->muted, s->pal_muted_color, sizeof(s->pal_muted_color));
}

static bool palette_matches_named_preset(const ModernwmConfigState *s, const TuiPalette *p) {
  char buf[16];
  rgb_to_hex(p->void_bg, buf, sizeof(buf));
  if (!ci_eq(s->pal_void_bg, buf)) return false;
  rgb_to_hex(p->surface_bg, buf, sizeof(buf));
  if (!ci_eq(s->pal_surface_bg, buf)) return false;
  rgb_to_hex(p->panel_bg, buf, sizeof(buf));
  if (!ci_eq(s->pal_panel_bg, buf)) return false;
  rgb_to_hex(p->border, buf, sizeof(buf));
  if (!ci_eq(s->pal_border_color, buf)) return false;
  rgb_to_hex(p->accent, buf, sizeof(buf));
  if (!ci_eq(s->pal_accent_color, buf)) return false;
  rgb_to_hex(p->sec, buf, sizeof(buf));
  if (!ci_eq(s->pal_secondary_color, buf)) return false;
  rgb_to_hex(p->text, buf, sizeof(buf));
  if (!ci_eq(s->pal_text_color, buf)) return false;
  rgb_to_hex(p->muted, buf, sizeof(buf));
  if (!ci_eq(s->pal_muted_color, buf)) return false;
  return true;
}

bool tui_palette_matches_preset(const ModernwmConfigState *s, const TuiPalette *p) {
  return palette_matches_named_preset(s, p);
}

void tui_resolve_active_palette(const ModernwmConfigState *s, TuiPalette *out) {
  const TuiPalette *base = find_palette(s->palette_preset);
  *out = *base;
  if (ci_eq(s->palette_preset, "custom")) {
    out->id = "custom";
    out->name = "Custom";
  }
  tui_parse_hex_rgb(s->pal_void_bg, &out->void_bg);
  tui_parse_hex_rgb(s->pal_surface_bg, &out->surface_bg);
  tui_parse_hex_rgb(s->pal_panel_bg, &out->panel_bg);
  tui_parse_hex_rgb(s->pal_border_color, &out->border);
  tui_parse_hex_rgb(s->pal_accent_color, &out->accent);
  tui_parse_hex_rgb(s->pal_secondary_color, &out->sec);
  tui_parse_hex_rgb(s->pal_text_color, &out->text);
  tui_parse_hex_rgb(s->pal_muted_color, &out->muted);
  if (ci_eq(s->palette_preset, "custom")) {
    out->star_core = mix_rgb(out->text, out->accent, 0.25);
  }
}

void tui_resolve_border_rgbs(const ModernwmConfigState *s, const TuiPalette *pal,
                             bool active, Rgb *out_a, Rgb *out_b) {
  Rgb primary = pal->accent;
  Rgb secondary = pal->sec;
  Rgb inactive = pal->border;
  tui_parse_hex_rgb(s->border_color_a, &primary);
  tui_parse_hex_rgb(s->border_color_b, &secondary);
  tui_parse_hex_rgb(s->border_inactive_color, &inactive);
  if (out_a) *out_a = active ? primary : inactive;
  if (out_b) *out_b = active ? secondary : mix_rgb(inactive, secondary, 0.28);
}

void tui_free_config(ModernwmConfigState *s);

/* free dynamically sized preserved lines before reset */
static void free_config_lines(ModernwmConfigState *s) {
  if (!s) return;
  for (int i = 0; i < s->outputs_line_count; i++) free(s->outputs_lines[i]);
  free(s->outputs_lines);
  s->outputs_lines = NULL; s->outputs_line_count = 0; s->outputs_line_cap = 0;
  for (int i = 0; i < s->includes_line_count; i++) free(s->includes_lines[i]);
  free(s->includes_lines);
  s->includes_lines = NULL; s->includes_line_count = 0; s->includes_line_cap = 0;
  free(s->preserved_extra); s->preserved_extra = NULL; s->preserved_extra_len = 0; s->preserved_extra_cap = 0;
  for (int i = 0; i < s->preserved_key_count; i++) free(s->preserved_keys[i].raw);
  free(s->preserved_keys); s->preserved_keys = NULL; s->preserved_key_count = 0; s->preserved_key_cap = 0;
}

void tui_free_config(ModernwmConfigState *s) { free_config_lines(s); }

static void init_default_state(ModernwmConfigState *s) {
  free_config_lines(s);
  memset(s, 0, sizeof(*s));
  safe_copy(s->wallpaper_path, sizeof(s->wallpaper_path),
            "/usr/share/modernwm/wallpapers/alpine-dusk.png");
  safe_copy(s->wallpaper_mode, sizeof(s->wallpaper_mode), "fill");
  s->wallpaper_color[0] = '\0';
  s->workspace_count = 5;

  safe_copy(s->renderer_backend, sizeof(s->renderer_backend), "auto");
  s->icc_profile[0] = '\0';
  s->drm_devices[0] = '\0';
  s->drm_no_modifiers = false;
  s->drm_no_atomic = false;
  s->allow_software = false;
  s->allow_no_devices = false;
  safe_copy(s->cursor_theme, sizeof(s->cursor_theme), "Adwaita");
  s->cursor_size = 24;

  s->rounding = 10;
  s->blur = true;
  s->blur_size = 10;
  s->blur_passes = 2;
  s->border_size = 2;
  s->border_angle = 45;
  safe_copy(s->border_style, sizeof(s->border_style), "chromatic-ring");
  s->border_color_a[0] = '\0';
  s->border_color_b[0] = '\0';
  s->border_inactive_color[0] = '\0';
  s->active_opacity = 0.96;
  s->dim_inactive = true;
  s->shadow = true;
  s->rule_count = 1;
  parse_rule_line(
      "match=/^(foot|alacritty|kitty|wezterm|ghostty|ptyxis|konsole|gnome-terminal|xterm)$/i; blur=on; glassmorph=on; opacity=0.80; rounding=10; border=inherit; shadow=on",
      &s->rules[0]);

  s->tiling_enabled = true;
  safe_copy(s->tiling_layout, sizeof(s->tiling_layout), "dwindle");
  s->gaps_in = 8;
  s->gaps_out = 14;
  s->master_ratio = 0.56;
  s->spiral_ratio = 0.618;
  s->smart_gaps = false;

  safe_copy(s->palette_preset, sizeof(s->palette_preset), "astral-cyan");
  tui_sync_palette_hex_from_preset(s, "astral-cyan");

  s->bar_enabled = true;
  s->bar_floating = true;
  safe_copy(s->bar_position, sizeof(s->bar_position), "top");
  s->show_workspaces = true;
  s->show_clock = true;
  s->show_layout = false;
  s->show_cfg = false;
  s->show_cpu_mem = false;
  s->show_gpu = false;
  s->show_battery = false;
  s->show_network = false;
  s->show_bluetooth = false;
  s->show_volume = false;
  s->show_media = false;

  safe_copy(s->menu_command, sizeof(s->menu_command), "mmenu");

  s->idle_lock_timeout = 600;
  s->idle_respect_inhibitors = true;
  s->idle_lock_on_lid_close = true;
  safe_copy(s->lock_command, sizeof(s->lock_command), "mlock");

  s->lock_wallpaper_path[0] = '\0';
  s->lock_blur_radius = 6;
  s->lock_dim_opacity = 0.58;
  s->lock_show_clock = true;
  s->lock_clock_24h = true;
  s->lock_show_date = true;
  s->lock_show_user = true;

  safe_copy(s->kb_terminal, sizeof(s->kb_terminal), "Alt+Return");
  safe_copy(s->kb_browser, sizeof(s->kb_browser), "Alt+W");
  safe_copy(s->kb_file_manager, sizeof(s->kb_file_manager), "Alt+E");
  safe_copy(s->kb_launcher, sizeof(s->kb_launcher), "Alt+D");
  safe_copy(s->kb_system_menu, sizeof(s->kb_system_menu), "Alt+M");
  safe_copy(s->kb_config_tui, sizeof(s->kb_config_tui), "Alt+T");
  safe_copy(s->kb_kill_active, sizeof(s->kb_kill_active), "Alt+K");
  safe_copy(s->kb_cycle_layout, sizeof(s->kb_cycle_layout), "Alt+G");
  safe_copy(s->polkit_agent, sizeof(s->polkit_agent), "auto");
  safe_copy(s->secret_service, sizeof(s->secret_service), "auto");
  s->keyring_lock_with_mlock = true;
  for (int i = 0; i < 9; i++) {
    safe_copy(s->sandbox_ws_modes[i], sizeof(s->sandbox_ws_modes[i]), "off");
  }
  s->sandbox_net = false;
  s->sandbox_gpu = false;
  s->sandbox_audio = false;
  safe_copy(s->sandbox_clipboard, sizeof(s->sandbox_clipboard), "isolated");

  safe_copy(s->kb_toggle_floating, sizeof(s->kb_toggle_floating), "Alt+V");
  safe_copy(s->kb_fullscreen, sizeof(s->kb_fullscreen), "Alt+F");
  safe_copy(s->kb_lock_screen, sizeof(s->kb_lock_screen), "Super+L");
  safe_copy(s->kb_toggle_sandbox, sizeof(s->kb_toggle_sandbox), "Alt+Shift+S");
  safe_copy(s->kb_reload_config, sizeof(s->kb_reload_config), "Alt+R");
  safe_copy(s->kb_exit_compositor, sizeof(s->kb_exit_compositor), "Alt+Shift+Escape");
  s->custom_keybind_count = 0;
  memset(s->custom_keybinds, 0, sizeof(s->custom_keybinds));
}

static void preserve_append(ModernwmConfigState *s, const char *text) {
  if (!s || !text) return;
  size_t tl = strlen(text);
  size_t need = s->preserved_extra_len + tl + 1;
  if (need > s->preserved_extra_cap) {
    size_t nc = s->preserved_extra_cap ? s->preserved_extra_cap : 256;
    while (nc < need) nc *= 2;
    char *nb = realloc(s->preserved_extra, nc);
    if (!nb) return;
    s->preserved_extra = nb;
    s->preserved_extra_cap = nc;
  }
  memcpy(s->preserved_extra + s->preserved_extra_len, text, tl + 1);
  s->preserved_extra_len += tl;
}

static void preserve_key(ModernwmConfigState *s, const char *sec, const char *raw) {
  if (!s || !sec || !raw) return;
  if (s->preserved_key_count == s->preserved_key_cap) {
    int nc = s->preserved_key_cap ? s->preserved_key_cap * 2 : 16;
    void *nl = realloc(s->preserved_keys, (size_t)nc * sizeof(*s->preserved_keys));
    if (!nl) return;
    s->preserved_keys = nl; s->preserved_key_cap = nc;
  }
  snprintf(s->preserved_keys[s->preserved_key_count].section, sizeof(s->preserved_keys[s->preserved_key_count].section), "%s", sec);
  s->preserved_keys[s->preserved_key_count].raw = NULL;
  char *dup = malloc(strlen(raw) + 1);
  if (!dup) return;
  strcpy(dup, raw);
  s->preserved_keys[s->preserved_key_count].raw = dup;
  s->preserved_key_count++;
}

static bool has_preserved_key_section(const ModernwmConfigState *s, const char *sec) {
  for (int i = 0; i < s->preserved_key_count; i++)
    if (strcmp(s->preserved_keys[i].section, sec) == 0) return true;
  return false;
}

static bool preserve_key_section(const ModernwmConfigState *s, const char *sec, FILE *fp) {
  bool any = false;
  for (int i = 0; i < s->preserved_key_count; i++)
    if (strcmp(s->preserved_keys[i].section, sec) == 0) { fprintf(fp, "%s\n", s->preserved_keys[i].raw); any = true; }
  return any;
}

static bool is_known_section(const char *sec) {
  static const char *known[] = {
    "wallpaper","workspaces","renderer","decoration","outputs","includes","palette",
    "tiling","status_bar","menu","stable_black_hole","idle","lock","lock_screen","mlock",
    "session","sandbox","keybinds",
  };
  for (size_t i = 0; i < sizeof(known)/sizeof(known[0]); i++)
    if (strcmp(sec, known[i]) == 0) return true;
  return false;
}


static bool load_config(ModernwmConfigState *s) {
  init_default_state(s);
  FILE *fp = fopen(g_config_path, "r");
  if (!fp) return false;

  bool has_pal_preset = false;
  char pal_preset_buf[32] = "astral-cyan";
  bool has_pal_custom_hex = false;
  bool cleared_default_rules = false;
  char pal_ov_void[16] = "", pal_ov_surface[16] = "", pal_ov_panel[16] = "";
  char pal_ov_border[16] = "", pal_ov_accent[16] = "", pal_ov_sec[16] = "";
  char pal_ov_text[16] = "", pal_ov_muted[16] = "";

  char sec[64] = "wallpaper";
  char line[1024];
  bool in_unknown = false;            /* inside an unknown section */
  while (fgets(line, sizeof(line), fp)) {
    char raw[1024];
    snprintf(raw, sizeof(raw), "%s", line);   /* keep original for preservation */
    /* preserve standalone comment lines (not inside unknown blocks; those are verbatim) */
    {
      char *t = trim_inplace(raw);
      if (t[0] == '#' && !in_unknown) { preserve_append(s, t); preserve_append(s, "\n"); }
    }
    /* strip '#' comments only outside double-quoted string literals */
    {
      bool in_quote = false;
      for (char *p = line; *p; p++) {
        if (*p == '\\' && in_quote && p[1]) { p++; continue; }   /* escaped char in quotes */
        if (*p == '"') { in_quote = !in_quote; continue; }
        if (*p == '#' && !in_quote) { *p = '\0'; break; }
      }
    }
    char *clean = trim_inplace(line);
    /* unknown-section preservation (verbatim), tracked on raw structure */
    {
      char *rt = trim_inplace(raw);
      size_t rn = strlen(rt);
      bool is_hdr = (rn >= 2 && rt[0] == '[' && rt[rn-1] == ']');
      if (is_hdr) {
        char namebuf[64];
        snprintf(namebuf, sizeof(namebuf), "%.*s", (int)(rn-2), rt+1);
        char *nm = trim_inplace(namebuf);
        bool known = is_known_section(nm);
        if (in_unknown) { preserve_append(s, "\n"); in_unknown = false; }
        if (!known) { in_unknown = true; preserve_append(s, rt); preserve_append(s, "\n"); continue; }
      } else if (in_unknown) {
        if (rt[0]) { preserve_append(s, rt); preserve_append(s, "\n"); }
        continue;
      }
    }
    if (!clean[0]) continue;
    size_t clen = strlen(clean);
    if (clean[0] == '[' && clean[clen - 1] == ']') {
      clean[clen - 1] = '\0';
      safe_copy(sec, sizeof(sec), trim_inplace(clean + 1));
      continue;
    }
    char *eq = strchr(clean, '=');
    if (!eq) continue;
    *eq = '\0';
    char *key = trim_inplace(clean);
    char val[512];
    strip_quotes_copy(eq + 1, val, sizeof(val));

    if (strcmp(sec, "wallpaper") == 0) {
      if (strcmp(key, "path") == 0 || strcmp(key, "image") == 0 || strcmp(key, "wallpaper") == 0) {
        safe_copy(s->wallpaper_path, sizeof(s->wallpaper_path), val);
      } else if (strcmp(key, "mode") == 0 || strcmp(key, "scale") == 0) {
        safe_copy(s->wallpaper_mode, sizeof(s->wallpaper_mode),
                  modernwm_wallpaper_mode_str(modernwm_parse_wallpaper_mode(val)));
      } else if (strcmp(key, "color") == 0 || strcmp(key, "bg") == 0 || strcmp(key, "background") == 0) {
        tui_normalize_hex_opt(val, s->wallpaper_color, sizeof(s->wallpaper_color), true);
      } else {
        preserve_key(s, "wallpaper", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "workspaces") == 0) {
      if (strcmp(key, "count") == 0 || strcmp(key, "workspace_count") == 0) {
        s->workspace_count = clamp_i(parse_int_or(val, 5), 1, MODERNWM_MAX_WORKSPACES);
      } else {
        preserve_key(s, "workspaces", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "renderer") == 0) {
      if (strcmp(key, "backend") == 0 || strcmp(key, "renderer") == 0) {
        if (ci_eq(val, "gles2") || ci_eq(val, "vulkan") || ci_eq(val, "pixman")) {
          safe_copy(s->renderer_backend, sizeof(s->renderer_backend), val);
        } else {
          safe_copy(s->renderer_backend, sizeof(s->renderer_backend), "auto");
        }
      } else if (strcmp(key, "icc_profile") == 0 || strcmp(key, "icc") == 0) {
        safe_copy(s->icc_profile, sizeof(s->icc_profile), val);
      } else if (strcmp(key, "drm_devices") == 0) {
        safe_copy(s->drm_devices, sizeof(s->drm_devices), val);
      } else if (strcmp(key, "drm_no_modifiers") == 0) {
        s->drm_no_modifiers = parse_bool(val, false);
      } else if (strcmp(key, "drm_no_atomic") == 0) {
        s->drm_no_atomic = parse_bool(val, false);
      } else if (strcmp(key, "allow_software") == 0) {
        s->allow_software = parse_bool(val, false);
      } else if (strcmp(key, "allow_no_devices") == 0) {
        s->allow_no_devices = parse_bool(val, false);
      } else if (strcmp(key, "cursor_theme") == 0) {
        if (val[0]) safe_copy(s->cursor_theme, sizeof(s->cursor_theme), val);   /* known key, invalid empty value ignored */
      } else if (strcmp(key, "cursor_size") == 0) {
        s->cursor_size = clamp_i(parse_int_or(val, 24), 12, 64);
      } else {
        preserve_key(s, "renderer", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "outputs") == 0) {
      /* dynamically sized; no 16-line cap */
      if (s->outputs_line_count == s->outputs_line_cap) {
        int nc = s->outputs_line_cap ? s->outputs_line_cap * 2 : 16;
        char **nl = realloc(s->outputs_lines, (size_t)nc * sizeof(char *));
        if (nl) { s->outputs_lines = nl; s->outputs_line_cap = nc; }
      }
      if (s->outputs_line_count < s->outputs_line_cap) {
        char *ln = malloc(256);
        if (ln) {
          snprintf(ln, 256, "%.80s = \"%.160s\"", key, val);
          s->outputs_lines[s->outputs_line_count++] = ln;
        }
      }
    } else if (strcmp(sec, "includes") == 0) {
      if (s->includes_line_count == s->includes_line_cap) {
        int nc = s->includes_line_cap ? s->includes_line_cap * 2 : 16;
        char **nl = realloc(s->includes_lines, (size_t)nc * sizeof(char *));
        if (nl) { s->includes_lines = nl; s->includes_line_cap = nc; }
      }
      if (s->includes_line_count < s->includes_line_cap) {
        char *ln = malloc(256);
        if (ln) {
          snprintf(ln, 256, "%.80s = \"%.160s\"", key, val);
          s->includes_lines[s->includes_line_count++] = ln;
        }
      }
    } else if (strcmp(sec, "decoration") == 0) {
      if (strcmp(key, "rounding") == 0) s->rounding = clamp_i(parse_int_or(val, 0), 0, 28);
      else if (strcmp(key, "blur") == 0) s->blur = parse_bool(val, false);
      else if (strcmp(key, "blur_size") == 0) {
        int n = parse_int_or(val, 8);
        s->blur_size = clamp_i(n == 0 ? 8 : n, 1, 24);
      } else if (strcmp(key, "blur_passes") == 0) {
        int n = parse_int_or(val, 2);
        s->blur_passes = clamp_i(n == 0 ? 2 : n, 1, 4);
      } else if (strcmp(key, "border_size") == 0) s->border_size = clamp_i(parse_int_or(val, 0), 0, 10);
      else if (strcmp(key, "border_angle") == 0) s->border_angle = clamp_i(parse_int_or(val, 45), 0, 360);
      else if (strcmp(key, "border_style") == 0) {
        if (ci_eq(val, "dual-split") || ci_eq(val, "split")) safe_copy(s->border_style, sizeof(s->border_style), "dual-split");
        else if (ci_eq(val, "solid")) safe_copy(s->border_style, sizeof(s->border_style), "solid");
        else if (ci_eq(val, "bevel")) safe_copy(s->border_style, sizeof(s->border_style), "bevel");
        else if (ci_eq(val, "chromatic-ring") || ci_eq(val, "chromatic") || ci_eq(val, "rainbow")) safe_copy(s->border_style, sizeof(s->border_style), "chromatic-ring");
        else if (ci_eq(val, "chromatic-gradient") || ci_eq(val, "prism")) safe_copy(s->border_style, sizeof(s->border_style), "chromatic-gradient");
        else if (ci_eq(val, "neon-glow") || ci_eq(val, "neon")) safe_copy(s->border_style, sizeof(s->border_style), "neon-glow");
        else if (ci_eq(val, "double-frame") || ci_eq(val, "double")) safe_copy(s->border_style, sizeof(s->border_style), "double-frame");
        else safe_copy(s->border_style, sizeof(s->border_style), "dual-diagonal");
      } else if (strcmp(key, "border_color_a") == 0) {
        tui_normalize_hex_opt(val, s->border_color_a, sizeof(s->border_color_a), true);
      } else if (strcmp(key, "border_color_b") == 0) {
        tui_normalize_hex_opt(val, s->border_color_b, sizeof(s->border_color_b), true);
      } else if (strcmp(key, "border_inactive_color") == 0) {
        tui_normalize_hex_opt(val, s->border_inactive_color, sizeof(s->border_inactive_color), true);
      }
      else if (strcmp(key, "active_opacity") == 0) s->active_opacity = clamp_d(parse_double_or(val, 1.0), 0.30, 1.0);
      else if (strcmp(key, "dim_inactive") == 0) s->dim_inactive = parse_bool(val, false);
      else if (strcmp(key, "shadow") == 0) s->shadow = parse_bool(val, false);
      else if (strcmp(key, "rule") == 0 || strcmp(key, "window_rule") == 0 || strncmp(key, "rule_", 5) == 0) {
        /* clear default rules only once at least one rule = is parsed */
        if (!cleared_default_rules) { s->rule_count = 0; cleared_default_rules = true; }
        DecoRule r;
        parse_rule_line(val, &r);
        char tmp[128];
        safe_copy(tmp, sizeof(tmp), r.match);
        if (trim_inplace(tmp)[0] != '\0') {
          int dup_idx = -1;
          for (int di = 0; di < s->rule_count; di++) {
            if (strcmp(s->rules[di].match, r.match) == 0) {
              dup_idx = di;
              break;
            }
          }
          if (dup_idx >= 0) {
            s->rules[dup_idx] = r;
          } else if (s->rule_count < MAX_RULES) {
            s->rules[s->rule_count++] = r;
          }
        }
      } else {
        preserve_key(s, "decoration", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "tiling") == 0) {
      if (strcmp(key, "enabled") == 0) s->tiling_enabled = parse_bool(val, false);
      else if (strcmp(key, "layout") == 0) {
        if (ci_eq(val, "fibonacci") || ci_eq(val, "spiral")) safe_copy(s->tiling_layout, sizeof(s->tiling_layout), "fibonacci");
        else if (ci_eq(val, "master")) safe_copy(s->tiling_layout, sizeof(s->tiling_layout), "master");
        else if (ci_eq(val, "centered-master") || ci_eq(val, "centered_master") || ci_eq(val, "center")) safe_copy(s->tiling_layout, sizeof(s->tiling_layout), "centered-master");
        else if (ci_eq(val, "columns") || ci_eq(val, "cols")) safe_copy(s->tiling_layout, sizeof(s->tiling_layout), "columns");
        else if (ci_eq(val, "monocle")) safe_copy(s->tiling_layout, sizeof(s->tiling_layout), "monocle");
        else if (ci_eq(val, "float") || ci_eq(val, "floating")) safe_copy(s->tiling_layout, sizeof(s->tiling_layout), "float");
        else safe_copy(s->tiling_layout, sizeof(s->tiling_layout), "dwindle");
      } else if (strcmp(key, "gaps_in") == 0) s->gaps_in = clamp_i(parse_int_or(val, 0), 0, 48);
      else if (strcmp(key, "gaps_out") == 0) s->gaps_out = clamp_i(parse_int_or(val, 0), 0, 64);
      else if (strcmp(key, "master_ratio") == 0) {
        double d = parse_double_or(val, 0.56);
        s->master_ratio = clamp_d(d == 0.0 ? 0.56 : d, 0.25, 0.80);
      } else if (strcmp(key, "spiral_ratio") == 0) {
        double d = parse_double_or(val, 0.618);
        s->spiral_ratio = clamp_d(d == 0.0 ? 0.618 : d, 0.35, 0.75);
      } else if (strcmp(key, "smart_gaps") == 0) {
        s->smart_gaps = parse_bool(val, false);
      } else {
        preserve_key(s, "tiling", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "palette") == 0) {
      if (strcmp(key, "preset") == 0 || strcmp(key, "id") == 0 || strcmp(key, "theme") == 0) {
        if (ci_eq(val, "custom")) safe_copy(pal_preset_buf, sizeof(pal_preset_buf), "custom");
        else safe_copy(pal_preset_buf, sizeof(pal_preset_buf), find_palette(val)->id);
        has_pal_preset = true;
      } else if (strcmp(key, "void_bg") == 0) {
        tui_normalize_hex_opt(val, pal_ov_void, sizeof(pal_ov_void), true);
        if (pal_ov_void[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "surface_bg") == 0) {
        tui_normalize_hex_opt(val, pal_ov_surface, sizeof(pal_ov_surface), true);
        if (pal_ov_surface[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "panel_bg") == 0) {
        tui_normalize_hex_opt(val, pal_ov_panel, sizeof(pal_ov_panel), true);
        if (pal_ov_panel[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "border_color") == 0) {
        tui_normalize_hex_opt(val, pal_ov_border, sizeof(pal_ov_border), true);
        if (pal_ov_border[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "accent_color") == 0) {
        tui_normalize_hex_opt(val, pal_ov_accent, sizeof(pal_ov_accent), true);
        if (pal_ov_accent[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "secondary_color") == 0) {
        tui_normalize_hex_opt(val, pal_ov_sec, sizeof(pal_ov_sec), true);
        if (pal_ov_sec[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "text_color") == 0) {
        tui_normalize_hex_opt(val, pal_ov_text, sizeof(pal_ov_text), true);
        if (pal_ov_text[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "muted_color") == 0) {
        tui_normalize_hex_opt(val, pal_ov_muted, sizeof(pal_ov_muted), true);
        if (pal_ov_muted[0]) has_pal_custom_hex = true;
      } else {
        preserve_key(s, "palette", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "status_bar") == 0) {
      if (strcmp(key, "enabled") == 0) s->bar_enabled = parse_bool(val, false);
      else if (strcmp(key, "floating") == 0) s->bar_floating = parse_bool(val, false);
      else if (strcmp(key, "position") == 0) safe_copy(s->bar_position, sizeof(s->bar_position), strcmp(val, "bottom") == 0 ? "bottom" : "top");
      else if (strcmp(key, "show_workspaces") == 0) s->show_workspaces = parse_bool(val, false);
      else if (strcmp(key, "show_clock") == 0) s->show_clock = parse_bool(val, false);
      else if (strcmp(key, "show_layout") == 0) s->show_layout = parse_bool(val, false);
      else if (strcmp(key, "show_cfg") == 0) s->show_cfg = parse_bool(val, false);
      else if (strcmp(key, "show_cpu_mem") == 0) s->show_cpu_mem = parse_bool(val, false);
      else if (strcmp(key, "show_gpu") == 0) s->show_gpu = parse_bool(val, false);
      else if (strcmp(key, "show_battery") == 0) s->show_battery = parse_bool(val, false);
      else if (strcmp(key, "show_network") == 0) s->show_network = parse_bool(val, false);
      else if (strcmp(key, "show_bluetooth") == 0) s->show_bluetooth = parse_bool(val, false);
      else if (strcmp(key, "show_volume") == 0) s->show_volume = parse_bool(val, false);
      else if (strcmp(key, "show_media") == 0) s->show_media = parse_bool(val, false);
      else preserve_key(s, "status_bar", trim_inplace(raw));   /* no known match -> preserve verbatim */
    } else if (strcmp(sec, "menu") == 0 || strcmp(sec, "stable_black_hole") == 0) {
      if (strcmp(key, "command") == 0 || strcmp(key, "menu_command") == 0 ||
          strcmp(key, "menu_cmd") == 0 || strcmp(key, "menu_mode") == 0) {
        safe_copy(s->menu_command, sizeof(s->menu_command), val[0] ? val : "mmenu");
      } else {
        preserve_key(s, sec, trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "idle") == 0) {
      if (strcmp(key, "lock_timeout") == 0 || strcmp(key, "timeout") == 0) {
        s->idle_lock_timeout = clamp_i(parse_int_or(val, 600), 0, 86400);
      } else if (strcmp(key, "respect_inhibitors") == 0) {
        s->idle_respect_inhibitors = parse_bool(val, false);
      } else if (strcmp(key, "lock_on_lid_close") == 0 || strcmp(key, "lid_lock") == 0) {
        s->idle_lock_on_lid_close = parse_bool(val, false);
      } else if (strcmp(key, "lock_command") == 0 || strcmp(key, "command") == 0) {
        safe_copy(s->lock_command, sizeof(s->lock_command), val[0] ? val : "mlock");
      } else {
        preserve_key(s, "idle", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "lock") == 0 || strcmp(sec, "lock_screen") == 0 || strcmp(sec, "mlock") == 0) {
      if (strcmp(key, "wallpaper") == 0 || strcmp(key, "wallpaper_path") == 0 || strcmp(key, "path") == 0) {
        safe_copy(s->lock_wallpaper_path, sizeof(s->lock_wallpaper_path), val);
      } else if (strcmp(key, "blur_radius") == 0 || strcmp(key, "blur") == 0) {
        s->lock_blur_radius = clamp_i(parse_int_or(val, 6), 0, 20);
      } else if (strcmp(key, "dim_opacity") == 0 || strcmp(key, "dim") == 0) {
        s->lock_dim_opacity = clamp_d(parse_double_or(val, 0.58), 0.0, 0.90);
      } else if (strcmp(key, "show_clock") == 0) {
        s->lock_show_clock = parse_bool(val, false);
      } else if (strcmp(key, "clock_24h") == 0) {
        s->lock_clock_24h = parse_bool(val, false);
      } else if (strcmp(key, "show_date") == 0) {
        s->lock_show_date = parse_bool(val, false);
      } else if (strcmp(key, "show_user") == 0) {
        s->lock_show_user = parse_bool(val, false);
      } else {
        preserve_key(s, sec, trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "session") == 0) {
      if (strcmp(key, "polkit_agent") == 0) {
        safe_copy(s->polkit_agent, sizeof(s->polkit_agent), val[0] ? val : "auto");
      } else if (strcmp(key, "secret_service") == 0) {
        safe_copy(s->secret_service, sizeof(s->secret_service), val[0] ? val : "auto");
      } else if (strcmp(key, "keyring_lock_with_mlock") == 0) {
        s->keyring_lock_with_mlock = parse_bool(val, false);
      } else {
        preserve_key(s, "session", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "sandbox") == 0) {
      if (strncmp(key, "workspace_", 10) == 0) {
        const char *wnum = key + 10;
        if (wnum[0] >= '1' && wnum[0] <= '9' && wnum[1] == '\0') {   /* known workspace_1..workspace_9 only */
          int wn = wnum[0] - '0';
          safe_copy(s->sandbox_ws_modes[wn - 1], sizeof(s->sandbox_ws_modes[wn - 1]),
                    val[0] ? val : "off");
        } else {
          preserve_key(s, "sandbox", trim_inplace(raw));   /* unknown workspace_N -> preserve verbatim */
        }
      } else if (strcmp(key, "net") == 0 || strcmp(key, "network") == 0) {
        s->sandbox_net = parse_bool(val, false);
      } else if (strcmp(key, "gpu") == 0) {
        s->sandbox_gpu = parse_bool(val, false);
      } else if (strcmp(key, "audio") == 0) {
        s->sandbox_audio = parse_bool(val, false);
      } else if (strcmp(key, "clipboard") == 0) {
        safe_copy(s->sandbox_clipboard, sizeof(s->sandbox_clipboard), val[0] ? val : "isolated");
      } else {
        preserve_key(s, "sandbox", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    } else if (strcmp(sec, "keybinds") == 0) {
      if (strcmp(key, "terminal") == 0) safe_copy(s->kb_terminal, sizeof(s->kb_terminal), val);
      else if (strcmp(key, "browser") == 0) safe_copy(s->kb_browser, sizeof(s->kb_browser), val);
      else if (strcmp(key, "file_manager") == 0) safe_copy(s->kb_file_manager, sizeof(s->kb_file_manager), val);
      else if (strcmp(key, "launcher") == 0 || strcmp(key, "app_launcher") == 0) safe_copy(s->kb_launcher, sizeof(s->kb_launcher), val);
      else if (strcmp(key, "system_menu") == 0) safe_copy(s->kb_system_menu, sizeof(s->kb_system_menu), val);
      else if (strcmp(key, "config_tui") == 0) safe_copy(s->kb_config_tui, sizeof(s->kb_config_tui), val);
      else if (strcmp(key, "kill_active") == 0) safe_copy(s->kb_kill_active, sizeof(s->kb_kill_active), val);
      else if (strcmp(key, "cycle_layout") == 0) safe_copy(s->kb_cycle_layout, sizeof(s->kb_cycle_layout), val);
      else if (strcmp(key, "toggle_floating") == 0) safe_copy(s->kb_toggle_floating, sizeof(s->kb_toggle_floating), val);
      else if (strcmp(key, "fullscreen") == 0) safe_copy(s->kb_fullscreen, sizeof(s->kb_fullscreen), val);
      else if (strcmp(key, "lock_screen") == 0 || strcmp(key, "lock") == 0) safe_copy(s->kb_lock_screen, sizeof(s->kb_lock_screen), val);
      else if (strcmp(key, "toggle_sandbox") == 0 || strcmp(key, "sandbox") == 0) safe_copy(s->kb_toggle_sandbox, sizeof(s->kb_toggle_sandbox), val);
      else if (strcmp(key, "reload_config") == 0 || strcmp(key, "reload_universe") == 0) safe_copy(s->kb_reload_config, sizeof(s->kb_reload_config), val);
      else if (strcmp(key, "exit_compositor") == 0) safe_copy(s->kb_exit_compositor, sizeof(s->kb_exit_compositor), val);
      else if (strcmp(key, "bind") == 0 || strcmp(key, "custom_bind") == 0) {
        if (s->custom_keybind_count < MAX_CUSTOM_KEYBINDS) {   /* known key; invalid/capped value not treated as unknown */
          CustomKeybind kb;
          if (parse_custom_keybind_val(val, &kb)) {
            s->custom_keybinds[s->custom_keybind_count++] = kb;
          }
        }
      } else {
        preserve_key(s, "keybinds", trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    }
  }
  if (in_unknown) { preserve_append(s, "\n"); }
  fclose(fp);

  bool use_named_preset = has_pal_preset && strcmp(pal_preset_buf, "custom") != 0;
  if (use_named_preset) {
    safe_copy(s->palette_preset, sizeof(s->palette_preset), pal_preset_buf);
    tui_sync_palette_hex_from_preset(s, pal_preset_buf);
  } else {
    if (has_pal_preset || has_pal_custom_hex) {
      safe_copy(s->palette_preset, sizeof(s->palette_preset), "custom");
    }
    if (pal_ov_void[0]) safe_copy(s->pal_void_bg, sizeof(s->pal_void_bg), pal_ov_void);
    if (pal_ov_surface[0]) safe_copy(s->pal_surface_bg, sizeof(s->pal_surface_bg), pal_ov_surface);
    if (pal_ov_panel[0]) safe_copy(s->pal_panel_bg, sizeof(s->pal_panel_bg), pal_ov_panel);
    if (pal_ov_border[0]) safe_copy(s->pal_border_color, sizeof(s->pal_border_color), pal_ov_border);
    if (pal_ov_accent[0]) safe_copy(s->pal_accent_color, sizeof(s->pal_accent_color), pal_ov_accent);
    if (pal_ov_sec[0]) safe_copy(s->pal_secondary_color, sizeof(s->pal_secondary_color), pal_ov_sec);
    if (pal_ov_text[0]) safe_copy(s->pal_text_color, sizeof(s->pal_text_color), pal_ov_text);
    if (pal_ov_muted[0]) safe_copy(s->pal_muted_color, sizeof(s->pal_muted_color), pal_ov_muted);
    if (has_pal_custom_hex) {
      const TuiPalette *np = find_palette("astral-cyan");
      if (palette_matches_named_preset(s, np)) {
        safe_copy(s->palette_preset, sizeof(s->palette_preset), "astral-cyan");
      }
    }
  }
  return true;
}

/* shared quoted-string serializer: escape backslash + quote, strip CR/LF */
static void escape_quoted(const char *in, char *out, size_t cap) {
  size_t pos = 0;
  if (cap == 0) return;
  if (!in) in = "";
  for (size_t i = 0; in[i]; i++) {
    char c = in[i];
    if (c == '\r' || c == '\n') continue;       /* strip newlines */
    if (c == '"' || c == '\\') {                /* escape \ and " */
      if (pos + 2 >= cap) break;
      out[pos++] = '\\';
      out[pos++] = c;
    } else {
      if (pos + 1 >= cap) break;
      out[pos++] = c;
    }
  }
  out[pos] = '\0';
}

/* fprintf a  key = "escaped"  line using the shared serializer */
static void kv_quoted(FILE *fp, const char *key, const char *val) {
  char esc[2 * 512 + 1];
  escape_quoted(val ? val : "", esc, sizeof(esc));
  fprintf(fp, "%s = \"%s\"\n", key, esc);
}

static void write_full_config(FILE *fp, const ModernwmConfigState *s) {
  fprintf(fp, "# ~/.config/modernwm/modernwm.config\n");
  fprintf(fp, "# Generated by mwm-config-cli (ModernWM Configuration)\n\n");

  fprintf(fp, "[wallpaper]\n");
  kv_quoted(fp, "path", s->wallpaper_path);
  kv_quoted(fp, "mode", s->wallpaper_mode[0] ? s->wallpaper_mode : "fill");
  kv_quoted(fp, "color", s->wallpaper_color);
  preserve_key_section(s, "wallpaper", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[workspaces]\n");
  fprintf(fp, "count = %d\n", clamp_i(s->workspace_count, 1, MODERNWM_MAX_WORKSPACES));
  preserve_key_section(s, "workspaces", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[renderer]\n");
  kv_quoted(fp, "backend", s->renderer_backend[0] ? s->renderer_backend : "auto");
  if (s->icc_profile[0]) kv_quoted(fp, "icc_profile", s->icc_profile);
  else fprintf(fp, "# icc_profile = \"~/.local/share/icc/display.icc\"\n");
  if (s->drm_devices[0]) kv_quoted(fp, "drm_devices", s->drm_devices);
  else fprintf(fp, "# drm_devices = \"/dev/dri/card1:/dev/dri/card0\"\n");
  fprintf(fp, "drm_no_modifiers = %s\n", s->drm_no_modifiers ? "true" : "false");
  fprintf(fp, "drm_no_atomic = %s\n", s->drm_no_atomic ? "true" : "false");
  fprintf(fp, "allow_software = %s\n", s->allow_software ? "true" : "false");
  fprintf(fp, "allow_no_devices = %s\n", s->allow_no_devices ? "true" : "false");
  kv_quoted(fp, "cursor_theme", s->cursor_theme[0] ? s->cursor_theme : "Adwaita");
  fprintf(fp, "cursor_size = %d\n", s->cursor_size);
  preserve_key_section(s, "renderer", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[decoration]\n");
  fprintf(fp, "rounding = %d\n", s->rounding);
  fprintf(fp, "blur = %s\n", s->blur ? "true" : "false");
  fprintf(fp, "blur_size = %d\n", s->blur_size);
  fprintf(fp, "blur_passes = %d\n", s->blur_passes);
  fprintf(fp, "border_size = %d\n", s->border_size);
  fprintf(fp, "border_angle = %d\n", clamp_i(s->border_angle, 0, 360));
  kv_quoted(fp, "border_style", s->border_style[0] ? s->border_style : "dual-diagonal");
  kv_quoted(fp, "border_color_a", s->border_color_a);
  kv_quoted(fp, "border_color_b", s->border_color_b);
  kv_quoted(fp, "border_inactive_color", s->border_inactive_color);
  fprintf(fp, "active_opacity = %.2f\n", s->active_opacity);
  fprintf(fp, "dim_inactive = %s\n", s->dim_inactive ? "true" : "false");
  fprintf(fp, "shadow = %s\n", s->shadow ? "true" : "false");
  int active_rules = 0;
  for (int i = 0; i < s->rule_count; i++) {
    char mtmp[128];
    safe_copy(mtmp, sizeof(mtmp), s->rules[i].match);
    if (trim_inplace(mtmp)[0] == '\0') continue;
    char rbuf[256];
    format_rule_line(&s->rules[i], rbuf, sizeof(rbuf));
    char esc[2 * sizeof(rbuf) + 1];
    escape_quoted(rbuf, esc, sizeof(esc));
    fprintf(fp, "rule = \"%s\"\n", esc);
    active_rules++;
  }
  if (active_rules == 0) {
    fprintf(fp, "# rule = \"match=foot; blur=on; glassmorph=on; opacity=0.85; rounding=14; border=2; shadow=on\"\n");
  }
  preserve_key_section(s, "decoration", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[tiling]\n");
  fprintf(fp, "enabled = %s\n", s->tiling_enabled ? "true" : "false");
  kv_quoted(fp, "layout", s->tiling_layout);
  fprintf(fp, "gaps_in = %d\n", s->gaps_in);
  fprintf(fp, "gaps_out = %d\n", s->gaps_out);
  fprintf(fp, "master_ratio = %.2f\n", s->master_ratio);
  fprintf(fp, "spiral_ratio = %.3f\n", s->spiral_ratio);
  fprintf(fp, "smart_gaps = %s\n", s->smart_gaps ? "true" : "false");
  preserve_key_section(s, "tiling", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[palette]\n");
  const char *preset_out = s->palette_preset[0] ? s->palette_preset : "astral-cyan";
  kv_quoted(fp, "preset", preset_out);
  if (strcmp(preset_out, "custom") == 0) {
    kv_quoted(fp, "void_bg", s->pal_void_bg);
    kv_quoted(fp, "surface_bg", s->pal_surface_bg);
    kv_quoted(fp, "panel_bg", s->pal_panel_bg);
    kv_quoted(fp, "border_color", s->pal_border_color);
    kv_quoted(fp, "accent_color", s->pal_accent_color);
    kv_quoted(fp, "secondary_color", s->pal_secondary_color);
    kv_quoted(fp, "text_color", s->pal_text_color);
    kv_quoted(fp, "muted_color", s->pal_muted_color);
  }
  preserve_key_section(s, "palette", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[status_bar]\n");
  fprintf(fp, "enabled = %s\n", s->bar_enabled ? "true" : "false");
  fprintf(fp, "floating = %s\n", s->bar_floating ? "true" : "false");
  kv_quoted(fp, "position", s->bar_position);
  fprintf(fp, "show_workspaces = %s\n", s->show_workspaces ? "true" : "false");
  fprintf(fp, "show_clock = %s\n", s->show_clock ? "true" : "false");
  fprintf(fp, "show_layout = %s\n", s->show_layout ? "true" : "false");
  fprintf(fp, "show_cfg = %s\n", s->show_cfg ? "true" : "false");
  fprintf(fp, "show_cpu_mem = %s\n", s->show_cpu_mem ? "true" : "false");
  fprintf(fp, "show_gpu = %s\n", s->show_gpu ? "true" : "false");
  fprintf(fp, "show_battery = %s\n", s->show_battery ? "true" : "false");
  fprintf(fp, "show_network = %s\n", s->show_network ? "true" : "false");
  fprintf(fp, "show_bluetooth = %s\n", s->show_bluetooth ? "true" : "false");
  fprintf(fp, "show_volume = %s\n", s->show_volume ? "true" : "false");
  fprintf(fp, "show_media = %s\n", s->show_media ? "true" : "false");
  preserve_key_section(s, "status_bar", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[menu]\n");
  kv_quoted(fp, "command", s->menu_command[0] ? s->menu_command : "mmenu");
  preserve_key_section(s, "menu", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");
  if (has_preserved_key_section(s, "stable_black_hole")) {   /* alias section keeps its own unknown keys */
    fprintf(fp, "[stable_black_hole]\n");
    preserve_key_section(s, "stable_black_hole", fp);
    fprintf(fp, "\n");
  }

  fprintf(fp, "[idle]\n");
  fprintf(fp, "lock_timeout = %d\n", clamp_i(s->idle_lock_timeout, 0, 86400));
  fprintf(fp, "respect_inhibitors = %s\n", s->idle_respect_inhibitors ? "true" : "false");
  fprintf(fp, "lock_on_lid_close = %s\n", s->idle_lock_on_lid_close ? "true" : "false");
  kv_quoted(fp, "lock_command", s->lock_command[0] ? s->lock_command : "mlock");
  preserve_key_section(s, "idle", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[lock]\n");
  kv_quoted(fp, "wallpaper", s->lock_wallpaper_path);
  fprintf(fp, "blur_radius = %d\n", clamp_i(s->lock_blur_radius, 0, 20));
  fprintf(fp, "dim_opacity = %.2f\n", clamp_d(s->lock_dim_opacity, 0.0, 0.90));
  fprintf(fp, "show_clock = %s\n", s->lock_show_clock ? "true" : "false");
  fprintf(fp, "clock_24h = %s\n", s->lock_clock_24h ? "true" : "false");
  fprintf(fp, "show_date = %s\n", s->lock_show_date ? "true" : "false");
  fprintf(fp, "show_user = %s\n", s->lock_show_user ? "true" : "false");
  preserve_key_section(s, "lock", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");
  if (has_preserved_key_section(s, "lock_screen")) {   /* alias section keeps its own unknown keys */
    fprintf(fp, "[lock_screen]\n");
    preserve_key_section(s, "lock_screen", fp);
    fprintf(fp, "\n");
  }
  if (has_preserved_key_section(s, "mlock")) {   /* alias section keeps its own unknown keys */
    fprintf(fp, "[mlock]\n");
    preserve_key_section(s, "mlock", fp);
    fprintf(fp, "\n");
  }

  fprintf(fp, "[session]\n");
  kv_quoted(fp, "polkit_agent", s->polkit_agent[0] ? s->polkit_agent : "auto");
  kv_quoted(fp, "secret_service", s->secret_service[0] ? s->secret_service : "auto");
  fprintf(fp, "keyring_lock_with_mlock = %s\n", s->keyring_lock_with_mlock ? "true" : "false");
  preserve_key_section(s, "session", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[sandbox]\n");
  fprintf(fp, "net = %s\n", s->sandbox_net ? "true" : "false");
  fprintf(fp, "gpu = %s\n", s->sandbox_gpu ? "true" : "false");
  fprintf(fp, "audio = %s\n", s->sandbox_audio ? "true" : "false");
  kv_quoted(fp, "clipboard", s->sandbox_clipboard[0] ? s->sandbox_clipboard : "isolated");
  for (int i = 0; i < 9; i++) {
    if (s->sandbox_ws_modes[i][0] && strcmp(s->sandbox_ws_modes[i], "off") != 0) {
      char wk[24];
      snprintf(wk, sizeof(wk), "workspace_%d", i + 1);
      kv_quoted(fp, wk, s->sandbox_ws_modes[i]);
    }
  }
  preserve_key_section(s, "sandbox", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  fprintf(fp, "[keybinds]\n");
  kv_quoted(fp, "terminal", s->kb_terminal);
  kv_quoted(fp, "browser", s->kb_browser);
  kv_quoted(fp, "file_manager", s->kb_file_manager);
  kv_quoted(fp, "launcher", s->kb_launcher);
  kv_quoted(fp, "system_menu", s->kb_system_menu);
  kv_quoted(fp, "config_tui", s->kb_config_tui);
  kv_quoted(fp, "kill_active", s->kb_kill_active);
  kv_quoted(fp, "cycle_layout", s->kb_cycle_layout);
  kv_quoted(fp, "toggle_floating", s->kb_toggle_floating);
  kv_quoted(fp, "fullscreen", s->kb_fullscreen);
  kv_quoted(fp, "lock_screen", s->kb_lock_screen[0] ? s->kb_lock_screen : "Super+L");
  kv_quoted(fp, "toggle_sandbox", s->kb_toggle_sandbox[0] ? s->kb_toggle_sandbox : "Alt+Shift+S");
  kv_quoted(fp, "reload_config", s->kb_reload_config);
  kv_quoted(fp, "exit_compositor", s->kb_exit_compositor);
  int active_binds = 0;
  for (int i = 0; i < s->custom_keybind_count; i++) {
    char ctmp[64], xtmp[256];
    safe_copy(ctmp, sizeof(ctmp), s->custom_keybinds[i].combo);
    safe_copy(xtmp, sizeof(xtmp), s->custom_keybinds[i].command);
    if (trim_inplace(ctmp)[0] == '\0' || trim_inplace(xtmp)[0] == '\0') continue;
    char bbuf[512];
    format_escaped_bind_val(&s->custom_keybinds[i], bbuf, sizeof(bbuf));
    char esc[2 * sizeof(bbuf) + 1];
    escape_quoted(bbuf, esc, sizeof(esc));
    fprintf(fp, "bind = \"%s\"\n", esc);
    active_binds++;
  }
  if (active_binds == 0) {
    fprintf(fp, "# bind = \"Super+S -> mshot --region\"\n");
  }
  preserve_key_section(s, "keybinds", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");

  if (s->outputs_line_count > 0) {
    fprintf(fp, "[outputs]\n");
    for (int i = 0; i < s->outputs_line_count; i++) {
      fprintf(fp, "%s\n", s->outputs_lines[i]);
    }
    fprintf(fp, "\n");
  }
  if (s->includes_line_count > 0) {
    fprintf(fp, "[includes]\n");
    for (int i = 0; i < s->includes_line_count; i++) {
      fprintf(fp, "%s\n", s->includes_lines[i]);
    }
    fprintf(fp, "\n");
  }
  /* re-emit preserved unknown sections / keys / comments */
  if (s->preserved_extra && s->preserved_extra[0]) {
    fprintf(fp, "\n%s", s->preserved_extra);
    if (s->preserved_extra[s->preserved_extra_len-1] != '\n') fprintf(fp, "\n");
  }
}

static bool save_config_atomic_file(const ModernwmConfigState *s,
                                    const char *config_dir,
                                    const char *config_path,
                                    char *err_buf, size_t err_cap) {
  if (!s || !config_path || !config_path[0]) {
    if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "Invalid config destination");
    return false;
  }
  if (config_dir && config_dir[0] && !modernwm_mkdir_p(config_dir)) {
    if (err_buf && err_cap > 0) {
      snprintf(err_buf, err_cap, "Error creating config dir: %.180s", strerror(errno));
    }
    return false;
  }
  char tmp_path[768];
  int nw = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.XXXXXX", config_path);
  if (nw <= 0 || (size_t)nw >= sizeof(tmp_path)) {
    if (err_buf && err_cap > 0) snprintf(err_buf, err_cap, "Config path too long");
    return false;
  }
  /* secure temp: mkstemp O_CREAT|O_EXCL 0600 (no symlink follow / no predictable name) */
  int tfd = mkstemp(tmp_path);
  if (tfd < 0) {
    if (err_buf && err_cap > 0) {
      snprintf(err_buf, err_cap, "Error writing config: %.200s", strerror(errno));
    }
    return false;
  }
  (void)fchmod(tfd, 0600);
  FILE *fp = fdopen(tfd, "w");
  if (!fp) {
    int saved_err = errno;
    close(tfd);
    unlink(tmp_path);
    if (err_buf && err_cap > 0) {
      snprintf(err_buf, err_cap, "Error writing config: %.200s", strerror(saved_err));
    }
    return false;
  }
  write_full_config(fp, s);
  bool write_ok = !ferror(fp) && (fflush(fp) == 0);
  if (write_ok && fsync(fileno(fp)) != 0 && errno != EINVAL && errno != EROFS) {
    write_ok = false;
  }
  if (fclose(fp) != 0) write_ok = false;
  if (!write_ok || rename(tmp_path, config_path) != 0) {
    int saved_err = errno;
    unlink(tmp_path);
    if (err_buf && err_cap > 0) {
      snprintf(err_buf, err_cap, "Error committing config: %.180s", strerror(saved_err));
    }
    return false;
  }
  return true;
}

static void ensure_wallpapers_scanned(void) {
  if (g_scanned_wp_done) return;
  g_scanned_wp_done = true;
  g_scanned_wp_count = modernwm_scan_wallpapers(g_scanned_wallpapers, 32);
}

void tui_rescan_wallpapers(void) {
  g_scanned_wp_done = true;
  g_scanned_wp_count = modernwm_scan_wallpapers(g_scanned_wallpapers, 32);
}

int tui_scanned_wallpaper_count(void) {
  ensure_wallpapers_scanned();
  return g_scanned_wp_count;
}

const char *tui_scanned_wallpaper_path(int idx) {
  ensure_wallpapers_scanned();
  if (idx < 0 || idx >= g_scanned_wp_count) return "";
  return g_scanned_wallpapers[idx];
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

/* A wallpaper path is sent over one-line IPC inside double quotes, and
 * the compositor's quoted-path parser does no escape processing: reject
 * (never escape) control chars (incl. CR/LF, which would split the IPC
 * line) and '"' here instead of corrupting/injecting the request. */
static bool wallpaper_path_ipc_safe(const char *path) {
  if (!path || !path[0]) return false;
  for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
    if (*p < 0x20u || *p == 0x7Fu || *p == '"') return false;
  }
  return true;
}

static bool send_ipc_command(const char *cmd, char *reply, size_t reply_cap) {
  if (reply && reply_cap > 0) reply[0] = '\0';
  /* Line IPC: a CR/LF or other control byte in the command would split
   * the request (or inject a second one). Refuse before connecting. */
  if (cmd) {
    for (const unsigned char *p = (const unsigned char *)cmd; *p; p++) {
      if ((*p < 0x20u && *p != '\t') || *p == 0x7Fu) return false;
    }
  }
  const char *env = getenv("MODERNWM_IPC_SOCK");
  char sock_path[256] = "";
  /* validate socket with lstat(): S_ISSOCK + st_uid==getuid(); no /tmp scan */
  if (env && env[0]) {
    struct stat stbuf;
    if (lstat(env, &stbuf) == 0 && S_ISSOCK(stbuf.st_mode) && stbuf.st_uid == getuid() &&
        strlen(env) < sizeof(sock_path)) {
      safe_copy(sock_path, sizeof(sock_path), env);
    }
  }
  if (!sock_path[0]) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (rt && rt[0]) {                          /* no world-writable /tmp fallback */
      DIR *d = opendir(rt);
      if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
          if (strncmp(ent->d_name, "modernwm-ipc-", 13) == 0 && strstr(ent->d_name, ".sock")) {
            char cand[256];
            int cn = snprintf(cand, sizeof(cand), "%.120s/%.120s", rt, ent->d_name);
            if (cn <= 0 || (size_t)cn >= sizeof(cand)) continue;
            struct stat stbuf;
            if (lstat(cand, &stbuf) == 0 && S_ISSOCK(stbuf.st_mode) && stbuf.st_uid == getuid()) {
              safe_copy(sock_path, sizeof(sock_path), cand);
              break;
            }
          }
        }
        closedir(d);
      }
    }
  }
  if (!sock_path[0]) return false;
  char token[33];
  if (!ipc_load_token(sock_path, token, sizeof(token))) return false;
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return false;
  struct timeval tv = {.tv_sec = 0, .tv_usec = 250000};
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(sock_path) >= sizeof(addr.sun_path)) {
    close(fd);
    return false;
  }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
  bool ok = false;
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
    char wire[832];
    int nw_len = snprintf(wire, sizeof(wire), "MWM1 %s %s\n", token, cmd ? cmd : "");
    if (nw_len > 0 && (size_t)nw_len < sizeof(wire)) {
      ssize_t nw;
      do {
        nw = send(fd, wire, (size_t)nw_len, MSG_NOSIGNAL);
      } while (nw < 0 && errno == EINTR);
      if (nw == nw_len) {
        ok = true;
        if (reply && reply_cap > 1) {
          struct pollfd pfd = {fd, POLLIN, 0};
          int pr;
          do {
            pr = poll(&pfd, 1, 250);
          } while (pr < 0 && errno == EINTR);
          if (pr > 0 && (pfd.revents & POLLIN)) {
            ssize_t nr;
            do {
              nr = read(fd, reply, reply_cap - 1);
            } while (nr < 0 && errno == EINTR);
            if (nr > 0) reply[nr] = '\0';
          }
        }
      }
    }
  }
  close(fd);
  return ok;
}

static bool send_ipc_reload(void) {
  /* Wait for the compositor's ack: a fire-and-forget send+close can lose the
   * request (peer closes before the compositor reads it), and a rejected
   * peer looks identical to success. Requiring the ack lets
   * signal_compositor_usr2() fall back to SIGUSR2 when reload didn't land. */
  char reply[256] = "";
  return send_ipc_command("reload", reply, sizeof(reply)) &&
         strstr(reply, "\"ok\":true") != NULL;
}

static int signal_compositor_usr2(void) {
  /* prefer IPC `reload` first */
  if (send_ipc_reload()) return 1;
  /* Fallback (IPC reload failed): signal only processes that ARE the
   * reload targets, verified by the kernel-owned /proc/<pid>/exe symlink
   * — never by argv[0] from cmdline, which any same-uid process can spoof
   * (audit F10). Same-uid ownership is rechecked, "(deleted)" exes and
   * any candidate that fails a check are skipped. */
  int sent = 0;
  uid_t myuid = getuid();
  DIR *dir = opendir("/proc");
  if (dir) {
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
      if (!isdigit((unsigned char)ent->d_name[0])) continue;
      char *endp = NULL;
      errno = 0;
      long pid_long = strtol(ent->d_name, &endp, 10);
      if (errno == ERANGE || !endp || *endp != '\0' ||
          pid_long <= 1 || pid_long > INT_MAX) continue;
      pid_t pid = (pid_t)pid_long;
      if (pid == getpid()) continue;

      /* check /proc/<pid> ownership: st_uid == getuid() */
      char proc_path[300];
      snprintf(proc_path, sizeof(proc_path), "/proc/%s", ent->d_name);
      struct stat pst;
      if (stat(proc_path, &pst) != 0 || pst.st_uid != myuid) continue;

      char exe_path[300];
      snprintf(exe_path, sizeof(exe_path), "/proc/%s/exe", ent->d_name);
      char exe[512];
      ssize_t nr = readlink(exe_path, exe, sizeof(exe) - 1);
      if (nr <= 0) continue;
      exe[nr] = '\0';
      const char *base = strrchr(exe, '/');
      base = base ? base + 1 : exe;
      if (strcmp(base, "(deleted)") == 0) continue;
      if (strcmp(base, "modernwm-compositor") == 0 ||
          strcmp(base, "mbar") == 0 ||
          strcmp(base, "mnotify") == 0) {
        if (kill(pid, SIGUSR2) == 0) sent++;
      }
    }
    closedir(dir);
  }
  return sent;
}

static bool save_and_reload(const ModernwmConfigState *s, bool *reloaded_flag,
                            char *status, size_t status_cap) {
  return tui_save_and_reload(s, g_config_dir, g_config_path, reloaded_flag, status, status_cap);
}

/* ---------- Public Shared API (for mwm-config-wayland.c) ---------- */

void tui_safe_copy(char *dst, size_t cap, const char *src) { safe_copy(dst, cap, src); }
char *tui_trim_inplace(char *s) { return trim_inplace(s); }
int tui_ci_eq(const char *a, const char *b) { return ci_eq(a, b); }
double tui_clamp_d(double v, double lo, double hi) { return clamp_d(v, lo, hi); }
int tui_clamp_i(int v, int lo, int hi) { return clamp_i(v, lo, hi); }
Rgb tui_mix_rgb(Rgb a, Rgb b, double t) { return mix_rgb(a, b, t); }
void tui_rule_init_empty(DecoRule *r) { rule_init_empty(r); }
void tui_keybind_init_empty(CustomKeybind *kb) { keybind_init_empty(kb); }
const char *tui_tristate_str(TriState t) { return tristate_str(t); }
const TuiPalette *tui_find_palette(const char *id) { return find_palette(id); }
bool tui_send_ipc_command(const char *cmd) { return send_ipc_command(cmd, NULL, 0); }
bool tui_wallpaper_path_ipc_safe(const char *path) { return wallpaper_path_ipc_safe(path); }
int tui_find_tab_index(const char *name) {
  if (!name || !name[0]) return 0;
  for (int i = 0; i < TAB_COUNT; i++) {
    if (ci_eq(name, TABS[i]) || ci_eq(name, TAB_LABELS[i])) return i;
  }
  if (ci_eq(name, "borders") || ci_eq(name, "fx")) return 1;
  if (ci_eq(name, "palette") || ci_eq(name, "theme")) return 3;
  if (ci_eq(name, "bar") || ci_eq(name, "mbar")) return 4;
  if (ci_eq(name, "keys") || ci_eq(name, "binds")) return 5;
  if (ci_eq(name, "display") || ci_eq(name, "gpu")) return 6;
  if (ci_eq(name, "lock") || ci_eq(name, "idle") || ci_eq(name, "lockscreen") ||
      ci_eq(name, "lock_screen") || ci_eq(name, "mlock")) return 7;
  return 0;
}

/* returns true if name maps to a known tab (including aliases) */
bool tui_tab_name_valid(const char *name) {
  if (!name || !name[0]) return false;
  for (int i = 0; i < TAB_COUNT; i++)
    if (ci_eq(name, TABS[i]) || ci_eq(name, TAB_LABELS[i])) return true;
  if (ci_eq(name, "borders") || ci_eq(name, "fx")) return true;
  if (ci_eq(name, "palette") || ci_eq(name, "theme")) return true;
  if (ci_eq(name, "bar") || ci_eq(name, "mbar")) return true;
  if (ci_eq(name, "keys") || ci_eq(name, "binds")) return true;
  if (ci_eq(name, "display") || ci_eq(name, "gpu")) return true;
  if (ci_eq(name, "lock") || ci_eq(name, "idle") || ci_eq(name, "lockscreen") ||
      ci_eq(name, "lock_screen") || ci_eq(name, "mlock")) return true;
  return false;
}

bool tui_load_config(ModernwmConfigState *s, const char *config_path) {
  safe_copy(g_config_path, sizeof(g_config_path), config_path);
  return load_config(s);
}

void tui_write_full_config(FILE *fp, const ModernwmConfigState *s) {
  write_full_config(fp, s);
}

bool tui_save_and_reload(const ModernwmConfigState *s, const char *config_dir,
                         const char *config_path, bool *reloaded_flag,
                         char *status, size_t status_cap) {
  char err[256] = "";
  if (!save_config_atomic_file(s, config_dir, config_path, err, sizeof(err))) {
    if (reloaded_flag) *reloaded_flag = false;
    if (status && status_cap > 0) snprintf(status, status_cap, "%s", err);
    return false;   /* save failed */
  }

  if (signal_compositor_usr2() > 0) {
    if (reloaded_flag) *reloaded_flag = true;
    if (status && status_cap > 0) {
      snprintf(status, status_cap, "Saved modernwm.config + reloaded ModernWM (SIGUSR2)");
    }
  } else {
    if (reloaded_flag) *reloaded_flag = true;
    if (status && status_cap > 0) {
      snprintf(status, status_cap, "Saved modernwm.config cleanly");
    }
  }
  return true;   /* save succeeded */
}

/* ---------- 2D TrueColor Cell Canvas Drawing Primitives ---------- */

static void canvas_clear(Canvas *cv, Rgb bg, Rgb fg) {
  int total = cv->cols * cv->rows;
  for (int i = 0; i < total; i++) {
    cv->cells[i].utf8[0] = ' ';
    cv->cells[i].utf8[1] = '\0';
    cv->cells[i].fg = fg;
    cv->cells[i].bg = bg;
    cv->cells[i].bold = false;
    cv->cells[i].dim = false;
    cv->cells[i].is_cont = false;
  }
}

static size_t utf8_decode_cp(const char *s, uint32_t *out_cp) {
  const unsigned char *u = (const unsigned char *)s;
  if (!u || !u[0]) { *out_cp = 0; return 0; }
  if (u[0] < 0x80u) { *out_cp = u[0]; return 1; }
  if ((u[0] & 0xE0u) == 0xC0u && (u[1] & 0xC0u) == 0x80u) {
    *out_cp = ((uint32_t)(u[0] & 0x1Fu) << 6) | (uint32_t)(u[1] & 0x3Fu);
    return 2;
  }
  if ((u[0] & 0xF0u) == 0xE0u && (u[1] & 0xC0u) == 0x80u && (u[2] & 0xC0u) == 0x80u) {
    *out_cp = ((uint32_t)(u[0] & 0x0Fu) << 12) | ((uint32_t)(u[1] & 0x3Fu) << 6) |
              (uint32_t)(u[2] & 0x3Fu);
    return 3;
  }
  if ((u[0] & 0xF8u) == 0xF0u && (u[1] & 0xC0u) == 0x80u &&
      (u[2] & 0xC0u) == 0x80u && (u[3] & 0xC0u) == 0x80u) {
    *out_cp = ((uint32_t)(u[0] & 0x07u) << 18) | ((uint32_t)(u[1] & 0x3Fu) << 12) |
              ((uint32_t)(u[2] & 0x3Fu) << 6) | (uint32_t)(u[3] & 0x3Fu);
    return 4;
  }
  *out_cp = 0xFFFDu;
  return 1;
}

static int utf8_cp_width(uint32_t cp) {
  if (cp == 0) return 0;
  if ((cp >= 0x0300u && cp <= 0x036Fu) ||
      (cp >= 0x1AB0u && cp <= 0x1AFFu) ||
      (cp >= 0x1DC0u && cp <= 0x1DFFu) ||
      (cp >= 0x20D0u && cp <= 0x20FFu) ||
      (cp >= 0xFE00u && cp <= 0xFE0Fu) ||
      cp == 0x200Du || cp == 0x200Bu || cp == 0x200Cu) {
    return 0;
  }
  if ((cp >= 0x1F300u && cp <= 0x1FAFFu) ||
      (cp >= 0x231Au && cp <= 0x231Bu) ||
      (cp >= 0x23E9u && cp <= 0x23F3u) ||
      (cp >= 0x23F8u && cp <= 0x23FAu) ||
      cp == 0x2600u || cp == 0x2601u || cp == 0x2614u || cp == 0x2615u ||
      cp == 0x26A1u || cp == 0x2699u || cp == 0x2B50u || cp == 0x2B55u ||
      (cp >= 0x2700u && cp <= 0x27BFu && cp != 0x2713u && cp != 0x2715u) ||
      (cp >= 0x1100u && cp <= 0x115Fu) ||
      (cp >= 0x2E80u && cp <= 0xA4CFu) ||
      (cp >= 0xAC00u && cp <= 0xD7A3u) ||
      (cp >= 0xF900u && cp <= 0xFAFFu) ||
      (cp >= 0xFE10u && cp <= 0xFE19u) ||
      (cp >= 0xFE30u && cp <= 0xFE6Fu) ||
      (cp >= 0xFF00u && cp <= 0xFF60u)) {
    return 2;
  }
  return 1;
}

static void canvas_put(Canvas *cv, int x, int y, const char *glyph,
                       Rgb fg, Rgb bg, bool bold, bool dim,
                       int cx0, int cy0, int cx1, int cy1) {
  if (x < cx0 || x >= cx1 || y < cy0 || y >= cy1) return;
  if (x < 0 || x >= cv->cols || y < 0 || y >= cv->rows) return;
  TermCell *c = &cv->cells[y * cv->cols + x];
  if (c->is_cont && x > 0) {
    TermCell *prev = &cv->cells[y * cv->cols + (x - 1)];
    prev->utf8[0] = ' ';
    prev->utf8[1] = '\0';
  }
  c->is_cont = false;
  if (glyph && glyph[0]) {
    safe_copy(c->utf8, sizeof(c->utf8), glyph);
  }
  c->fg = fg;
  c->bg = bg;
  c->bold = bold;
  c->dim = dim;
}

static void canvas_fill_rect(Canvas *cv, int x, int y, int w, int h, Rgb bg,
                             int cx0, int cy0, int cx1, int cy1) {
  int x0 = x > cx0 ? x : cx0;
  int y0 = y > cy0 ? y : cy0;
  int x1 = (x + w) < cx1 ? (x + w) : cx1;
  int y1 = (y + h) < cy1 ? (y + h) : cy1;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > cv->cols) x1 = cv->cols;
  if (y1 > cv->rows) y1 = cv->rows;
  for (int py = y0; py < y1; py++) {
    for (int px = x0; px < x1; px++) {
      TermCell *c = &cv->cells[py * cv->cols + px];
      c->utf8[0] = ' ';
      c->utf8[1] = '\0';
      c->bg = bg;
      c->bold = false;
      c->dim = false;
      c->is_cont = false;
    }
  }
}

static void canvas_draw_box(Canvas *cv, int x, int y, int w, int h,
                            Rgb border_fg, Rgb fill_bg, bool rounded,
                            int cx0, int cy0, int cx1, int cy1) {
  if (w < 2 || h < 2) return;
  canvas_fill_rect(cv, x, y, w, h, fill_bg, cx0, cy0, cx1, cy1);
  const char *tl = rounded ? "╭" : "┌";
  const char *tr = rounded ? "╮" : "┐";
  const char *bl = rounded ? "╰" : "└";
  const char *br = rounded ? "╯" : "┘";

  canvas_put(cv, x, y, tl, border_fg, fill_bg, false, false, cx0, cy0, cx1, cy1);
  canvas_put(cv, x + w - 1, y, tr, border_fg, fill_bg, false, false, cx0, cy0, cx1, cy1);
  canvas_put(cv, x, y + h - 1, bl, border_fg, fill_bg, false, false, cx0, cy0, cx1, cy1);
  canvas_put(cv, x + w - 1, y + h - 1, br, border_fg, fill_bg, false, false, cx0, cy0, cx1, cy1);

  for (int px = x + 1; px < x + w - 1; px++) {
    canvas_put(cv, px, y, "─", border_fg, fill_bg, false, false, cx0, cy0, cx1, cy1);
    canvas_put(cv, px, y + h - 1, "─", border_fg, fill_bg, false, false, cx0, cy0, cx1, cy1);
  }
  for (int py = y + 1; py < y + h - 1; py++) {
    canvas_put(cv, x, py, "│", border_fg, fill_bg, false, false, cx0, cy0, cx1, cy1);
    canvas_put(cv, x + w - 1, py, "│", border_fg, fill_bg, false, false, cx0, cy0, cx1, cy1);
  }
}

static int utf8_char_count(const char *s) {
  if (!s) return 0;
  int w = 0;
  size_t i = 0;
  while (s[i]) {
    uint32_t cp = 0;
    size_t clen = utf8_decode_cp(s + i, &cp);
    if (clen == 0) break;
    w += utf8_cp_width(cp);
    i += clen;
  }
  return w;
}

size_t tui_utf8_decode_cp(const char *s, uint32_t *out_cp) {
  return utf8_decode_cp(s, out_cp);
}

int tui_utf8_char_count(const char *s) {
  return utf8_char_count(s);
}

static void canvas_draw_text(Canvas *cv, int x, int y, int max_w, const char *s,
                             Rgb fg, Rgb bg, bool bold, bool dim,
                             int cx0, int cy0, int cx1, int cy1) {
  if (!s || max_w <= 0) return;
  int col = 0;
  size_t i = 0;
  int last_col = -1;
  while (s[i] && col < max_w) {
    uint32_t cp = 0;
    size_t clen = utf8_decode_cp(s + i, &cp);
    if (clen == 0) break;
    int cw = utf8_cp_width(cp);

    char g[16];
    if (clen >= sizeof(g)) clen = sizeof(g) - 1;
    memcpy(g, s + i, clen);
    g[clen] = '\0';

    if (cw == 0) {
      if (last_col >= 0 && x + last_col >= cx0 && x + last_col < cx1 &&
          y >= cy0 && y < cy1 && x + last_col >= 0 && x + last_col < cv->cols &&
          y >= 0 && y < cv->rows) {
        TermCell *pc = &cv->cells[y * cv->cols + (x + last_col)];
        size_t plen = strlen(pc->utf8);
        if (plen + clen < sizeof(pc->utf8)) {
          memcpy(pc->utf8 + plen, g, clen + 1);
        }
      }
      i += clen;
      continue;
    }

    if (cw == 2 && col + 2 > max_w) break;

    canvas_put(cv, x + col, y, g, fg, bg, bold, dim, cx0, cy0, cx1, cy1);
    last_col = col;
    if (cw == 2 && col + 1 < max_w && x + col + 1 >= cx0 && x + col + 1 < cx1 &&
        y >= cy0 && y < cy1 && x + col + 1 >= 0 && x + col + 1 < cv->cols &&
        y >= 0 && y < cv->rows) {
      TermCell *cc = &cv->cells[y * cv->cols + (x + col + 1)];
      cc->utf8[0] = ' ';
      cc->utf8[1] = '\0';
      cc->fg = fg;
      cc->bg = bg;
      cc->bold = bold;
      cc->dim = dim;
      cc->is_cont = true;
    }
    col += cw;
    i += clen;
  }
}

static void canvas_draw_text_right(Canvas *cv, int right_x_excl, int y, int max_w,
                                   const char *s, Rgb fg, Rgb bg, bool bold, bool dim,
                                   int cx0, int cy0, int cx1, int cy1) {
  if (!s || max_w <= 0) return;
  int len = utf8_char_count(s);
  int draw_w = len < max_w ? len : max_w;
  int sx = right_x_excl - draw_w;
  canvas_draw_text(cv, sx, y, draw_w, s, fg, bg, bold, dim, cx0, cy0, cx1, cy1);
}

static void sb_init(StrBuf *sb, char *backing, size_t cap) {
  sb->data = backing;
  sb->len = 0;
  sb->cap = cap;
  if (cap > 0) sb->data[0] = '\0';
}

static void sb_append_n(StrBuf *sb, const char *s, size_t n) {
  if (!s || n == 0 || sb->len + 1 >= sb->cap) return;
  size_t avail = sb->cap - 1 - sb->len;
  if (n > avail) n = avail;
  memcpy(sb->data + sb->len, s, n);
  sb->len += n;
  sb->data[sb->len] = '\0';
}

static void sb_append(StrBuf *sb, const char *s) {
  if (s) sb_append_n(sb, s, strlen(s));
}

static void sb_printf(StrBuf *sb, const char *fmt, ...) {
  if (sb->len + 1 >= sb->cap) return;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(sb->data + sb->len, sb->cap - sb->len, fmt, ap);
  va_end(ap);
  if (n > 0) {
    size_t added = (size_t)n;
    if (added >= sb->cap - sb->len) added = sb->cap - 1 - sb->len;
    sb->len += added;
  }
}

static inline bool rgb_eq(Rgb a, Rgb b) {
  return a.r == b.r && a.g == b.g && a.b == b.b;
}

/* Config strings (paths, rules, binds) are drawn into cells and then
 * emitted raw — an ESC/OSC sequence in a value would inject terminal
 * escapes on open (audit F9). Neutralise at the sink: any C0/C1 control
 * codepoint (incl. ESC and the C1 range U+0080..U+009F) or invalid byte
 * in a cell is emitted as a space, preserving cell layout; all other
 * bytes pass through unchanged. */
static void sb_append_sanitized_cell(StrBuf *sb, const char *s) {
  if (!s) return;
  size_t i = 0;
  while (s[i]) {
    uint32_t cp = 0;
    size_t clen = utf8_decode_cp(s + i, &cp);
    if (clen == 0) break;
    bool bad = (cp < 0x20u) || (cp == 0x7Fu) || (cp >= 0x80u && cp <= 0x9Fu);
    /* utf8_decode_cp() yields U+FFFD with clen==1 for an invalid lead byte;
     * a genuine U+FFFD encodes as 3 bytes, so clen==1+FFFD means raw junk */
    if (cp == 0xFFFDu && clen == 1 && (unsigned char)s[i] >= 0x80u) bad = true;
    if (bad) {
      sb_append_n(sb, " ", 1);
    } else {
      sb_append_n(sb, s + i, clen);
    }
    i += clen;
  }
}

static void flush_canvas(const Canvas *cv, const TuiPalette *pal) {
  static char frame_backing[FRAME_CAP];
  StrBuf fb;
  sb_init(&fb, frame_backing, sizeof(frame_backing));

  sb_printf(&fb, "\x1b]11;#%02x%02x%02x\x07", pal->void_bg.r, pal->void_bg.g, pal->void_bg.b);
  sb_append(&fb, "\x1b]0;mwm-config-cli — ModernWM Configuration\x07");
  sb_append(&fb, "\x1b[?2026h\x1b[H");

  Rgb cur_fg = {-1, -1, -1};
  Rgb cur_bg = {-1, -1, -1};
  bool cur_bold = false;
  bool cur_dim = false;

  for (int r = 0; r < cv->rows; r++) {
    if (r > 0) sb_append(&fb, "\r\n");
    for (int c = 0; c < cv->cols; c++) {
      const TermCell *cell = &cv->cells[r * cv->cols + c];
      if (cell->is_cont) continue;
      if (cell->bold != cur_bold || cell->dim != cur_dim) {
        sb_append(&fb, "\x1b[0m");
        cur_fg = (Rgb){-1, -1, -1};
        cur_bg = (Rgb){-1, -1, -1};
        cur_bold = cell->bold;
        cur_dim = cell->dim;
        if (cur_bold) sb_append(&fb, "\x1b[1m");
        if (cur_dim) sb_append(&fb, "\x1b[2m");
      }
      if (!rgb_eq(cell->fg, cur_fg)) {
        cur_fg = cell->fg;
        sb_printf(&fb, "\x1b[38;2;%d;%d;%dm", cur_fg.r, cur_fg.g, cur_fg.b);
      }
      if (!rgb_eq(cell->bg, cur_bg)) {
        cur_bg = cell->bg;
        sb_printf(&fb, "\x1b[48;2;%d;%d;%dm", cur_bg.r, cur_bg.g, cur_bg.b);
      }
      sb_append_sanitized_cell(&fb, cell->utf8);
    }
  }
  sb_append(&fb, "\x1b[0m\x1b[?2026l");

  size_t written = 0;
  while (written < fb.len) {
    ssize_t w = write(STDOUT_FILENO, fb.data + written, fb.len - written);
    if (w < 0) {
      if (errno == EINTR) continue;             /* retry on EINTR */
      if (errno == EAGAIN) {                     /* retry on EAGAIN */
        struct pollfd pfd = { STDOUT_FILENO, POLLOUT, 0 };
        int pr; do { pr = poll(&pfd, 1, -1); } while (pr < 0 && errno == EINTR);
        continue;
      }
      break;
    }
    if (w == 0) break;
    written += (size_t)w;
  }
}

/* ---------- Widget Layout Builder ---------- */

static Widget *add_widget(Widget *arr, int *cnt, WidgetKind kind, bool focusable,
                          int x, int y, int w, int h) {
  if (*cnt >= MAX_WIDGETS) return NULL;
  Widget *wg = &arr[*cnt];
  memset(wg, 0, sizeof(*wg));
  wg->id = (*cnt)++;
  wg->kind = kind;
  wg->focusable = focusable;
  wg->x = x;
  wg->y = y;
  wg->w = w;
  wg->h = h;
  wg->draw_border = true;
  wg->rule_idx = -1;
  wg->keybind_idx = -1;
  wg->palette_idx = -1;
  return wg;
}

static void add_title(Widget *arr, int *cnt, int *y_io, int x, int w,
                      const char *title, const char *subtitle) {
  Widget *wg = add_widget(arr, cnt, WK_LABEL, false, x, *y_io, w, subtitle ? 2 : 1);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), title);
  if (subtitle) safe_copy(wg->sublabel, sizeof(wg->sublabel), subtitle);
  *y_io += (subtitle ? 2 : 1) + 1;
}

static void add_toggle_card(Widget *arr, int *cnt, int x, int y, int w,
                            const char *label, bool *bptr, Rgb bg) {
  Widget *wg = add_widget(arr, cnt, WK_TOGGLE_CARD, true, x, y, w, 3);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), label);
  wg->bptr = bptr;
  wg->card_bg = bg;
}

static void add_slider_int(Widget *arr, int *cnt, int x, int y, int w,
                           const char *label, int *iptr, double step,
                           double minv, double maxv, Rgb bg) {
  Widget *wg = add_widget(arr, cnt, WK_SLIDER_CARD, true, x, y, w, 4);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), label);
  wg->iptr = iptr;
  wg->is_int = true;
  wg->step = step;
  wg->minv = minv;
  wg->maxv = maxv;
  wg->card_bg = bg;
}

static void add_slider_dbl(Widget *arr, int *cnt, int x, int y, int w,
                           const char *label, double *dptr, double step,
                           double minv, double maxv, Rgb bg) {
  Widget *wg = add_widget(arr, cnt, WK_SLIDER_CARD, true, x, y, w, 4);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), label);
  wg->dptr = dptr;
  wg->is_int = false;
  wg->step = step;
  wg->minv = minv;
  wg->maxv = maxv;
  wg->card_bg = bg;
}

static void add_seg_str(Widget *arr, int *cnt, int x, int y, int w,
                        const char *label, char *sptr, size_t scap,
                        const char *val, Rgb bg) {
  Widget *wg = add_widget(arr, cnt, WK_SEGMENT_BTN, true, x, y, w, 3);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), label);
  wg->sptr = sptr;
  wg->scap = scap;
  wg->seg_val = val;
  wg->card_bg = bg;
}

static void add_seg_int(Widget *arr, int *cnt, int x, int y, int w,
                        const char *label, int *iptr, int choice, Rgb bg) {
  Widget *wg = add_widget(arr, cnt, WK_SEGMENT_BTN, true, x, y, w, 3);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), label);
  wg->iptr = iptr;
  wg->int_choice = choice;
  wg->card_bg = bg;
}

static void add_input_box(Widget *arr, int *cnt, int x, int y, int w,
                          const char *label, const char *placeholder,
                          char *sptr, size_t scap, Rgb bg) {
  Widget *wg = add_widget(arr, cnt, WK_INPUT_BOX, true, x, y, w, 3);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), label ? label : "");
  safe_copy(wg->placeholder, sizeof(wg->placeholder), placeholder ? placeholder : "");
  wg->sptr = sptr;
  wg->scap = scap;
  wg->card_bg = bg;
}

static void add_tristate_btn(Widget *arr, int *cnt, int x, int y, int w,
                             const char *label, TriState *tptr, Rgb bg) {
  Widget *wg = add_widget(arr, cnt, WK_TRISTATE_BTN, true, x, y, w, 3);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), label);
  wg->tptr = tptr;
  wg->card_bg = bg;
}

static void add_opt_int_box(Widget *arr, int *cnt, int x, int y, int w,
                            const char *label, bool *has_ptr, int *iptr,
                            double step, double minv, double maxv, Rgb bg) {
  Widget *wg = add_widget(arr, cnt, WK_OPTNUM_BOX, true, x, y, w, 3);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), label);
  wg->has_ptr = has_ptr;
  wg->iptr = iptr;
  wg->is_int = true;
  wg->step = step;
  wg->minv = minv;
  wg->maxv = maxv;
  wg->card_bg = bg;
}

static void add_opt_dbl_box(Widget *arr, int *cnt, int x, int y, int w,
                            const char *label, bool *has_ptr, double *dptr,
                            double step, double minv, double maxv, Rgb bg) {
  Widget *wg = add_widget(arr, cnt, WK_OPTNUM_BOX, true, x, y, w, 3);
  if (!wg) return;
  safe_copy(wg->label, sizeof(wg->label), label);
  wg->has_ptr = has_ptr;
  wg->dptr = dptr;
  wg->is_int = false;
  wg->step = step;
  wg->minv = minv;
  wg->maxv = maxv;
  wg->card_bg = bg;
}

static int build_tab_layout(ModernwmConfigState *s, int tab_idx, int pane_w,
                            const TuiPalette *pal, Widget *arr, int *out_canvas_h) {
  int cnt = 0;
  int pad = 2;
  int cw = pane_w - pad * 2;
  if (cw < 36) cw = 36;
  int y = 1;

  int gap = 1;
  int col2_w = (cw - gap) / 2;
  int col2_x1 = pad + col2_w + gap;
  int col2_w2 = cw - (col2_w + gap);

  int col3_w = (cw - gap * 2) / 3;
  int col3_x1 = pad + col3_w + gap;
  int col3_x2 = col3_x1 + col3_w + gap;
  int col3_w3 = cw - (col3_w * 2 + gap * 2);

  const char *tab = TABS[tab_idx];

  if (strcmp(tab, "wallpaper") == 0) {
    add_title(arr, &cnt, &y, pad, cw, "[wallpaper] Built-in Wallpaper Setter, Workspaces & Palette",
              "Configure desktop wallpaper image, scaling mode, background hex, workspaces, and theme palette.");

    add_input_box(arr, &cnt, pad, y, cw, "wallpaper path",
                  "~/Pictures/Wallpapers/bg.png (blank = palette gradient)",
                  s->wallpaper_path, sizeof(s->wallpaper_path), pal->panel_bg);
    y += 3;

    Widget *mlbl = add_widget(arr, &cnt, WK_LABEL, false, pad, y, cw, 1);
    if (mlbl) safe_copy(mlbl->sublabel, sizeof(mlbl->sublabel), "scaling mode (fill | fit | stretch | center | tile | solid)");
    y += 1;
    static const char *wmodes[6] = {"fill", "fit", "stretch", "center", "tile", "solid"};
    int mw6 = (cw - 5) / 6;
    if (mw6 < 6) {
      for (int i = 0; i < 6; i++) {
        int col = i % 3;
        int mx = pad + col * (col3_w + gap);
        int mw = (col == 2) ? col3_w3 : col3_w;
        add_seg_str(arr, &cnt, mx, y, mw, wmodes[i], s->wallpaper_mode, sizeof(s->wallpaper_mode), wmodes[i], pal->panel_bg);
        if (col == 2) y += 3;
      }
    } else {
      for (int i = 0; i < 6; i++) {
        int mx = pad + i * (mw6 + 1);
        int mw = (i == 5) ? (cw - i * (mw6 + 1)) : mw6;
        add_seg_str(arr, &cnt, mx, y, mw, wmodes[i], s->wallpaper_mode, sizeof(s->wallpaper_mode), wmodes[i], pal->panel_bg);
      }
      y += 3;
    }
    y += 1;

    add_input_box(arr, &cnt, pad, y, col2_w, "bg / letterbox hex",
                  "blank = palette void_bg", s->wallpaper_color, sizeof(s->wallpaper_color), pal->panel_bg);
    if (cnt > 0) arr[cnt - 1].is_hex_opt = true;
    add_seg_str(arr, &cnt, col2_x1, y, col2_w2, "Clear Image (Gradient)",
                s->wallpaper_path, sizeof(s->wallpaper_path), "", pal->panel_bg);
    y += 4;

    int wp_n = tui_scanned_wallpaper_count();
    if (wp_n > 0) {
      Widget *qlbl = add_widget(arr, &cnt, WK_LABEL, false, pad, y, cw, 1);
      if (qlbl) snprintf(qlbl->sublabel, sizeof(qlbl->sublabel),
                         "Quick-pick discovered wallpapers (%d found in ~/Pictures / /usr/share/backgrounds)", wp_n);
      y += 1;
      int show_n = wp_n > 6 ? 6 : wp_n;
      for (int i = 0; i < show_n; i += 2) {
        const char *p0 = tui_scanned_wallpaper_path(i);
        const char *b0 = strrchr(p0, '/');
        b0 = b0 ? b0 + 1 : p0;
        add_seg_str(arr, &cnt, pad, y, col2_w, b0, s->wallpaper_path, sizeof(s->wallpaper_path), p0, pal->panel_bg);
        if (i + 1 < show_n) {
          const char *p1 = tui_scanned_wallpaper_path(i + 1);
          const char *b1 = strrchr(p1, '/');
          b1 = b1 ? b1 + 1 : p1;
          add_seg_str(arr, &cnt, col2_x1, y, col2_w2, b1, s->wallpaper_path, sizeof(s->wallpaper_path), p1, pal->panel_bg);
        }
        y += 3;
      }
      y += 1;
    }

    Widget *wslbl = add_widget(arr, &cnt, WK_LABEL, false, pad, y, cw, 1);
    if (wslbl) safe_copy(wslbl->sublabel, sizeof(wslbl->sublabel), "[workspaces] count (Alt+1..9 switch, Alt+Shift+1..9 move)");
    y += 1;
    int bw = (cw - 8) / 9;
    if (bw < 4) bw = 4;
    for (int n = 1; n <= MODERNWM_MAX_WORKSPACES; n++) {
      char nb[8];
      snprintf(nb, sizeof(nb), "%d", n);
      int bx = pad + (n - 1) * (bw + 1);
      int cur_bw = (n == MODERNWM_MAX_WORKSPACES && bx + bw < pad + cw) ? (pad + cw - bx) : bw;
      add_seg_int(arr, &cnt, bx, y, cur_bw, nb, &s->workspace_count, n, pal->panel_bg);
    }
    y += 4;
  } else if (strcmp(tab, "colors") == 0) {
    add_title(arr, &cnt, &y, pad, cw, "[palette] Theme Presets & Chromatic Colors",
              "Choose a preset or customize all 8 compositor colors (use Wayland GUI for Chromatic Wheel).");

    int pcols = cw >= 78 ? 3 : 2;
    int pw = (cw - gap * (pcols - 1)) / pcols;
    for (int i = 0; i <= PALETTE_COUNT; i++) {
      int col = i % pcols;
      int px = pad + col * (pw + gap);
      int cur_pw = (col == pcols - 1) ? (cw - col * (pw + gap)) : pw;
      Widget *wg = add_widget(arr, &cnt, WK_PALETTE_CARD, true, px, y, cur_pw, 3);
      if (wg) {
        safe_copy(wg->label, sizeof(wg->label), i < PALETTE_COUNT ? PALETTES[i].name : "Custom");
        wg->palette_idx = i;
        wg->card_bg = pal->panel_bg;
      }
      if (col == pcols - 1 || i == PALETTE_COUNT) y += 3;
    }
    y += 1;

    Widget *phex_lbl = add_widget(arr, &cnt, WK_LABEL, false, pad, y, cw, 1);
    if (phex_lbl) safe_copy(phex_lbl->sublabel, sizeof(phex_lbl->sublabel), "[palette] Custom Colors (#RRGGBB — auto-selects Custom)");
    y += 1;
    struct { const char *lbl; char *ptr; size_t cap; } pcols_cfg[] = {
      {"void_bg", s->pal_void_bg, sizeof(s->pal_void_bg)},
      {"surface_bg", s->pal_surface_bg, sizeof(s->pal_surface_bg)},
      {"panel_bg", s->pal_panel_bg, sizeof(s->pal_panel_bg)},
      {"border_color", s->pal_border_color, sizeof(s->pal_border_color)},
      {"accent_color", s->pal_accent_color, sizeof(s->pal_accent_color)},
      {"secondary_color", s->pal_secondary_color, sizeof(s->pal_secondary_color)},
      {"text_color", s->pal_text_color, sizeof(s->pal_text_color)},
      {"muted_color", s->pal_muted_color, sizeof(s->pal_muted_color)},
    };
    int phex_n = (int)(sizeof(pcols_cfg) / sizeof(pcols_cfg[0]));
    for (int i = 0; i < phex_n; i += 2) {
      add_input_box(arr, &cnt, pad, y, col2_w, pcols_cfg[i].lbl, "#RRGGBB", pcols_cfg[i].ptr, pcols_cfg[i].cap, pal->panel_bg);
      if (cnt > 0) arr[cnt - 1].is_palette_hex = true;
      if (i + 1 < phex_n) {
        add_input_box(arr, &cnt, col2_x1, y, col2_w2, pcols_cfg[i + 1].lbl, "#RRGGBB", pcols_cfg[i + 1].ptr, pcols_cfg[i + 1].cap, pal->panel_bg);
        if (cnt > 0) arr[cnt - 1].is_palette_hex = true;
      }
      y += 3;
    }
    y += 1;
  } else if (strcmp(tab, "decoration") == 0) {
    add_title(arr, &cnt, &y, pad, cw, "[decoration] Window Effects, Chromatic Borders & App Rules",
              "Global blur & opacity default OFF/1.00. Choose from 8 border styles and custom rules.");

    int gd_y = y;
    Widget *gd_frame = add_widget(arr, &cnt, WK_FRAME, false, pad, gd_y, cw, 14);
    if (gd_frame) {
      safe_copy(gd_frame->label, sizeof(gd_frame->label), "Global Defaults (Borders, Rounding, Blur & Opacity)");
      safe_copy(gd_frame->sublabel, sizeof(gd_frame->sublabel), "Inherited unless overridden below");
      gd_frame->card_bg = pal->panel_bg;
    }

    int inner_x = pad + 2;
    int inner_w = cw - 4;
    int iw2 = (inner_w - 1) / 2;
    int ix2 = inner_x + iw2 + 1;
    int iw2b = inner_w - (iw2 + 1);

    int iw3 = (inner_w - 2) / 3;
    int ix3_1 = inner_x + iw3 + 1;
    int ix3_2 = ix3_1 + iw3 + 1;
    int iw3c = inner_w - (iw3 * 2 + 2);

    int gy = gd_y + 2;
    add_slider_int(arr, &cnt, inner_x, gy, iw2, "rounding (px)", &s->rounding, 1, 0, 28, pal->surface_bg);
    add_slider_int(arr, &cnt, ix2, gy, iw2b, "border_size (px)", &s->border_size, 1, 0, 10, pal->surface_bg);
    gy += 4;
    add_slider_int(arr, &cnt, inner_x, gy, iw2, "border_angle (deg)", &s->border_angle, 15, 0, 360, pal->surface_bg);
    add_slider_dbl(arr, &cnt, ix2, gy, iw2b, "active_opacity", &s->active_opacity, 0.02, 0.30, 1.00, pal->surface_bg);
    gy += 4;
    Widget *bslider = add_widget(arr, &cnt, WK_SLIDER_CARD, true, inner_x, gy, iw2, 4);
    if (bslider) {
      safe_copy(bslider->label, sizeof(bslider->label), "blur_size (px)");
      bslider->iptr = &s->blur_size;
      bslider->is_int = true;
      bslider->step = 1;
      bslider->minv = 1;
      bslider->maxv = 24;
      bslider->card_bg = pal->surface_bg;
      bslider->show_passes_suffix = true;
      bslider->passes_ptr = &s->blur_passes;
    }
    add_slider_int(arr, &cnt, ix2, gy, iw2b, "blur_passes (1 - 4)", &s->blur_passes, 1, 1, 4, pal->surface_bg);
    gy += 4;
    add_toggle_card(arr, &cnt, inner_x, gy, iw3, "blur", &s->blur, pal->surface_bg);
    add_toggle_card(arr, &cnt, ix3_1, gy, iw3, "dim_inactive", &s->dim_inactive, pal->surface_bg);
    add_toggle_card(arr, &cnt, ix3_2, gy, iw3c, "shadow", &s->shadow, pal->surface_bg);
    gy += 4;

    Widget *bslbl = add_widget(arr, &cnt, WK_LABEL, false, inner_x, gy, inner_w, 1);
    if (bslbl) safe_copy(bslbl->sublabel, sizeof(bslbl->sublabel), "border_style (8 styles) & custom border hex overrides (blank = palette)");
    gy += 1;
    int iw4 = (inner_w - 3) / 4;
    static const char *bstyle_ids[8] = {
      "dual-diagonal", "dual-split", "solid", "bevel",
      "chromatic-ring", "chromatic-gradient", "neon-glow", "double-frame"
    };
    for (int row = 0; row < 2; row++) {
      for (int i = 0; i < 4; i++) {
        int bx = inner_x + i * (iw4 + 1);
        int cur_bw = (i == 3) ? (inner_w - i * (iw4 + 1)) : iw4;
        const char *st = bstyle_ids[row * 4 + i];
        add_seg_str(arr, &cnt, bx, gy, cur_bw, st, s->border_style, sizeof(s->border_style), st, pal->surface_bg);
      }
      gy += 3;
    }

    add_input_box(arr, &cnt, inner_x, gy, iw3, "color_a", "inherit", s->border_color_a, sizeof(s->border_color_a), pal->surface_bg);
    if (cnt > 0) arr[cnt - 1].is_hex_opt = true;
    add_input_box(arr, &cnt, ix3_1, gy, iw3, "color_b", "inherit", s->border_color_b, sizeof(s->border_color_b), pal->surface_bg);
    if (cnt > 0) arr[cnt - 1].is_hex_opt = true;
    add_input_box(arr, &cnt, ix3_2, gy, iw3c, "inactive", "inherit", s->border_inactive_color, sizeof(s->border_inactive_color), pal->surface_bg);
    if (cnt > 0) arr[cnt - 1].is_hex_opt = true;
    gy += 3;

    if (gd_frame) gd_frame->h = (gy - gd_y) + 1;
    y = gd_y + (gd_frame ? gd_frame->h : 28) + 1;

    int btn_w = 17;
    Widget *whdr = add_widget(arr, &cnt, WK_LABEL, false, pad, y + 1, cw - btn_w - 2, 2);
    if (whdr) {
      snprintf(whdr->label, sizeof(whdr->label), "Window Rules (%d)", s->rule_count);
      safe_copy(whdr->sublabel, sizeof(whdr->sublabel), "Target app_id, title, command, /^regex$/, or \"*\"");
    }
    Widget *add_btn = add_widget(arr, &cnt, WK_ACCENT_BTN, true, pad + cw - btn_w, y, btn_w, 3);
    if (add_btn) {
      safe_copy(add_btn->label, sizeof(add_btn->label), "+ Add Entry");
      add_btn->is_add_rule = true;
    }
    y += 4;

    if (s->rule_count == 0) {
      Widget *empty = add_widget(arr, &cnt, WK_INFO_BOX, false, pad, y, cw, 4);
      if (empty) {
        safe_copy(empty->label, sizeof(empty->label),
                  "No window rule entries configured (all windows render solid opaque).");
        safe_copy(empty->sublabel, sizeof(empty->sublabel),
                  "Click [+ Add Entry] or press [A] to add a rule for foot, opencode, firefox, nvim, or *.");
        empty->card_bg = pal->panel_bg;
      }
      y += 5;
    } else {
      for (int i = 0; i < s->rule_count; i++) {
        DecoRule *r = &s->rules[i];
        int ry = y;
        int rh = 11;
        Widget *rframe = add_widget(arr, &cnt, WK_FRAME, false, pad, ry, cw, rh);
        if (rframe) {
          rframe->card_bg = pal->panel_bg;
          rframe->rule_idx = i;
        }

        int rx = pad + 2;
        int rw = cw - 4;
        int badge_w = 6;
        int del_w = 5;
        int input_w = rw - badge_w - del_w - 2;

        Widget *badge = add_widget(arr, &cnt, WK_INFO_BOX, false, rx, ry + 1, badge_w, 3);
        if (badge) {
          snprintf(badge->label, sizeof(badge->label), "#%d", i + 1);
          badge->card_bg = pal->surface_bg;
        }
        add_input_box(arr, &cnt, rx + badge_w + 1, ry + 1, input_w, "",
                      "App / class / regex / * (e.g. foot, firefox)", r->match, sizeof(r->match), pal->void_bg);

        Widget *delb = add_widget(arr, &cnt, WK_DANGER_ICON_BTN, true, rx + badge_w + 1 + input_w + 1, ry + 1, del_w, 3);
        if (delb) {
          safe_copy(delb->label, sizeof(delb->label), "✕");
          delb->is_del_rule = true;
          delb->rule_idx = i;
          delb->card_bg = pal->surface_bg;
        }

        int rw3 = (rw - 2) / 3;
        int rx3_1 = rx + rw3 + 1;
        int rx3_2 = rx3_1 + rw3 + 1;
        int rw3c = rw - (rw3 * 2 + 2);

        add_tristate_btn(arr, &cnt, rx, ry + 4, rw3, "blur", &r->blur, pal->surface_bg);
        add_tristate_btn(arr, &cnt, rx3_1, ry + 4, rw3, "glassmorph", &r->glassmorph, pal->surface_bg);
        add_tristate_btn(arr, &cnt, rx3_2, ry + 4, rw3c, "shadow", &r->shadow, pal->surface_bg);

        add_opt_dbl_box(arr, &cnt, rx, ry + 7, rw3, "opacity", &r->has_opacity, &r->opacity, 0.02, 0.30, 1.00, pal->surface_bg);
        add_opt_int_box(arr, &cnt, rx3_1, ry + 7, rw3, "round(px)", &r->has_rounding, &r->rounding, 1, 0, 28, pal->surface_bg);
        add_opt_int_box(arr, &cnt, rx3_2, ry + 7, rw3c, "border", &r->has_border, &r->border, 1, 0, 10, pal->surface_bg);

        y += rh + 1;
      }
    }
  } else if (strcmp(tab, "tiling") == 0) {
    add_title(arr, &cnt, &y, pad, cw, "[tiling] Built-in Window Autotiler (7 Layouts)",
              "Choose dwindle, Fibonacci spiral, master, centered-master, columns, monocle, or float.");
    add_toggle_card(arr, &cnt, pad, y, col2_w, "autotile_enabled", &s->tiling_enabled, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "smart_gaps (single window)", &s->smart_gaps, pal->panel_bg);
    y += 4;

    int cw4 = (cw - 3) / 4;
    static const struct { const char *lbl; const char *val; } lrow1[4] = {
      {"Dwindle", "dwindle"}, {"Fibonacci", "fibonacci"}, {"Master", "master"}, {"Centered", "centered-master"}
    };
    for (int i = 0; i < 4; i++) {
      int lx = pad + i * (cw4 + 1);
      int lw = (i == 3) ? (cw - i * (cw4 + 1)) : cw4;
      add_seg_str(arr, &cnt, lx, y, lw, lrow1[i].lbl, s->tiling_layout, sizeof(s->tiling_layout), lrow1[i].val, pal->panel_bg);
    }
    y += 3;
    add_seg_str(arr, &cnt, pad, y, col3_w, "Columns", s->tiling_layout, sizeof(s->tiling_layout), "columns", pal->panel_bg);
    add_seg_str(arr, &cnt, col3_x1, y, col3_w, "Monocle", s->tiling_layout, sizeof(s->tiling_layout), "monocle", pal->panel_bg);
    add_seg_str(arr, &cnt, col3_x2, y, col3_w3, "Float", s->tiling_layout, sizeof(s->tiling_layout), "float", pal->panel_bg);
    y += 4;

    add_slider_int(arr, &cnt, pad, y, col2_w, "gaps_in (px)", &s->gaps_in, 2, 0, 48, pal->panel_bg);
    add_slider_int(arr, &cnt, col2_x1, y, col2_w2, "gaps_out (px)", &s->gaps_out, 2, 0, 64, pal->panel_bg);
    y += 5;

    add_slider_dbl(arr, &cnt, pad, y, col2_w, "master_ratio", &s->master_ratio, 0.02, 0.25, 0.80, pal->panel_bg);
    add_slider_dbl(arr, &cnt, col2_x1, y, col2_w2, "spiral_ratio (Fibonacci)", &s->spiral_ratio, 0.01, 0.35, 0.75, pal->panel_bg);
    y += 5;
  } else if (strcmp(tab, "status_bar") == 0) {
    add_title(arr, &cnt, &y, pad, cw, "[status_bar] mbar, Built-in Bar & System Menu",
              "Toggle bar visibility, floating vs docked edge, live telemetry modules, and Start Menu backend.");
    add_toggle_card(arr, &cnt, pad, y, col2_w, "enabled", &s->bar_enabled, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "floating (gap & radius)", &s->bar_floating, pal->panel_bg);
    y += 3;
    add_seg_str(arr, &cnt, pad, y, col2_w, "position: top", s->bar_position, sizeof(s->bar_position), "top", pal->panel_bg);
    add_seg_str(arr, &cnt, col2_x1, y, col2_w2, "position: bottom", s->bar_position, sizeof(s->bar_position), "bottom", pal->panel_bg);
    y += 4;

    add_toggle_card(arr, &cnt, pad, y, col2_w, "show_workspaces", &s->show_workspaces, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "show_clock", &s->show_clock, pal->panel_bg);
    y += 3;
    add_toggle_card(arr, &cnt, pad, y, col2_w, "show_layout", &s->show_layout, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "show_cfg", &s->show_cfg, pal->panel_bg);
    y += 3;
    add_toggle_card(arr, &cnt, pad, y, col2_w, "show_cpu_mem", &s->show_cpu_mem, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "show_gpu", &s->show_gpu, pal->panel_bg);
    y += 3;
    add_toggle_card(arr, &cnt, pad, y, col2_w, "show_battery", &s->show_battery, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "show_network", &s->show_network, pal->panel_bg);
    y += 3;
    add_toggle_card(arr, &cnt, pad, y, col2_w, "show_bluetooth", &s->show_bluetooth, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "show_volume", &s->show_volume, pal->panel_bg);
    y += 3;
    add_toggle_card(arr, &cnt, pad, y, col2_w, "show_media", &s->show_media, pal->panel_bg);
    y += 4;

    Widget *mlbl = add_widget(arr, &cnt, WK_LABEL, false, pad, y, cw, 1);
    if (mlbl) safe_copy(mlbl->sublabel, sizeof(mlbl->sublabel), "[menu] Start Menu command (Alt+M / bar Start button)");
    y += 1;
    int cw4 = (cw - 3) / 4;
    static const char *mopts[4] = {"mmenu", "xp-tray", "launcher", "terminal"};
    for (int i = 0; i < 4; i++) {
      int mx = pad + i * (cw4 + 1);
      int mw = (i == 3) ? (cw - i * (cw4 + 1)) : cw4;
      add_seg_str(arr, &cnt, mx, y, mw, mopts[i], s->menu_command, sizeof(s->menu_command), mopts[i], pal->panel_bg);
    }
    y += 4;
  } else if (strcmp(tab, "keybinds") == 0) {
    add_title(arr, &cnt, &y, pad, cw, "[keybinds] Compositor Shortcuts",
              "Click any binding box to edit XKB key combos (e.g. Alt+Return, Super+D).");

    struct { const char *lbl; char *ptr; size_t cap; } kbs[] = {
      {"terminal", s->kb_terminal, sizeof(s->kb_terminal)},
      {"browser", s->kb_browser, sizeof(s->kb_browser)},
      {"file_manager", s->kb_file_manager, sizeof(s->kb_file_manager)},
      {"launcher", s->kb_launcher, sizeof(s->kb_launcher)},
      {"system_menu", s->kb_system_menu, sizeof(s->kb_system_menu)},
      {"config_tui", s->kb_config_tui, sizeof(s->kb_config_tui)},
      {"kill_active", s->kb_kill_active, sizeof(s->kb_kill_active)},
      {"cycle_layout", s->kb_cycle_layout, sizeof(s->kb_cycle_layout)},
      {"toggle_floating", s->kb_toggle_floating, sizeof(s->kb_toggle_floating)},
      {"fullscreen", s->kb_fullscreen, sizeof(s->kb_fullscreen)},
      {"lock_screen", s->kb_lock_screen, sizeof(s->kb_lock_screen)},
      {"toggle_sandbox", s->kb_toggle_sandbox, sizeof(s->kb_toggle_sandbox)},
      {"reload_config", s->kb_reload_config, sizeof(s->kb_reload_config)},
      {"exit_compositor", s->kb_exit_compositor, sizeof(s->kb_exit_compositor)},
    };
    int kcount = (int)(sizeof(kbs) / sizeof(kbs[0]));
    if (col2_w >= 36) {
      for (int i = 0; i < kcount; i += 2) {
        add_input_box(arr, &cnt, pad, y, col2_w, kbs[i].lbl, "Alt+...", kbs[i].ptr, kbs[i].cap, pal->panel_bg);
        if (i + 1 < kcount) {
          add_input_box(arr, &cnt, col2_x1, y, col2_w2, kbs[i + 1].lbl, "Alt+...", kbs[i + 1].ptr, kbs[i + 1].cap, pal->panel_bg);
        }
        y += 3;
      }
    } else {
      for (int i = 0; i < kcount; i++) {
        add_input_box(arr, &cnt, pad, y, cw, kbs[i].lbl, "Alt+...", kbs[i].ptr, kbs[i].cap, pal->panel_bg);
        y += 3;
      }
    }
    y += 1;

    int kbtn_w = 19;
    Widget *khdr = add_widget(arr, &cnt, WK_LABEL, false, pad, y + 1, cw - kbtn_w - 2, 2);
    if (khdr) {
      snprintf(khdr->label, sizeof(khdr->label), "Custom Keybinds (%d)", s->custom_keybind_count);
      safe_copy(khdr->sublabel, sizeof(khdr->sublabel), "Bind any combo (Alt/Super/Ctrl/Shift+Key) -> shell command");
    }
    Widget *kadd_btn = add_widget(arr, &cnt, WK_ACCENT_BTN, true, pad + cw - kbtn_w, y, kbtn_w, 3);
    if (kadd_btn) {
      safe_copy(kadd_btn->label, sizeof(kadd_btn->label), "+ Add Keybind");
      kadd_btn->is_add_keybind = true;
    }
    y += 4;

    if (s->custom_keybind_count == 0) {
      Widget *kempty = add_widget(arr, &cnt, WK_INFO_BOX, false, pad, y, cw, 4);
      if (kempty) {
        safe_copy(kempty->label, sizeof(kempty->label),
                  "No custom keybinds added yet.");
        safe_copy(kempty->sublabel, sizeof(kempty->sublabel),
                  "Click [+ Add Keybind] or press [A] to bind a shortcut (e.g. Super+S -> mshot --region).");
        kempty->card_bg = pal->panel_bg;
      }
      y += 5;
    } else {
      for (int i = 0; i < s->custom_keybind_count; i++) {
        CustomKeybind *kb = &s->custom_keybinds[i];
        int ky = y;
        int kh = 8;
        Widget *kframe = add_widget(arr, &cnt, WK_FRAME, false, pad, ky, cw, kh);
        if (kframe) {
          kframe->card_bg = pal->panel_bg;
          kframe->keybind_idx = i;
        }
        int kx = pad + 2;
        int kw = cw - 4;
        int badge_w = 6;
        int del_w = 5;
        int combo_w = kw - badge_w - del_w - 2;

        Widget *kbadge = add_widget(arr, &cnt, WK_INFO_BOX, false, kx, ky + 1, badge_w, 3);
        if (kbadge) {
          snprintf(kbadge->label, sizeof(kbadge->label), "#%d", i + 1);
          kbadge->card_bg = pal->surface_bg;
        }
        add_input_box(arr, &cnt, kx + badge_w + 1, ky + 1, combo_w, "keys",
                      "Super+S / Alt+B / Ctrl+Shift+P", kb->combo, sizeof(kb->combo), pal->void_bg);

        Widget *kdel = add_widget(arr, &cnt, WK_DANGER_ICON_BTN, true, kx + badge_w + 1 + combo_w + 1, ky + 1, del_w, 3);
        if (kdel) {
          safe_copy(kdel->label, sizeof(kdel->label), "✕");
          kdel->is_del_keybind = true;
          kdel->keybind_idx = i;
          kdel->card_bg = pal->surface_bg;
        }

        add_input_box(arr, &cnt, kx, ky + 4, kw, "exec",
                      "Command (e.g. foot -e btop)", kb->command, sizeof(kb->command), pal->void_bg);
        y += kh + 1;
      }
    }
  } else if (strcmp(tab, "session") == 0) {
    /* ---- [session] ---- */
    add_title(arr, &cnt, &y, pad, cw, "[session]",
              "Polkit agent, secret service, keyring lock.");
    add_input_box(arr, &cnt, pad, y, cw, "polkit_agent", "auto", s->polkit_agent, sizeof(s->polkit_agent), pal->panel_bg); y += 3;
    add_input_box(arr, &cnt, pad, y, cw, "secret_service", "auto", s->secret_service, sizeof(s->secret_service), pal->panel_bg); y += 3;
    add_toggle_card(arr, &cnt, pad, y, cw, "keyring_lock_with_mlock", &s->keyring_lock_with_mlock, pal->panel_bg); y += 4;

    /* ---- [sandbox] ---- */
    add_title(arr, &cnt, &y, pad, cw, "[sandbox]",
              "Per-app sandbox policy + toggle_sandbox key.");
    add_toggle_card(arr, &cnt, pad, y, col2_w, "net", &s->sandbox_net, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "gpu", &s->sandbox_gpu, pal->panel_bg); y += 4;
    add_toggle_card(arr, &cnt, pad, y, col2_w, "audio", &s->sandbox_audio, pal->panel_bg); y += 4;
    add_input_box(arr, &cnt, pad, y, cw, "clipboard", "isolated", s->sandbox_clipboard, sizeof(s->sandbox_clipboard), pal->panel_bg); y += 3;
    for (int wsi = 0; wsi < 9; wsi++) {
      char wlbl[24]; snprintf(wlbl, sizeof(wlbl), "workspace_%d", wsi + 1);
      add_input_box(arr, &cnt, pad, y, cw, wlbl, "off", s->sandbox_ws_modes[wsi], sizeof(s->sandbox_ws_modes[wsi]), pal->panel_bg); y += 3;
    }
  } else if (strcmp(tab, "renderer") == 0) {
    add_title(arr, &cnt, &y, pad, cw, "[renderer] wlroots Backend, DRM & Little CMS ICC",
              "Hardware GPU selection, KMS/libinput escape hatches, ICC LUTs, and XCursor sync.");

    Widget *blbl = add_widget(arr, &cnt, WK_LABEL, false, pad, y, cw, 1);
    if (blbl) safe_copy(blbl->sublabel, sizeof(blbl->sublabel), "backend (WLR_RENDERER)");
    y += 1;
    int b4w = (cw - 3) / 4;
    static const char *bopts[4] = {"auto", "gles2", "vulkan", "pixman"};
    for (int i = 0; i < 4; i++) {
      int bx = pad + i * (b4w + 1);
      int cur_bw = (i == 3) ? (cw - i * (b4w + 1)) : b4w;
      add_seg_str(arr, &cnt, bx, y, cur_bw, bopts[i], s->renderer_backend, sizeof(s->renderer_backend), bopts[i], pal->panel_bg);
    }
    y += 4;

    add_input_box(arr, &cnt, pad, y, cw, "icc_profile (lcms2)", "~/.local/share/icc/display.icc", s->icc_profile, sizeof(s->icc_profile), pal->panel_bg);
    y += 3;
    add_input_box(arr, &cnt, pad, y, cw, "drm_devices", "/dev/dri/card1:/dev/dri/card0", s->drm_devices, sizeof(s->drm_devices), pal->panel_bg);
    y += 4;

    add_toggle_card(arr, &cnt, pad, y, col2_w, "drm_no_modifiers", &s->drm_no_modifiers, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "drm_no_atomic", &s->drm_no_atomic, pal->panel_bg);
    y += 3;
    add_toggle_card(arr, &cnt, pad, y, col2_w, "allow_software (pixman)", &s->allow_software, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "allow_no_devices (seatless)", &s->allow_no_devices, pal->panel_bg);
    y += 4;

    add_input_box(arr, &cnt, pad, y, col2_w, "cursor_theme", "Adwaita", s->cursor_theme, sizeof(s->cursor_theme), pal->panel_bg);
    add_slider_int(arr, &cnt, col2_x1, y, col2_w2, "cursor_size (px)", &s->cursor_size, 4, 12, 64, pal->panel_bg);
    y += 5;
  } else if (strcmp(tab, "lock_idle") == 0) {
    add_title(arr, &cnt, &y, pad, cw, "[idle] & [lock] Lock Screen & Idle Behavior",
              "Configure auto-lock timeout, idle inhibitors, lid-close lock, and native mlock appearance.");

    Widget *tlbl = add_widget(arr, &cnt, WK_LABEL, false, pad, y, cw, 1);
    if (tlbl) safe_copy(tlbl->sublabel, sizeof(tlbl->sublabel), "Auto-Lock Idle Timeout Presets (0 disables automatic lock)");
    y += 1;
    static const char *tlabels[6] = {"Off", "1m", "5m", "10m", "15m", "30m"};
    static const int tvals[6] = {0, 60, 300, 600, 900, 1800};
    int tw6 = (cw - 5) / 6;
    if (tw6 < 6) {
      for (int i = 0; i < 6; i++) {
        int col = i % 3;
        int tx = pad + col * (col3_w + gap);
        int tw = (col == 2) ? col3_w3 : col3_w;
        add_seg_int(arr, &cnt, tx, y, tw, tlabels[i], &s->idle_lock_timeout, tvals[i], pal->panel_bg);
        if (col == 2) y += 3;
      }
    } else {
      for (int i = 0; i < 6; i++) {
        int tx = pad + i * (tw6 + 1);
        int tw = (i == 5) ? (cw - i * (tw6 + 1)) : tw6;
        add_seg_int(arr, &cnt, tx, y, tw, tlabels[i], &s->idle_lock_timeout, tvals[i], pal->panel_bg);
      }
      y += 3;
    }
    y += 1;

    add_slider_int(arr, &cnt, pad, y, cw, "lock_timeout (idle auto-lock)", &s->idle_lock_timeout, 30, 0, 3600, pal->panel_bg);
    if (cnt > 0) arr[cnt - 1].format_duration = true;
    y += 5;

    add_toggle_card(arr, &cnt, pad, y, col2_w, "respect_inhibitors (media/video)", &s->idle_respect_inhibitors, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "lock_on_lid_close (laptop)", &s->idle_lock_on_lid_close, pal->panel_bg);
    y += 4;

    Widget *clbl = add_widget(arr, &cnt, WK_LABEL, false, pad, y, cw, 1);
    if (clbl) safe_copy(clbl->sublabel, sizeof(clbl->sublabel), "Screen Locker Command & Manual Lock Trigger");
    y += 1;
    add_seg_str(arr, &cnt, pad, y, col3_w, "mlock (native)", s->lock_command, sizeof(s->lock_command), "mlock", pal->panel_bg);
    add_seg_str(arr, &cnt, col3_x1, y, col3_w, "swaylock", s->lock_command, sizeof(s->lock_command), "swaylock", pal->panel_bg);
    Widget *lock_btn = add_widget(arr, &cnt, WK_ACCENT_BTN, true, col3_x2, y, col3_w3, 3);
    if (lock_btn) {
      safe_copy(lock_btn->label, sizeof(lock_btn->label), "Lock Screen Now");
      lock_btn->is_lock_now = true;
    }
    y += 4;

    add_input_box(arr, &cnt, pad, y, col2_w, "lock_command", "mlock", s->lock_command, sizeof(s->lock_command), pal->panel_bg);
    add_input_box(arr, &cnt, col2_x1, y, col2_w2, "lock_screen key", "Super+L", s->kb_lock_screen, sizeof(s->kb_lock_screen), pal->panel_bg);
    y += 4;

    Widget *llbl = add_widget(arr, &cnt, WK_LABEL, false, pad, y, cw, 1);
    if (llbl) safe_copy(llbl->sublabel, sizeof(llbl->sublabel), "[lock] Native mlock Appearance (Backdrop, Clock & Card)");
    y += 1;

    add_input_box(arr, &cnt, pad, y, cw, "lock wallpaper",
                  "blank = inherit desktop wallpaper", s->lock_wallpaper_path, sizeof(s->lock_wallpaper_path), pal->panel_bg);
    y += 4;

    add_slider_int(arr, &cnt, pad, y, col2_w, "blur_radius (0 = crisp)", &s->lock_blur_radius, 1, 0, 20, pal->panel_bg);
    add_slider_dbl(arr, &cnt, col2_x1, y, col2_w2, "dim_opacity (scrim)", &s->lock_dim_opacity, 0.04, 0.00, 0.90, pal->panel_bg);
    y += 5;

    add_toggle_card(arr, &cnt, pad, y, col2_w, "show_clock", &s->lock_show_clock, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "clock_24h (24-hour)", &s->lock_clock_24h, pal->panel_bg);
    y += 3;
    add_toggle_card(arr, &cnt, pad, y, col2_w, "show_date", &s->lock_show_date, pal->panel_bg);
    add_toggle_card(arr, &cnt, col2_x1, y, col2_w2, "show_user (card header)", &s->lock_show_user, pal->panel_bg);
    y += 4;
  }

  *out_canvas_h = y + 1;
  return cnt;
}

/* ---------- Screen Geometry & Render ---------- */

typedef struct {
  int cols, rows;
  int header_h;
  int footer_h;
  int side_w;
  int right_x;
  int right_w;
  int body_y;
  int body_h;
  int save_x, save_y, save_w, save_h;
  int quit_x, quit_y, quit_w;
  int sb_x, sb_y, sb_h;
} LayoutGeom;

static void compute_geom(int cols, int rows, LayoutGeom *g) {
  g->cols = cols;
  g->rows = rows;
  g->header_h = 3;
  g->footer_h = 2;
  g->side_w = cols >= 104 ? 26 : 22;
  g->body_y = g->header_h;
  g->body_h = rows - g->header_h - g->footer_h;
  if (g->body_h < 6) g->body_h = 6;
  g->right_x = g->side_w + 1;
  g->right_w = cols - g->right_x - 1;
  if (g->right_w < 30) g->right_w = 30;

  g->save_w = 23;
  g->save_h = 3;
  g->save_x = cols - g->save_w - 2;
  g->save_y = 0;

  g->quit_w = 10;
  g->quit_x = cols - g->quit_w - 1;
  g->quit_y = rows - 1;

  g->sb_x = cols - 1;
  g->sb_y = g->body_y;
  g->sb_h = g->body_h;
}

static void get_term_size(int *cols, int *rows) {
  struct winsize ws;
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
    *cols = clamp_i(ws.ws_col, 72, MAX_COLS);
    *rows = clamp_i(ws.ws_row, 20, MAX_ROWS);
    return;
  }
  const char *ec = getenv("COLUMNS");
  const char *er = getenv("LINES");
  *cols = clamp_i(ec ? parse_int_or(ec, 110) : 110, 72, MAX_COLS);
  *rows = clamp_i(er ? parse_int_or(er, 34) : 34, 20, MAX_ROWS);
}

static void cleanup_terminal(void) {
  if (g_raw_active) {
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_orig_termios);
    g_raw_active = false;
  }
  const char *leave = "\x1b[?1003l\x1b[?1002l\x1b[?1006l\x1b[?1000l\x1b[?25h\x1b]111\x07\x1b[?1049l";
  if (write(STDOUT_FILENO, leave, strlen(leave)) < 0) {
    /* best-effort terminal restore */
  }
}

static void handle_sigwinch(int sig) { (void)sig; g_resized = 1; }
static void handle_quit_sig(int sig) { (void)sig; g_quit_sig = 1; }

static void render_ui(ModernwmConfigState *s, int tab_idx, int *focus_idx_io,
                      int *scroll_y_io, int *side_scroll_io,
                      int hover_tab, int hover_widget_id,
                      bool hover_save, bool hover_quit,
                      bool editing_str, const char *edit_buf, int edit_cursor,
                      bool dirty, bool reloaded_flash, const char *status_msg,
                      Widget *out_widgets, int *out_wcount, int *out_canvas_h) {
  int cols, rows;
  get_term_size(&cols, &rows);
  TuiPalette eff_pal;
  tui_resolve_active_palette(s, &eff_pal);
  const TuiPalette *pal = &eff_pal;

  LayoutGeom g;
  compute_geom(cols, rows, &g);

  static TermCell cell_backing[MAX_COLS * MAX_ROWS];
  Canvas cv = {cols, rows, cell_backing};
  canvas_clear(&cv, pal->void_bg, pal->text);

  int canvas_h = 0;
  int wcount = build_tab_layout(s, tab_idx, g.right_w, pal, out_widgets, &canvas_h);
  *out_wcount = wcount;
  *out_canvas_h = canvas_h;

  int focusables[MAX_WIDGETS];
  int fcount = 0;
  for (int i = 0; i < wcount; i++) {
    if (out_widgets[i].focusable) focusables[fcount++] = i;
  }
  if (*focus_idx_io >= fcount) *focus_idx_io = fcount > 0 ? fcount - 1 : 0;
  if (*focus_idx_io < 0) *focus_idx_io = 0;
  int active_wid = fcount > 0 ? focusables[*focus_idx_io] : -1;

  int max_scroll = canvas_h - g.body_h;
  if (max_scroll < 0) max_scroll = 0;
  *scroll_y_io = clamp_i(*scroll_y_io, 0, max_scroll);
  int scroll_y = *scroll_y_io;

  /* 1. Top Header */
  canvas_fill_rect(&cv, 0, 0, cols, g.header_h, pal->panel_bg, 0, 0, cols, rows);
  for (int x = 0; x < cols; x++) {
    canvas_put(&cv, x, 2, "─", pal->border, pal->panel_bg, false, false, 0, 0, cols, rows);
  }
  canvas_draw_text(&cv, 2, 1, 3, ">_", pal->accent, pal->panel_bg, true, false, 0, 0, cols, rows);
  char hdr_title[700];
  snprintf(hdr_title, sizeof(hdr_title), "mwm-config-cli — %.512s%s", g_config_path, dirty ? "  *" : "");
  int hdr_badge_w = (reloaded_flash && !dirty) ? 21 : (dirty ? 18 : 2);
  int hdr_max_w = (g.save_x - hdr_badge_w) - 5;
  if (hdr_max_w > 4) {
    canvas_draw_text(&cv, 5, 1, hdr_max_w, hdr_title, pal->accent, pal->panel_bg, true, false, 0, 0, cols, rows);
  }

  if (reloaded_flash && !dirty) {
    canvas_draw_text_right(&cv, g.save_x - 2, 1, 20, "✓ SIGUSR2 Reloaded",
                           pal->sec, pal->panel_bg, true, false, 0, 0, cols, rows);
  } else if (dirty) {
    canvas_draw_text_right(&cv, g.save_x - 2, 1, 16, "● Unsaved edits",
                           pal->accent, pal->panel_bg, false, false, 0, 0, cols, rows);
  }

  Rgb save_bg = hover_save ? mix_rgb(pal->surface_bg, pal->accent, 0.16) : pal->surface_bg;
  canvas_draw_box(&cv, g.save_x, g.save_y, g.save_w, g.save_h,
                  hover_save ? pal->text : pal->accent, save_bg, true,
                  0, 0, cols, rows);
  canvas_draw_text(&cv, g.save_x + 2, g.save_y + 1, g.save_w - 4, "↻ Save & Reload [S]",
                   pal->accent, save_bg, true, false, 0, 0, cols, rows);

  /* 2. Left Sidebar */
  canvas_fill_rect(&cv, 0, g.body_y, g.side_w, g.body_h, pal->panel_bg, 0, 0, cols, rows);
  for (int y = g.body_y; y < g.body_y + g.body_h; y++) {
    canvas_put(&cv, g.side_w, y, "│", pal->border, pal->panel_bg, false, false, 0, 0, cols, rows);
  }
  canvas_draw_text(&cv, 2, g.body_y, g.side_w - 4, "MODERNWM CONFIG",
                   pal->muted, pal->panel_bg, true, false, 0, 0, cols, rows);

  int tab_area_y = g.body_y + 1;
  int tab_area_h = g.body_h - 3;
  if (tab_area_h < 3) tab_area_h = g.body_h - 1;
  int total_tab_h = TAB_COUNT * 3;
  int max_side_scroll = total_tab_h - tab_area_h;
  if (max_side_scroll < 0) max_side_scroll = 0;
  *side_scroll_io = clamp_i(*side_scroll_io, 0, max_side_scroll);
  int side_scroll = *side_scroll_io;

  if (side_scroll > 0) {
    canvas_put(&cv, g.side_w - 2, g.body_y, "▲", pal->accent, pal->panel_bg, true, false, 0, 0, cols, rows);
  }
  if (side_scroll < max_side_scroll) {
    canvas_put(&cv, g.side_w - 2, tab_area_y + tab_area_h - 1, "▼", pal->accent, pal->panel_bg, true, false, 0, 0, cols, rows);
  }

  for (int i = 0; i < TAB_COUNT; i++) {
    int ty = tab_area_y + i * 3 - side_scroll;
    int tx = 1;
    int tw = g.side_w - 2;
    bool active = (i == tab_idx);
    bool hov = (i == hover_tab);

    Rgb tbg = active ? pal->surface_bg : (hov ? mix_rgb(pal->panel_bg, pal->surface_bg, 0.65) : pal->panel_bg);
    Rgb tbdr = active ? pal->accent : (hov ? pal->sec : pal->border);
    Rgb tfg = active ? pal->accent : pal->text;

    canvas_draw_box(&cv, tx, ty, tw, 3, tbdr, tbg, true,
                    0, tab_area_y, g.side_w, tab_area_y + tab_area_h);

    char tlbl[64];
    if (strcmp(TABS[i], "decoration") == 0 && s->rule_count > 0) {
      snprintf(tlbl, sizeof(tlbl), "%s [%s] (%d)", active ? ">" : " ", TABS[i], s->rule_count);
    } else if (strcmp(TABS[i], "keybinds") == 0 && s->custom_keybind_count > 0) {
      snprintf(tlbl, sizeof(tlbl), "%s [%s] (%d)", active ? ">" : " ", TABS[i], s->custom_keybind_count);
    } else {
      snprintf(tlbl, sizeof(tlbl), "%s [%s]", active ? ">" : " ", TABS[i]);
    }
    canvas_draw_text(&cv, tx + 2, ty + 1, tw - 4, tlbl, tfg, tbg, active, false,
                     0, tab_area_y, g.side_w, tab_area_y + tab_area_h);
  }

  if (g.body_h >= 6) {
    int tip_y = g.body_y + g.body_h - 2;
    canvas_draw_text(&cv, 2, tip_y, g.side_w - 3, "CLI: mwm-config-cli",
                     pal->muted, pal->panel_bg, false, true, 0, 0, cols, rows);
    canvas_draw_text(&cv, 2, tip_y + 1, g.side_w - 3, "Key: Alt+T / Tab",
                     pal->muted, pal->panel_bg, false, true, 0, 0, cols, rows);
  }

  /* 3. Right Scrollable Editor */
  int vx0 = g.right_x;
  int vy0 = g.body_y;
  int vx1 = g.right_x + g.right_w;
  int vy1 = g.body_y + g.body_h;

  for (int i = 0; i < wcount; i++) {
    Widget *wg = &out_widgets[i];
    int sx = g.right_x + wg->x;
    int sy = g.body_y + wg->y - scroll_y;

    if (sy + wg->h <= vy0 || sy >= vy1) continue;

    bool is_foc = (wg->id == active_wid);
    bool is_hov = (wg->id == hover_widget_id);
    Rgb bg = wg->card_bg;
    if (is_hov && wg->focusable && wg->kind != WK_ACCENT_BTN) {
      bg = mix_rgb(bg, pal->accent, 0.08);
    }
    Rgb bdr = pal->border;
    if (is_foc) bdr = pal->accent;
    else if (is_hov && wg->focusable) bdr = pal->sec;

    switch (wg->kind) {
      case WK_LABEL: {
        if (wg->label[0]) {
          canvas_draw_text(&cv, sx, sy, wg->w, wg->label, pal->accent, pal->void_bg, true, false,
                           vx0, vy0, vx1, vy1);
        }
        if (wg->sublabel[0]) {
          int sub_y = wg->label[0] ? sy + 1 : sy;
          canvas_draw_text(&cv, sx, sub_y, wg->w, wg->sublabel, pal->muted, pal->void_bg, false, false,
                           vx0, vy0, vx1, vy1);
        }
        break;
      }

      case WK_FRAME: {
        Rgb fbdr = pal->border;
        if (wg->rule_idx >= 0) {
          char mtmp[128];
          safe_copy(mtmp, sizeof(mtmp), s->rules[wg->rule_idx].match);
          if (trim_inplace(mtmp)[0] != '\0') fbdr = pal->accent;
        } else if (wg->keybind_idx >= 0) {
          char ctmp[64], xtmp[256];
          safe_copy(ctmp, sizeof(ctmp), s->custom_keybinds[wg->keybind_idx].combo);
          safe_copy(xtmp, sizeof(xtmp), s->custom_keybinds[wg->keybind_idx].command);
          if (trim_inplace(ctmp)[0] != '\0' && trim_inplace(xtmp)[0] != '\0') fbdr = pal->accent;
        }
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, fbdr, bg, true, vx0, vy0, vx1, vy1);
        if (wg->label[0]) {
          canvas_draw_text(&cv, sx + 2, sy + 1, wg->w - 28, wg->label, pal->sec, bg, true, false,
                           vx0, vy0, vx1, vy1);
        }
        if (wg->sublabel[0]) {
          canvas_draw_text_right(&cv, sx + wg->w - 2, sy + 1, 34, wg->sublabel, pal->muted, bg, false, false,
                                 vx0, vy0, vx1, vy1);
        }
        break;
      }

      case WK_INFO_BOX: {
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, pal->border, bg, true, vx0, vy0, vx1, vy1);
        if (wg->h == 3) {
          canvas_draw_text(&cv, sx + 2, sy + 1, wg->w - 4, wg->label, pal->accent, bg, true, false,
                           vx0, vy0, vx1, vy1);
        } else {
          canvas_draw_text(&cv, sx + 2, sy + 1, wg->w - 4, wg->label, pal->text, bg, false, false,
                           vx0, vy0, vx1, vy1);
          canvas_draw_text(&cv, sx + 2, sy + 2, wg->w - 4, wg->sublabel, pal->muted, bg, false, false,
                           vx0, vy0, vx1, vy1);
        }
        break;
      }

      case WK_PALETTE_CARD: {
        bool is_custom = (wg->palette_idx >= PALETTE_COUNT);
        const TuiPalette *pp = is_custom ? pal : &PALETTES[wg->palette_idx];
        bool selected = is_custom
            ? (strcmp(s->palette_preset, "custom") == 0)
            : (strcmp(s->palette_preset, pp->id) == 0);
        Rgb pbg = selected ? pal->surface_bg : bg;
        Rgb pbdr = is_foc ? pal->accent : (selected ? pp->accent : (is_hov ? pal->sec : pal->border));
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, pbdr, pbg, true, vx0, vy0, vx1, vy1);

        int sw_x = sx + wg->w - 10;
        canvas_draw_text(&cv, sx + 2, sy + 1, sw_x - (sx + 3), pp->name,
                         selected ? pal->accent : pal->text, pbg, selected, false,
                         vx0, vy0, vx1, vy1);

        Rgb sw[4] = {pp->void_bg, pp->accent, pp->sec, pp->star_core};
        for (int k = 0; k < 4; k++) {
          int bx = sw_x + k * 2;
          canvas_put(&cv, bx, sy + 1, "■", sw[k], pbg, false, false, vx0, vy0, vx1, vy1);
        }
        break;
      }

      case WK_TOGGLE_CARD: {
        bool on = wg->bptr ? *wg->bptr : false;
        Rgb tbdr = is_foc ? pal->accent : (on ? mix_rgb(pal->border, pal->accent, 0.45) : pal->border);
        if (is_hov && !is_foc) tbdr = pal->sec;
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, tbdr, bg, true, vx0, vy0, vx1, vy1);
        const char *tag = on ? "[true]" : "[false]";
        int tag_w = (int)strlen(tag);
        canvas_draw_text(&cv, sx + 2, sy + 1, wg->w - tag_w - 5, wg->label,
                         pal->text, bg, is_foc, false,
                         vx0, vy0, vx1, vy1);
        canvas_draw_text_right(&cv, sx + wg->w - 2, sy + 1, tag_w + 1, tag,
                               on ? pal->sec : pal->muted, bg, on, false,
                               vx0, vy0, vx1, vy1);
        break;
      }

      case WK_SEGMENT_BTN: {
        bool selected = false;
        if (wg->sptr && wg->seg_val) selected = (strcmp(wg->sptr, wg->seg_val) == 0);
        else if (wg->iptr) selected = (*wg->iptr == wg->int_choice);

        Rgb sbg = selected ? mix_rgb(pal->surface_bg, pal->accent, 0.14) : bg;
        Rgb sbdr = is_foc ? pal->accent : (selected ? pal->accent : (is_hov ? pal->sec : pal->border));
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, sbdr, sbg, true, vx0, vy0, vx1, vy1);

        int lbl_w = utf8_char_count(wg->label);
        int tx = sx + (wg->w - lbl_w) / 2;
        if (tx < sx + 1) tx = sx + 1;
        canvas_draw_text(&cv, tx, sy + 1, wg->w - 2, wg->label,
                         selected ? pal->accent : pal->text, sbg, selected, false,
                         vx0, vy0, vx1, vy1);
        break;
      }

      case WK_SLIDER_CARD: {
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, bdr, bg, true, vx0, vy0, vx1, vy1);
        char val_s[48];
        double cur = wg->is_int ? (double)(*wg->iptr) : *wg->dptr;
        if (wg->show_passes_suffix && wg->passes_ptr) {
          snprintf(val_s, sizeof(val_s), "%dpx · %dp", *wg->iptr, *wg->passes_ptr);
        } else if (wg->format_duration && wg->is_int) {
          int sec = *wg->iptr;
          if (sec <= 0) snprintf(val_s, sizeof(val_s), "Off");
          else if (sec < 60) snprintf(val_s, sizeof(val_s), "%ds", sec);
          else if (sec % 60 == 0) snprintf(val_s, sizeof(val_s), "%dm", sec / 60);
          else snprintf(val_s, sizeof(val_s), "%dm %ds", sec / 60, sec % 60);
        } else if (wg->is_int) {
          snprintf(val_s, sizeof(val_s), "%d", *wg->iptr);
        } else {
          snprintf(val_s, sizeof(val_s), "%.2f", *wg->dptr);
        }
        int vw = (int)strlen(val_s);
        canvas_draw_text(&cv, sx + 2, sy + 1, wg->w - vw - 5, wg->label,
                         pal->text, bg, is_foc, false, vx0, vy0, vx1, vy1);
        canvas_draw_text_right(&cv, sx + wg->w - 2, sy + 1, vw + 1, val_s,
                               pal->accent, bg, true, false, vx0, vy0, vx1, vy1);

        int track_x = sx + 2;
        int track_w = wg->w - 4;
        if (track_w >= 4) {
          double ratio = clamp_d((cur - wg->minv) / fmax(1e-6, wg->maxv - wg->minv), 0.0, 1.0);
          int thumb = (int)lround(ratio * (track_w - 1));
          for (int k = 0; k < track_w; k++) {
            if (k == thumb) {
              canvas_put(&cv, track_x + k, sy + 2, "●", pal->accent, bg, true, false, vx0, vy0, vx1, vy1);
            } else if (k < thumb) {
              canvas_put(&cv, track_x + k, sy + 2, "━", pal->accent, bg, false, false, vx0, vy0, vx1, vy1);
            } else {
              canvas_put(&cv, track_x + k, sy + 2, "─", pal->border, bg, false, false, vx0, vy0, vx1, vy1);
            }
          }
        }
        break;
      }

      case WK_INPUT_BOX: {
        bool is_editing = (editing_str && is_foc);
        Rgb ibdr = is_editing ? pal->accent : bdr;
        Rgb ibg = is_editing ? mix_rgb(pal->void_bg, pal->accent, 0.07) : bg;
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, ibdr, ibg, true, vx0, vy0, vx1, vy1);

        int val_x = sx + 2;
        if (wg->label[0]) {
          int max_lw = (wg->w / 2) - 2;
          if (max_lw < 10) max_lw = 10;
          canvas_draw_text(&cv, sx + 2, sy + 1, max_lw, wg->label, pal->muted, ibg, false, false,
                           vx0, vy0, vx1, vy1);
          int lvis = utf8_char_count(wg->label);
          if (lvis > max_lw) lvis = max_lw;
          val_x = sx + 2 + lvis + 2;
        }
        int val_w = (sx + wg->w - 2) - val_x;
        if (val_w > 1) {
          if (is_editing) {
            int elen = (int)strlen(edit_buf);
            int view_off = 0;
            if (edit_cursor >= val_w - 1) view_off = edit_cursor - (val_w - 2);
            canvas_draw_text(&cv, val_x, sy + 1, val_w - 1, edit_buf + view_off,
                             pal->text, ibg, true, false, vx0, vy0, vx1, vy1);
            int cx = val_x + (edit_cursor - view_off);
            if (cx >= val_x && cx < sx + wg->w - 1) {
              char cur_ch[2] = {edit_cursor < elen ? edit_buf[edit_cursor] : ' ', '\0'};
              canvas_put(&cv, cx, sy + 1, cur_ch, pal->void_bg, pal->accent, true, false,
                         vx0, vy0, vx1, vy1);
            }
          } else if (wg->sptr && wg->sptr[0]) {
            canvas_draw_text_right(&cv, sx + wg->w - 2, sy + 1, val_w, wg->sptr,
                                   wg->label[0] ? pal->accent : pal->text, ibg, false, false,
                                   vx0, vy0, vx1, vy1);
          } else {
            canvas_draw_text(&cv, val_x, sy + 1, val_w, wg->placeholder,
                             pal->muted, ibg, false, true, vx0, vy0, vx1, vy1);
          }
        }
        break;
      }

      case WK_TRISTATE_BTN: {
        TriState tv = wg->tptr ? *wg->tptr : TRI_INHERIT;
        char tbuf[24];
        snprintf(tbuf, sizeof(tbuf), "[%s]", tristate_str(tv));
        Rgb tbdr = is_foc ? pal->accent : (tv != TRI_INHERIT ? mix_rgb(pal->border, pal->accent, 0.55) : pal->border);
        if (is_hov && !is_foc) tbdr = pal->sec;
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, tbdr, bg, true, vx0, vy0, vx1, vy1);
        int tw = (int)strlen(tbuf);
        canvas_draw_text(&cv, sx + 2, sy + 1, wg->w - tw - 4, wg->label, pal->text, bg, is_foc, false,
                         vx0, vy0, vx1, vy1);
        Rgb vfg = tv == TRI_ON ? pal->sec : (tv == TRI_OFF ? pal->accent : pal->muted);
        canvas_draw_text_right(&cv, sx + wg->w - 2, sy + 1, tw, tbuf, vfg, bg, tv != TRI_INHERIT, false,
                               vx0, vy0, vx1, vy1);
        break;
      }

      case WK_OPTNUM_BOX: {
        bool hasv = wg->has_ptr ? *wg->has_ptr : false;
        bool is_editing = (editing_str && is_foc);
        Rgb obdr = is_editing ? pal->accent : (is_foc ? pal->accent : (hasv ? mix_rgb(pal->border, pal->accent, 0.55) : pal->border));
        if (is_hov && !is_foc) obdr = pal->sec;
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, obdr, bg, true, vx0, vy0, vx1, vy1);
        canvas_draw_text(&cv, sx + 2, sy + 1, wg->w - 13, wg->label, pal->muted, bg, is_foc, false,
                         vx0, vy0, vx1, vy1);
        if (is_editing) {
          int avail = wg->w - 12;
          if (avail < 6) avail = 6;
          canvas_draw_text_right(&cv, sx + wg->w - 3, sy + 1, avail, edit_buf, pal->text, bg, true, false,
                                 vx0, vy0, vx1, vy1);
          canvas_put(&cv, sx + wg->w - 3, sy + 1, " ", pal->void_bg, pal->accent, true, false,
                     vx0, vy0, vx1, vy1);
        } else if (!hasv) {
          canvas_draw_text_right(&cv, sx + wg->w - 2, sy + 1, 9, "inherit", pal->muted, bg, false, true,
                                 vx0, vy0, vx1, vy1);
        } else {
          char vbuf[24];
          if (wg->is_int) snprintf(vbuf, sizeof(vbuf), "%d", *wg->iptr);
          else snprintf(vbuf, sizeof(vbuf), "%.2f", *wg->dptr);
          canvas_draw_text_right(&cv, sx + wg->w - 2, sy + 1, 8, vbuf, pal->accent, bg, true, false,
                                 vx0, vy0, vx1, vy1);
        }
        break;
      }

      case WK_ACCENT_BTN: {
        Rgb abg = is_hov ? mix_rgb(pal->accent, pal->text, 0.14) : pal->accent;
        Rgb abdr = is_foc ? pal->text : abg;
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, abdr, abg, true, vx0, vy0, vx1, vy1);
        int lw = utf8_char_count(wg->label);
        int lx = sx + (wg->w - lw) / 2;
        canvas_draw_text(&cv, lx, sy + 1, wg->w - 2, wg->label, pal->void_bg, abg, true, false,
                         vx0, vy0, vx1, vy1);
        break;
      }

      case WK_DANGER_ICON_BTN: {
        Rgb dbg = is_hov ? mix_rgb(bg, pal->danger, 0.20) : bg;
        Rgb dbdr = is_foc ? pal->accent : (is_hov ? pal->danger : pal->border);
        canvas_draw_box(&cv, sx, sy, wg->w, wg->h, dbdr, dbg, true, vx0, vy0, vx1, vy1);
        canvas_draw_text(&cv, sx + (wg->w / 2), sy + 1, 2, wg->label,
                         is_hov || is_foc ? pal->danger : pal->muted, dbg, true, false,
                         vx0, vy0, vx1, vy1);
        break;
      }
    }
  }

  /* 4. Vertical Scrollbar */
  for (int y = g.sb_y; y < g.sb_y + g.sb_h; y++) {
    canvas_put(&cv, g.sb_x, y, "│", pal->border, pal->void_bg, false, false, 0, 0, cols, rows);
  }
  if (max_scroll > 0 && g.sb_h > 2) {
    int thumb_h = (int)lround(((double)g.body_h / (double)canvas_h) * g.sb_h);
    if (thumb_h < 2) thumb_h = 2;
    if (thumb_h > g.sb_h) thumb_h = g.sb_h;
    int thumb_y = g.sb_y + (int)lround(((double)scroll_y / (double)max_scroll) * (g.sb_h - thumb_h));
    for (int k = 0; k < thumb_h; k++) {
      canvas_put(&cv, g.sb_x, thumb_y + k, "█", pal->accent, pal->void_bg, false, false, 0, 0, cols, rows);
    }
  }

  /* 5. Bottom Footer */
  canvas_fill_rect(&cv, 0, rows - g.footer_h, cols, g.footer_h, pal->panel_bg, 0, 0, cols, rows);
  for (int x = 0; x < cols; x++) {
    canvas_put(&cv, x, rows - 2, "─", pal->border, pal->panel_bg, false, false, 0, 0, cols, rows);
  }
  char footer_l[512];
  snprintf(footer_l, sizeof(footer_l), "Active Palette: %s  ·  %s", pal->name, status_msg);
  int hint_w = cols >= 94 ? 29 : 0;
  int max_fw = (g.quit_x - 2 - (hint_w > 0 ? hint_w + 2 : 0)) - 2;
  if (max_fw > 8) {
    canvas_draw_text(&cv, 2, rows - 1, max_fw, footer_l, pal->muted, pal->panel_bg, false, false, 0, 0, cols, rows);
  }
  if (hint_w > 0) {
    canvas_draw_text_right(&cv, g.quit_x - 2, rows - 1, hint_w, "[Tab] Section  [Wheel] Scroll",
                           pal->muted, pal->panel_bg, false, true, 0, 0, cols, rows);
  }

  Rgb qbg = hover_quit ? mix_rgb(pal->surface_bg, pal->danger, 0.25) : pal->surface_bg;
  canvas_draw_text(&cv, g.quit_x, g.quit_y, g.quit_w, " [Q] Quit ",
                   hover_quit ? pal->danger : pal->text, qbg, hover_quit, false, 0, 0, cols, rows);

  flush_canvas(&cv, pal);
}

/* ---------- Keyboard + SGR Mouse ---------- */

static char g_utf8_seq[8];
static int g_utf8_seq_len = 0;

typedef enum {
  KEY_NONE = 0, KEY_UP, KEY_DOWN, KEY_LEFT, KEY_RIGHT,
  KEY_PGUP, KEY_PGDN, KEY_HOME, KEY_END,
  KEY_TAB, KEY_SHIFT_TAB, KEY_ENTER, KEY_ESC,
  KEY_BACKSPACE, KEY_DELETE, KEY_CTRL_C, KEY_CHAR, KEY_MOUSE, KEY_UTF8,
} KeyCode;

typedef struct {
  int btn;
  int x;
  int y;
  bool press;
  bool motion;
} MouseEvent;

static KeyCode read_key(int *out_ch, MouseEvent *out_mouse) {
  unsigned char c = 0;
  ssize_t n = read(STDIN_FILENO, &c, 1);
  if (n <= 0) return KEY_NONE;
  if (c == 3) return KEY_CTRL_C;
  if (c == '\t') return KEY_TAB;
  if (c == '\r' || c == '\n') return KEY_ENTER;
  if (c == 127 || c == '\b') return KEY_BACKSPACE;

  if (c == '\x1b') {
    struct pollfd pfd = {STDIN_FILENO, POLLIN, 0};
    if (poll(&pfd, 1, 25) <= 0) return KEY_ESC;
    unsigned char ch0 = 0;
    if (read(STDIN_FILENO, &ch0, 1) <= 0) return KEY_ESC;
    if (ch0 == '[') {
      if (poll(&pfd, 1, 15) <= 0) return KEY_ESC;
      unsigned char ch1 = 0;
      if (read(STDIN_FILENO, &ch1, 1) <= 0) return KEY_ESC;
      if (ch1 == '<') {
        char mbuf[40];
        int mlen = 0;
        char term = '\0';
        while (mlen < (int)sizeof(mbuf) - 1) {
          if (poll(&pfd, 1, 15) <= 0) break;
          unsigned char mc = 0;
          if (read(STDIN_FILENO, &mc, 1) <= 0) break;
          if (mc == 'M' || mc == 'm') { term = (char)mc; break; }
          mbuf[mlen++] = (char)mc;
        }
        mbuf[mlen] = '\0';
        int btn = 0, mx = 0, my = 0;
        if (term && sscanf(mbuf, "%d;%d;%d", &btn, &mx, &my) == 3 && out_mouse) {
          out_mouse->motion = ((btn & 32) != 0);
          out_mouse->btn = btn & ~32;
          out_mouse->x = mx - 1;
          out_mouse->y = my - 1;
          out_mouse->press = (term == 'M');
          return KEY_MOUSE;
        }
        return KEY_NONE;
      }
      if (ch1 == 'A') return KEY_UP;
      if (ch1 == 'B') return KEY_DOWN;
      if (ch1 == 'C') return KEY_RIGHT;
      if (ch1 == 'D') return KEY_LEFT;
      if (ch1 == 'Z') return KEY_SHIFT_TAB;
      if (ch1 == 'H') return KEY_HOME;
      if (ch1 == 'F') return KEY_END;
      if (ch1 >= '0' && ch1 <= '9') {
        unsigned char ch2 = 0;
        if (poll(&pfd, 1, 15) > 0 && read(STDIN_FILENO, &ch2, 1) > 0 && ch2 == '~') {
          if (ch1 == '1') return KEY_HOME;
          if (ch1 == '3') return KEY_DELETE;
          if (ch1 == '4') return KEY_END;
          if (ch1 == '5') return KEY_PGUP;
          if (ch1 == '6') return KEY_PGDN;
        }
      }
      return KEY_ESC;
    } else if (ch0 == 'O') {
      if (poll(&pfd, 1, 15) <= 0) return KEY_ESC;
      unsigned char ch1 = 0;
      if (read(STDIN_FILENO, &ch1, 1) <= 0) return KEY_ESC;
      if (ch1 == 'H') return KEY_HOME;
      if (ch1 == 'F') return KEY_END;
    }
    return KEY_ESC;
  }
  *out_ch = (int)c;
  /* assemble multi-byte UTF-8 sequences */
  if (c >= 0x80) {
    int need;
    if ((c & 0xE0) == 0xC0) need = 1;
    else if ((c & 0xF0) == 0xE0) need = 2;
    else if ((c & 0xF8) == 0xF0) need = 3;
    else return KEY_NONE;                 /* invalid lead byte */
    g_utf8_seq[0] = (char)c;
    int got = 1;
    while (got <= need) {
      unsigned char cc = 0;
      struct pollfd pfd = { STDIN_FILENO, POLLIN, 0 };
      if (poll(&pfd, 1, 15) <= 0) return KEY_NONE;   /* incomplete sequence */
      if (read(STDIN_FILENO, &cc, 1) <= 0) return KEY_NONE;
      if ((cc & 0xC0) != 0x80) return KEY_NONE;      /* invalid continuation */
      g_utf8_seq[got++] = (char)cc;
    }
    g_utf8_seq[got] = '\0';
    g_utf8_seq_len = got;
    return KEY_UTF8;
  }
  return KEY_CHAR;
}

static void set_slider_ratio(Widget *wg, double ratio, bool *dirty_io,
                             char *status_msg, size_t status_cap) {
  ratio = clamp_d(ratio, 0.0, 1.0);
  if (wg->step <= 0.0) return;                 /* guard divide-by-zero on step */
  double raw = wg->minv + ratio * (wg->maxv - wg->minv);
  double snapped = round(raw / wg->step) * wg->step;
  snapped = clamp_d(snapped, wg->minv, wg->maxv);
  snapped = round(snapped * 100.0) / 100.0;
  if (wg->is_int && wg->iptr) {
    *wg->iptr = (int)lround(snapped);
    snprintf(status_msg, status_cap, "%s: %d", wg->label, *wg->iptr);
  } else if (wg->dptr) {
    *wg->dptr = snapped;
    snprintf(status_msg, status_cap, "%s: %.2f", wg->label, *wg->dptr);
  }
  *dirty_io = true;
}

static void step_numeric_widget(Widget *wg, int dir, bool *dirty_io,
                                char *status_msg, size_t status_cap) {
  if (wg->kind == WK_SLIDER_CARD) {
    /* NULL-check iptr/dptr before dereferencing */
    if (wg->is_int ? !wg->iptr : !wg->dptr) return;
    double cur = wg->is_int ? (double)(*wg->iptr) : *wg->dptr;
    double nxt = round(clamp_d(cur + dir * wg->step, wg->minv, wg->maxv) * 100.0) / 100.0;
    if (wg->is_int) {
      *wg->iptr = (int)lround(nxt);
      snprintf(status_msg, status_cap, "%s: %d", wg->label, *wg->iptr);
    } else {
      *wg->dptr = nxt;
      snprintf(status_msg, status_cap, "%s: %.2f", wg->label, *wg->dptr);
    }
    *dirty_io = true;
  } else if (wg->kind == WK_OPTNUM_BOX && wg->has_ptr) {
    if (!(*wg->has_ptr)) {
      *wg->has_ptr = true;
      double initial = dir < 0 ? wg->minv : wg->maxv;
      if (wg->is_int && wg->iptr) *wg->iptr = (int)lround(initial);
      else if (!wg->is_int && wg->dptr) *wg->dptr = initial;
      snprintf(status_msg, status_cap, "%s set", wg->label);
    } else {
      if (wg->is_int ? !wg->iptr : !wg->dptr) return;   /* NULL-check before deref */
      double cur = wg->is_int ? (double)(*wg->iptr) : *wg->dptr;
      double raw_next = cur + dir * wg->step;
      if (raw_next < wg->minv - 1e-6 || raw_next > wg->maxv + 1e-6) {
        *wg->has_ptr = false;
        snprintf(status_msg, status_cap, "%s: inherit", wg->label);
      } else {
        double nxt = round(clamp_d(raw_next, wg->minv, wg->maxv) * 100.0) / 100.0;
        if (wg->is_int && wg->iptr) *wg->iptr = (int)lround(nxt);
        else if (!wg->is_int && wg->dptr) *wg->dptr = nxt;
        snprintf(status_msg, status_cap, "%s updated", wg->label);
      }
    }
    *dirty_io = true;
  }
}

static void commit_inline_edit(ModernwmConfigState *s, Widget *wg, bool *editing_str_io,
                               const char *edit_buf, bool *dirty_io,
                               char *status_msg, size_t status_cap) {
  if (!(*editing_str_io) || !wg) {
    *editing_str_io = false;
    return;
  }
  *editing_str_io = false;
  if (wg->kind == WK_INPUT_BOX && wg->sptr) {
    if (wg->is_palette_hex) {
      tui_normalize_hex_opt(edit_buf, wg->sptr, wg->scap, false);
      const TuiPalette *cur_p = find_palette(s->palette_preset);
      if (strcmp(s->palette_preset, "custom") != 0 && !palette_matches_named_preset(s, cur_p)) {
        safe_copy(s->palette_preset, sizeof(s->palette_preset), "custom");
      }
    } else if (wg->is_hex_opt) {
      tui_normalize_hex_opt(edit_buf, wg->sptr, wg->scap, true);
    } else {
      safe_copy(wg->sptr, wg->scap, edit_buf);
    }
    *dirty_io = true;
    snprintf(status_msg, status_cap, "Updated %s", wg->label[0] ? wg->label : "match pattern");
  } else if (wg->kind == WK_OPTNUM_BOX && wg->has_ptr) {
    char tmp[64];
    safe_copy(tmp, sizeof(tmp), edit_buf);
    char *t = trim_inplace(tmp);
    if (!t[0] || ci_eq(t, "inherit")) {
      *wg->has_ptr = false;
      snprintf(status_msg, status_cap, "%s: inherit", wg->label);
    } else {
      char *end = NULL;
      double n = strtod(t, &end);
      if (end != t) {
        *wg->has_ptr = true;
        n = clamp_d(n, wg->minv, wg->maxv);
        if (wg->is_int && wg->iptr) *wg->iptr = (int)lround(n);
        else if (wg->dptr) *wg->dptr = round(n * 100.0) / 100.0;
        snprintf(status_msg, status_cap, "%s updated", wg->label);
      }
    }
    *dirty_io = true;
  }
}

static void start_inline_edit(Widget *wg, bool *editing_str_io,
                              char *edit_buf, size_t edit_cap,
                              int *edit_cursor_io,
                              char *status_msg, size_t status_cap) {
  if (!wg) return;
  if (wg->kind == WK_INPUT_BOX && wg->sptr) {
    safe_copy(edit_buf, edit_cap, wg->sptr);
    *edit_cursor_io = (int)strlen(edit_buf);
    *editing_str_io = true;
    snprintf(status_msg, status_cap, "Editing %s (Enter save, Esc cancel)",
             wg->label[0] ? wg->label : "rule match");
  } else if (wg->kind == WK_OPTNUM_BOX && wg->has_ptr) {
    if (*wg->has_ptr) {
      if (wg->is_int) snprintf(edit_buf, edit_cap, "%d", *wg->iptr);
      else snprintf(edit_buf, edit_cap, "%.2f", *wg->dptr);
    } else {
      edit_buf[0] = '\0';
    }
    *edit_cursor_io = (int)strlen(edit_buf);
    *editing_str_io = true;
    snprintf(status_msg, status_cap, "Type value or leave empty for inherit");
  }
}

static void ensure_widget_visible(const Widget *wg, int body_h, int *scroll_y_io) {
  if (!wg) return;
  if (wg->y < *scroll_y_io) *scroll_y_io = wg->y;
  if (wg->y + wg->h > *scroll_y_io + body_h) *scroll_y_io = wg->y + wg->h - body_h;
  if (*scroll_y_io < 0) *scroll_y_io = 0;
}

static int find_spatial_next(const Widget *widgets, const int *focusables,
                             int fcount, int cur_fi, int dir) {
  if (fcount <= 0) return 0;
  const Widget *cur = &widgets[focusables[cur_fi]];
  int cx = cur->x + cur->w / 2;
  int cy = cur->y + cur->h / 2;

  if (dir == KEY_LEFT || dir == KEY_RIGHT) {
    int best = -1, best_score = 1000000;
    for (int i = 0; i < fcount; i++) {
      if (i == cur_fi) continue;
      const Widget *cand = &widgets[focusables[i]];
      int y_ov = (cand->y < cur->y + cur->h) && (cand->y + cand->h > cur->y);
      if (!y_ov) continue;
      int dx = (cand->x + cand->w / 2) - cx;
      if ((dir == KEY_RIGHT && dx > 0) || (dir == KEY_LEFT && dx < 0)) {
        int score = abs(dx);
        if (score < best_score) { best_score = score; best = i; }
      }
    }
    return best >= 0 ? best : cur_fi;
  }

  int best = -1, best_score = 1000000;
  for (int i = 0; i < fcount; i++) {
    if (i == cur_fi) continue;
    const Widget *cand = &widgets[focusables[i]];
    int dy = (cand->y + cand->h / 2) - cy;
    if ((dir == KEY_DOWN && dy > 0) || (dir == KEY_UP && dy < 0)) {
      int dx = abs((cand->x + cand->w / 2) - cx);
      int score = abs(dy) * 100 + dx;
      if (score < best_score) { best_score = score; best = i; }
    }
  }
  return best >= 0 ? best : cur_fi;
}

static int handle_wallpaper_cli(int argc, char **argv) {
  modernwm_get_config_dir(g_config_dir, sizeof(g_config_dir));
  modernwm_get_config_path(g_config_path, sizeof(g_config_path));

  ModernwmConfigState state;
  load_config(&state);

  const char *flag = argv[0];   /* flag is argv[0]; args follow */
  int rc = -1;

  if (strcmp(flag, "--get-wallpaper") == 0) {
    char reply[1024];
    if (send_ipc_command("get_wallpaper", reply, sizeof(reply)) && reply[0]) {
      printf("%s", reply);
      if (reply[strlen(reply) - 1] != '\n') putchar('\n');
      tui_free_config(&state);
      return 0;
    }
    /* JSON-escape path / mode / color */
    char ep[2 * 512 + 1], em[2 * 64 + 1], ec[2 * 32 + 1];
    escape_quoted(state.wallpaper_path, ep, sizeof(ep));
    escape_quoted(state.wallpaper_mode, em, sizeof(em));
    escape_quoted(state.wallpaper_color, ec, sizeof(ec));
    printf("{\"path\":\"%s\",\"mode\":\"%s\",\"color\":\"%s\"}\n", ep, em, ec);
    tui_free_config(&state);
    return 0;
  }

  if (strcmp(flag, "--list-wallpapers") == 0) {
    int n = tui_scanned_wallpaper_count();
    if (n == 0) {
      printf("No wallpapers found in ~/Pictures/Wallpapers, ~/Pictures, or /usr/share/backgrounds.\n");
    } else {
      for (int i = 0; i < n; i++) printf("%s\n", tui_scanned_wallpaper_path(i));
    }
    tui_free_config(&state);
    return 0;
  }

  if (strcmp(flag, "--set-wallpaper") == 0) {
    if (argc < 2) {
      fprintf(stderr, "Usage: mwm-config-cli --set-wallpaper <path|none> [fill|fit|stretch|center|tile|solid]\n");
      tui_free_config(&state);
      return 1;
    }
    const char *raw_path = argv[1];
    if (ci_eq(raw_path, "none") || ci_eq(raw_path, "clear") || raw_path[0] == '\0') {
      state.wallpaper_path[0] = '\0';
    } else {
      char expanded[512];
      modernwm_expand_user_path(raw_path, expanded, sizeof(expanded));
      safe_copy(state.wallpaper_path, sizeof(state.wallpaper_path), expanded[0] ? expanded : raw_path);
    }
    if (argc >= 3) {
      safe_copy(state.wallpaper_mode, sizeof(state.wallpaper_mode),
                modernwm_wallpaper_mode_str(modernwm_parse_wallpaper_mode(argv[2])));
    }
    char err[256] = "";
    if (!save_config_atomic_file(&state, g_config_dir, g_config_path, err, sizeof(err))) {
      fprintf(stderr, "Failed writing %s: %s\n", g_config_path, err);
      tui_free_config(&state);
      return 1;
    }

    char cmd[700];
    bool path_ipc_ok = true;
    if (state.wallpaper_path[0]) {
      /* match compositor order: set_wallpaper "<path>" <mode> */
      path_ipc_ok = wallpaper_path_ipc_safe(state.wallpaper_path);
      if (path_ipc_ok) {
        snprintf(cmd, sizeof(cmd), "set_wallpaper \"%s\" %s", state.wallpaper_path, state.wallpaper_mode);
      } else {
        cmd[0] = '\0'; /* unsendable path: live apply skipped, save+reload still applies */
      }
    } else {
      snprintf(cmd, sizeof(cmd), "set_wallpaper none %s", state.wallpaper_mode);
    }
    char reply[512];
    bool live = path_ipc_ok && send_ipc_command(cmd, reply, sizeof(reply));
    if (!live) (void)signal_compositor_usr2();
    printf("Wallpaper set: path=%s mode=%s%s\n",
           state.wallpaper_path[0] ? state.wallpaper_path : "(gradient)",
           state.wallpaper_mode, live ? " [applied live]" : " [saved]");
    tui_free_config(&state);
    return 0;
  }

  if (strcmp(flag, "--wallpaper-mode") == 0) {
    if (argc < 2) {
      fprintf(stderr, "Usage: mwm-config-cli --wallpaper-mode <fill|fit|stretch|center|tile|solid>\n");
      tui_free_config(&state);
      return 1;
    }
    safe_copy(state.wallpaper_mode, sizeof(state.wallpaper_mode),
              modernwm_wallpaper_mode_str(modernwm_parse_wallpaper_mode(argv[1])));
    char err[256] = "";
    if (!save_config_atomic_file(&state, g_config_dir, g_config_path, err, sizeof(err))) {
      fprintf(stderr, "Failed writing %s: %s\n", g_config_path, err);
      tui_free_config(&state);
      return 1;
    }

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "set_wallpaper_mode %s", state.wallpaper_mode);
    bool live = send_ipc_command(cmd, NULL, 0);
    if (!live) (void)signal_compositor_usr2();
    printf("Wallpaper mode set: %s%s\n", state.wallpaper_mode, live ? " [applied live]" : " [saved]");
    tui_free_config(&state);
    return 0;
  }

  if (strcmp(flag, "--wallpaper-color") == 0) {
    if (argc < 2) {
      fprintf(stderr, "Usage: mwm-config-cli --wallpaper-color <#RRGGBB|none>\n");
      tui_free_config(&state);
      return 1;
    }
    tui_normalize_hex_opt(argv[1], state.wallpaper_color, sizeof(state.wallpaper_color), true);
    char err[256] = "";
    if (!save_config_atomic_file(&state, g_config_dir, g_config_path, err, sizeof(err))) {
      fprintf(stderr, "Failed writing %s: %s\n", g_config_path, err);
      tui_free_config(&state);
      return 1;
    }

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "set_wallpaper_color %s",
             state.wallpaper_color[0] ? state.wallpaper_color : "none");
    bool live = send_ipc_command(cmd, NULL, 0);
    if (!live) (void)signal_compositor_usr2();
    printf("Wallpaper color set: %s%s\n",
           state.wallpaper_color[0] ? state.wallpaper_color : "(palette void_bg)",
           live ? " [applied live]" : " [saved]");
    tui_free_config(&state);
    return 0;
  }

  tui_free_config(&state);
  return rc;
}

int main(int argc, char **argv) {
  modernwm_migrate_legacy_config_if_needed();

  bool force_cli = false;
  int initial_tab = 0;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--cli") == 0 || strcmp(argv[i], "--terminal") == 0 ||
        strcmp(argv[i], "-t") == 0) {
      force_cli = true;
    } else if (strcmp(argv[i], "--tab") == 0) {
      if (i + 1 >= argc) {                       /* reject missing --tab arg */
        fprintf(stderr, "mwm-config-cli: --tab requires a tab name\n");
        return 2;
      }
      const char *tabname = argv[++i];
      if (!tui_tab_name_valid(tabname)) {        /* reject unknown tab arg */
        fprintf(stderr, "mwm-config-cli: unknown tab '%s'\n", tabname);
        return 2;
      }
      initial_tab = tui_find_tab_index(tabname);
    } else if (strcmp(argv[i], "--wallpaper-picker") == 0 || strcmp(argv[i], "--wallpaper") == 0) {
      initial_tab = tui_find_tab_index("wallpaper");
    } else if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
      printf("mwm-config-cli %s (ModernWM Configuration)\n", MODERNWM_VERSION);
      return 0;
    } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      printf("Usage: mwm-config-cli [OPTIONS]\n"
             "  (default)                             Opens native Wayland ModernWM Configuration GUI (or TUI in TTY)\n"
             "  --tab <name>                          Open directly on tab (wallpaper|decoration|tiling|colors|status_bar|keybinds|renderer|lock_idle)\n"
             "  --wallpaper-picker                    Open directly on the built-in Wallpaper Picker tab\n"
             "  --cli                                 Force terminal TUI mode\n"
             "  --set-wallpaper <path|none> [mode]    Set built-in wallpaper (modes: fill|fit|stretch|center|tile|solid)\n"
             "  --wallpaper-mode <mode>               Set wallpaper scaling mode\n"
             "  --wallpaper-color <#RRGGBB|none>      Set solid/letterbox background hex color\n"
             "  --get-wallpaper                       Print active wallpaper configuration JSON\n"
             "  --list-wallpapers                     Scan ~/Pictures and /usr/share/backgrounds for wallpapers\n");
      return 0;
    } else if (strcmp(argv[i], "--set-wallpaper") == 0 ||
               strcmp(argv[i], "--wallpaper-mode") == 0 ||
               strcmp(argv[i], "--wallpaper-color") == 0 ||
               strcmp(argv[i], "--get-wallpaper") == 0 ||
               strcmp(argv[i], "--list-wallpapers") == 0) {
      return handle_wallpaper_cli(argc - i, argv + i);
    } else {                                     /* reject unknown CLI flag */
      fprintf(stderr, "mwm-config-cli: unknown argument '%s'\n", argv[i]);
      return 2;
    }
  }

  modernwm_get_config_dir(g_config_dir, sizeof(g_config_dir));
  modernwm_get_config_path(g_config_path, sizeof(g_config_path));

  ModernwmConfigState state;
  bool existed = load_config(&state);

#ifdef MODERNWM_HAS_WAYLAND_GUI
  const char *wdisp = getenv("WAYLAND_DISPLAY");
  if (!force_cli && wdisp && wdisp[0]) {
    if (tui_run_wayland_gui(&state, existed, g_config_dir, g_config_path, initial_tab) == 0) {
      return 0;
    }
  }
#else
  (void)force_cli;
#endif

  if (!isatty(STDIN_FILENO)) {
    write_full_config(stdout, &state);
    return 0;
  }

  if (tcgetattr(STDIN_FILENO, &g_orig_termios) == 0) {
    struct termios raw = g_orig_termios;
    raw.c_iflag &= (tcflag_t)~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag |= OPOST | ONLCR;
    raw.c_cflag |= CS8;
    raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 1;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == 0) {
      g_raw_active = true;
    }
  }
  atexit(cleanup_terminal);

  struct sigaction sa_winch;
  memset(&sa_winch, 0, sizeof(sa_winch));
  sa_winch.sa_handler = handle_sigwinch;
  sigaction(SIGWINCH, &sa_winch, NULL);

  struct sigaction sa_quit;
  memset(&sa_quit, 0, sizeof(sa_quit));
  sa_quit.sa_handler = handle_quit_sig;
  sigaction(SIGINT, &sa_quit, NULL);
  sigaction(SIGTERM, &sa_quit, NULL);

  const char *enter_alt = "\x1b[?1049h\x1b[?25l\x1b[?1000h\x1b[?1002h\x1b[?1003h\x1b[?1006h";
  if (write(STDOUT_FILENO, enter_alt, strlen(enter_alt)) < 0) {
    /* best-effort terminal enter */
  }

  int tab_idx = clamp_i(initial_tab, 0, TAB_COUNT - 1);
  int focus_idx = 0;
  int scroll_y = 0;
  int side_scroll = (tab_idx >= 5) ? (tab_idx * 3) : 0;
  int hover_tab = -1;
  int hover_widget_id = -1;
  bool hover_save = false;
  bool hover_quit = false;
  int drag_slider_wid = -1;
  bool drag_scrollbar = false;

  bool editing_str = false;
  char edit_buf[512] = "";
  int edit_cursor = 0;
  bool dirty = false;
  bool reloaded_flash = false;
  char status_msg[512];
  if (existed) {
    snprintf(status_msg, sizeof(status_msg), "Loaded %.400s", g_config_path);
  } else {
    snprintf(status_msg, sizeof(status_msg), "Using defaults — click Save & Reload [S] to write");
  }

  Widget widgets[MAX_WIDGETS];
  int wcount = 0;
  int canvas_h = 0;

  render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
            hover_tab, hover_widget_id, hover_save, hover_quit,
            editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
            widgets, &wcount, &canvas_h);

  while (!g_quit_sig) {
    if (g_resized) {
      g_resized = 0;
      render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                hover_tab, hover_widget_id, hover_save, hover_quit,
                editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                widgets, &wcount, &canvas_h);
    }

    struct pollfd pfd = {STDIN_FILENO, POLLIN, 0};
    if (poll(&pfd, 1, 100) <= 0) continue;

    int ch = 0;
    MouseEvent mouse = {0};
    KeyCode k = read_key(&ch, &mouse);
    if (k == KEY_NONE) continue;

    int focusables[MAX_WIDGETS];
    int fcount = 0;
    for (int i = 0; i < wcount; i++) {
      if (widgets[i].focusable) focusables[fcount++] = i;
    }
    if (focus_idx >= fcount) focus_idx = fcount > 0 ? fcount - 1 : 0;
    Widget *f = fcount > 0 ? &widgets[focusables[focus_idx]] : NULL;

    int cols, rows;
    get_term_size(&cols, &rows);
    LayoutGeom g;
    compute_geom(cols, rows, &g);

    if (k == KEY_MOUSE) {
      if (mouse.press && (mouse.btn == 64 || mouse.btn == 65)) {
        int delta = (mouse.btn == 64) ? -3 : 3;
        if (mouse.x < g.side_w) side_scroll += delta;
        else scroll_y += delta;
        render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                  hover_tab, hover_widget_id, hover_save, hover_quit,
                  editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                  widgets, &wcount, &canvas_h);
        continue;
      }

      if (!mouse.press) {
        drag_slider_wid = -1;
        drag_scrollbar = false;
        continue;
      }

      if (mouse.motion) {
        if (mouse.btn == 3) { drag_slider_wid = -1; drag_scrollbar = false; }
        if (drag_scrollbar) {
          int max_sc = canvas_h - g.body_h;
          if (max_sc > 0 && g.sb_h > 1) {
            double r = (double)(mouse.y - g.sb_y) / (double)(g.sb_h - 1);
            scroll_y = (int)lround(clamp_d(r, 0.0, 1.0) * max_sc);
          }
          render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                    hover_tab, hover_widget_id, hover_save, hover_quit,
                    editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                    widgets, &wcount, &canvas_h);
          continue;
        }
        if (drag_slider_wid >= 0 && drag_slider_wid < wcount) {
          Widget *sw = &widgets[drag_slider_wid];
          int track_x = g.right_x + sw->x + 2;
          int track_w = sw->w - 4;
          if (track_w > 1) {
            double r = (double)(mouse.x - track_x) / (double)(track_w - 1);
            set_slider_ratio(sw, r, &dirty, status_msg, sizeof(status_msg));
            reloaded_flash = false;
          }
          render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                    hover_tab, hover_widget_id, hover_save, hover_quit,
                    editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                    widgets, &wcount, &canvas_h);
          continue;
        }

        int old_ht = hover_tab, old_hw = hover_widget_id;
        bool old_hs = hover_save, old_hq = hover_quit;

        hover_save = (mouse.x >= g.save_x && mouse.x < g.save_x + g.save_w &&
                      mouse.y >= g.save_y && mouse.y < g.save_y + g.save_h);
        hover_quit = (mouse.x >= g.quit_x && mouse.x < g.quit_x + g.quit_w &&
                      mouse.y == g.quit_y);
        hover_tab = -1;
        if (mouse.x >= 1 && mouse.x < g.side_w - 1 &&
            mouse.y >= g.body_y + 1 && mouse.y < g.body_y + g.body_h - 2) {
          int ti = (mouse.y - (g.body_y + 1) + side_scroll) / 3;
          if (ti >= 0 && ti < TAB_COUNT) hover_tab = ti;
        }
        hover_widget_id = -1;
        if (mouse.x >= g.right_x && mouse.x < g.right_x + g.right_w &&
            mouse.y >= g.body_y && mouse.y < g.body_y + g.body_h) {
          int vx = mouse.x - g.right_x;
          int vy = mouse.y - g.body_y + scroll_y;
          for (int i = wcount - 1; i >= 0; i--) {
            Widget *wg = &widgets[i];
            if (!wg->focusable) continue;
            if (vx >= wg->x && vx < wg->x + wg->w && vy >= wg->y && vy < wg->y + wg->h) {
              hover_widget_id = wg->id;
              break;
            }
          }
        }
        if (old_ht != hover_tab || old_hw != hover_widget_id ||
            old_hs != hover_save || old_hq != hover_quit) {
          render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                    hover_tab, hover_widget_id, hover_save, hover_quit,
                    editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                    widgets, &wcount, &canvas_h);
        }
        continue;
      }

      if (mouse.btn != 0 && mouse.btn != 2) continue;
      if (editing_str) {
        commit_inline_edit(&state, f, &editing_str, edit_buf, &dirty, status_msg, sizeof(status_msg));
      }

      if (mouse.btn == 0 && mouse.x >= g.save_x && mouse.x < g.save_x + g.save_w &&
          mouse.y >= g.save_y && mouse.y < g.save_y + g.save_h) {
        if (save_and_reload(&state, &reloaded_flash, status_msg, sizeof(status_msg))) dirty = false;
        render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                  hover_tab, hover_widget_id, hover_save, hover_quit,
                  editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                  widgets, &wcount, &canvas_h);
        continue;
      }

      if (mouse.btn == 0 && mouse.x >= g.quit_x && mouse.x < g.quit_x + g.quit_w &&
          mouse.y == g.quit_y) {
        break;
      }

      if (mouse.btn == 0 && mouse.x == g.sb_x && mouse.y >= g.sb_y && mouse.y < g.sb_y + g.sb_h) {
        drag_scrollbar = true;
        int max_sc = canvas_h - g.body_h;
        if (max_sc > 0 && g.sb_h > 1) {
          double r = (double)(mouse.y - g.sb_y) / (double)(g.sb_h - 1);
          scroll_y = (int)lround(clamp_d(r, 0.0, 1.0) * max_sc);
        }
        render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                  hover_tab, hover_widget_id, hover_save, hover_quit,
                  editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                  widgets, &wcount, &canvas_h);
        continue;
      }

      if (mouse.btn == 0 && mouse.x >= 1 && mouse.x < g.side_w - 1 &&
          mouse.y >= g.body_y + 1 && mouse.y < g.body_y + g.body_h - 2) {
        int ti = (mouse.y - (g.body_y + 1) + side_scroll) / 3;
        if (ti >= 0 && ti < TAB_COUNT && ti != tab_idx) {
          tab_idx = ti;
          focus_idx = 0;
          scroll_y = 0;
          snprintf(status_msg, sizeof(status_msg), "Section: [%s]", TABS[tab_idx]);
        }
        render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                  hover_tab, hover_widget_id, hover_save, hover_quit,
                  editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                  widgets, &wcount, &canvas_h);
        continue;
      }

      if (mouse.x >= g.right_x && mouse.x < g.right_x + g.right_w &&
          mouse.y >= g.body_y && mouse.y < g.body_y + g.body_h) {
        int vx = mouse.x - g.right_x;
        int vy = mouse.y - g.body_y + scroll_y;
        Widget *hit = NULL;
        for (int i = wcount - 1; i >= 0; i--) {
          if (!widgets[i].focusable) continue;
          Widget *wg = &widgets[i];
          if (vx >= wg->x && vx < wg->x + wg->w && vy >= wg->y && vy < wg->y + wg->h) {
            hit = wg;
            break;
          }
        }
        if (hit) {
          for (int fi = 0; fi < fcount; fi++) {
            if (focusables[fi] == hit->id) { focus_idx = fi; break; }
          }
          if (hit->kind == WK_PALETTE_CARD && hit->palette_idx >= 0) {
            if (hit->palette_idx >= PALETTE_COUNT) {
              safe_copy(state.palette_preset, sizeof(state.palette_preset), "custom");
              snprintf(status_msg, sizeof(status_msg), "Palette: Custom");
            } else {
              safe_copy(state.palette_preset, sizeof(state.palette_preset), PALETTES[hit->palette_idx].id);
              tui_sync_palette_hex_from_preset(&state, PALETTES[hit->palette_idx].id);
              snprintf(status_msg, sizeof(status_msg), "Palette: %s", PALETTES[hit->palette_idx].name);
            }
            dirty = true;
            reloaded_flash = false;
          } else if (hit->kind == WK_TOGGLE_CARD && hit->bptr) {
            *hit->bptr = !(*hit->bptr);
            dirty = true;
            reloaded_flash = false;
            snprintf(status_msg, sizeof(status_msg), "%s: %s", hit->label, *hit->bptr ? "true" : "false");
          } else if (hit->kind == WK_SEGMENT_BTN) {
            if (hit->sptr && hit->seg_val) {
              safe_copy(hit->sptr, hit->scap, hit->seg_val);
              snprintf(status_msg, sizeof(status_msg), "Selected %s", hit->seg_val);
            } else if (hit->iptr) {
              *hit->iptr = hit->int_choice;
              snprintf(status_msg, sizeof(status_msg), "Selected %s (%d)", hit->label, hit->int_choice);
            }
            dirty = true;
            reloaded_flash = false;
          } else if (hit->kind == WK_SLIDER_CARD) {
            drag_slider_wid = hit->id;
            int track_x = g.right_x + hit->x + 2;
            int track_w = hit->w - 4;
            if (track_w > 1) {
              double r = (double)(mouse.x - track_x) / (double)(track_w - 1);
              set_slider_ratio(hit, r, &dirty, status_msg, sizeof(status_msg));
              reloaded_flash = false;
            }
          } else if (hit->kind == WK_TRISTATE_BTN && hit->tptr) {
            int dir = (mouse.btn == 2) ? -1 : 1;
            int next = ((int)(*hit->tptr) + dir + 3) % 3;
            *hit->tptr = (TriState)next;
            dirty = true;
            reloaded_flash = false;
            snprintf(status_msg, sizeof(status_msg), "%s: %s", hit->label, tristate_str(*hit->tptr));
          } else if (hit->kind == WK_INPUT_BOX) {
            start_inline_edit(hit, &editing_str, edit_buf, sizeof(edit_buf), &edit_cursor,
                              status_msg, sizeof(status_msg));
          } else if (hit->kind == WK_OPTNUM_BOX) {
            if (mouse.btn == 2 && hit->has_ptr) {
              *hit->has_ptr = false;
              dirty = true;
              reloaded_flash = false;
              snprintf(status_msg, sizeof(status_msg), "%s: inherit", hit->label);
            } else {
              start_inline_edit(hit, &editing_str, edit_buf, sizeof(edit_buf), &edit_cursor,
                                status_msg, sizeof(status_msg));
            }
          } else if (hit->kind == WK_ACCENT_BTN && hit->is_add_rule) {
            if (state.rule_count < MAX_RULES) {
              rule_init_empty(&state.rules[state.rule_count++]);
              dirty = true;
              reloaded_flash = false;
              render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                        hover_tab, hover_widget_id, hover_save, hover_quit,
                        editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                        widgets, &wcount, &canvas_h);
              scroll_y = canvas_h - g.body_h;
              if (scroll_y < 0) scroll_y = 0;
              snprintf(status_msg, sizeof(status_msg), "Added Rule #%d — click match box to target an app", state.rule_count);
            } else {
              snprintf(status_msg, sizeof(status_msg), "Maximum rule limit (%d) reached", MAX_RULES);
            }
          } else if (hit->kind == WK_DANGER_ICON_BTN && hit->is_del_rule) {
            int ri = hit->rule_idx;
            if (ri >= 0 && ri < state.rule_count) {
              for (int j = ri; j + 1 < state.rule_count; j++) state.rules[j] = state.rules[j + 1];
              state.rule_count--;
              dirty = true;
              reloaded_flash = false;
              snprintf(status_msg, sizeof(status_msg), "Removed Window Rule #%d", ri + 1);
            }
          } else if (hit->kind == WK_ACCENT_BTN && hit->is_add_keybind) {
            if (state.custom_keybind_count < MAX_CUSTOM_KEYBINDS) {
              keybind_init_empty(&state.custom_keybinds[state.custom_keybind_count++]);
              dirty = true;
              reloaded_flash = false;
              render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                        hover_tab, hover_widget_id, hover_save, hover_quit,
                        editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                        widgets, &wcount, &canvas_h);
              scroll_y = canvas_h - g.body_h;
              if (scroll_y < 0) scroll_y = 0;
              snprintf(status_msg, sizeof(status_msg), "Added Keybind #%d — click keys & exec boxes", state.custom_keybind_count);
            } else {
              snprintf(status_msg, sizeof(status_msg), "Maximum custom keybind limit (%d) reached", MAX_CUSTOM_KEYBINDS);
            }
          } else if (hit->kind == WK_DANGER_ICON_BTN && hit->is_del_keybind) {
            int ki = hit->keybind_idx;
            if (ki >= 0 && ki < state.custom_keybind_count) {
              for (int j = ki; j + 1 < state.custom_keybind_count; j++) state.custom_keybinds[j] = state.custom_keybinds[j + 1];
              state.custom_keybind_count--;
              dirty = true;
              reloaded_flash = false;
              snprintf(status_msg, sizeof(status_msg), "Removed Custom Keybind #%d", ki + 1);
            }
          } else if (hit->kind == WK_ACCENT_BTN && hit->is_lock_now) {
            if (send_ipc_command("lock_session", NULL, 0)) {
              snprintf(status_msg, sizeof(status_msg), "Sent lock_session to ModernWM");
            } else {
              snprintf(status_msg, sizeof(status_msg), "ModernWM IPC socket not active (start ModernWM session to test lock)");
            }
          }
        }
        render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                  hover_tab, hover_widget_id, hover_save, hover_quit,
                  editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                  widgets, &wcount, &canvas_h);
        continue;
      }
      continue;
    }

    if (editing_str && f) {
      if (k == KEY_ENTER) {
        commit_inline_edit(&state, f, &editing_str, edit_buf, &dirty, status_msg, sizeof(status_msg));
        reloaded_flash = false;
      } else if (k == KEY_ESC) {
        editing_str = false;
        snprintf(status_msg, sizeof(status_msg), "Edit cancelled");
      } else if (k == KEY_LEFT) {
        if (edit_cursor > 0) edit_cursor--;
      } else if (k == KEY_RIGHT) {
        if (edit_cursor < (int)strlen(edit_buf)) edit_cursor++;
      } else if (k == KEY_HOME) {
        edit_cursor = 0;
      } else if (k == KEY_END) {
        edit_cursor = (int)strlen(edit_buf);
      } else if (k == KEY_BACKSPACE) {
        if (edit_cursor > 0) {
          size_t len = strlen(edit_buf);
          memmove(edit_buf + edit_cursor - 1, edit_buf + edit_cursor, len - (size_t)edit_cursor + 1);
          edit_cursor--;
        }
      } else if (k == KEY_DELETE) {
        size_t len = strlen(edit_buf);
        if (edit_cursor < (int)len) {
          memmove(edit_buf + edit_cursor, edit_buf + edit_cursor + 1, len - (size_t)edit_cursor);
        }
      } else if ((k == KEY_CHAR && ch >= ' ' && ch <= '~') || k == KEY_UTF8) {
        size_t len = strlen(edit_buf);
        size_t maxc = (f->kind == WK_INPUT_BOX && f->scap > 0) ? f->scap : sizeof(edit_buf);
        const char *ins = NULL; size_t ins_len = 0;
        char one[2] = {0,0};
        if (k == KEY_UTF8) { ins = g_utf8_seq; ins_len = (size_t)g_utf8_seq_len; }  /* valid UTF-8 */
        else { one[0] = (char)ch; ins = one; ins_len = 1; }
        if (len + ins_len < maxc && len + ins_len < sizeof(edit_buf)) {
          memmove(edit_buf + edit_cursor + ins_len, edit_buf + edit_cursor, len - (size_t)edit_cursor + 1);
          memcpy(edit_buf + edit_cursor, ins, ins_len);
          edit_cursor += (int)ins_len;
        }
      }
      render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                hover_tab, hover_widget_id, hover_save, hover_quit,
                editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                widgets, &wcount, &canvas_h);
      continue;
    }

    if (k == KEY_CTRL_C || (k == KEY_CHAR && (ch == 'q' || ch == 'Q'))) break;
    if (k == KEY_CHAR && (ch == 's' || ch == 'S')) {
      if (save_and_reload(&state, &reloaded_flash, status_msg, sizeof(status_msg))) dirty = false;
      render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                hover_tab, hover_widget_id, hover_save, hover_quit,
                editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                widgets, &wcount, &canvas_h);
      continue;
    }
    if (k == KEY_CHAR && (ch == 'a' || ch == 'A') && strcmp(TABS[tab_idx], "decoration") == 0) {
      if (state.rule_count < MAX_RULES) {
        rule_init_empty(&state.rules[state.rule_count++]);
        dirty = true;
        reloaded_flash = false;
        render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                  hover_tab, hover_widget_id, hover_save, hover_quit,
                  editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                  widgets, &wcount, &canvas_h);
        scroll_y = canvas_h - g.body_h;
        if (scroll_y < 0) scroll_y = 0;
        snprintf(status_msg, sizeof(status_msg), "Added Rule #%d", state.rule_count);
      }
      render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                hover_tab, hover_widget_id, hover_save, hover_quit,
                editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                widgets, &wcount, &canvas_h);
      continue;
    }
    if (k == KEY_CHAR && (ch == 'a' || ch == 'A') && strcmp(TABS[tab_idx], "keybinds") == 0) {
      if (state.custom_keybind_count < MAX_CUSTOM_KEYBINDS) {
        keybind_init_empty(&state.custom_keybinds[state.custom_keybind_count++]);
        dirty = true;
        reloaded_flash = false;
        render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                  hover_tab, hover_widget_id, hover_save, hover_quit,
                  editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                  widgets, &wcount, &canvas_h);
        scroll_y = canvas_h - g.body_h;
        if (scroll_y < 0) scroll_y = 0;
        snprintf(status_msg, sizeof(status_msg), "Added Custom Keybind #%d", state.custom_keybind_count);
      }
      render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
                hover_tab, hover_widget_id, hover_save, hover_quit,
                editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
                widgets, &wcount, &canvas_h);
      continue;
    }

    if (k == KEY_TAB || k == KEY_SHIFT_TAB) {
      if (k == KEY_TAB) tab_idx = (tab_idx + 1) % TAB_COUNT;
      else tab_idx = (tab_idx - 1 + TAB_COUNT) % TAB_COUNT;
      focus_idx = 0;
      scroll_y = 0;
      int tab_area_h = g.body_h - 3;
      if (tab_area_h < 3) tab_area_h = g.body_h - 1;
      int ty0 = tab_idx * 3;
      if (ty0 < side_scroll) side_scroll = ty0;
      if (ty0 + 3 > side_scroll + tab_area_h) side_scroll = ty0 + 3 - tab_area_h;
      snprintf(status_msg, sizeof(status_msg), "Section: [%s]", TABS[tab_idx]);
    } else if (k == KEY_UP || k == KEY_DOWN) {
      focus_idx = find_spatial_next(widgets, focusables, fcount, focus_idx, k);
      if (fcount > 0) ensure_widget_visible(&widgets[focusables[focus_idx]], g.body_h, &scroll_y);
    } else if (k == KEY_PGUP) {
      scroll_y -= g.body_h / 2;
      if (scroll_y < 0) scroll_y = 0;
    } else if (k == KEY_PGDN) {
      scroll_y += g.body_h / 2;
    } else if (k == KEY_HOME) {
      scroll_y = 0;
      focus_idx = 0;
    } else if (k == KEY_END) {
      scroll_y = canvas_h;
      focus_idx = fcount > 0 ? fcount - 1 : 0;
    } else if (k == KEY_LEFT || k == KEY_RIGHT) {
      if (f && (f->kind == WK_SLIDER_CARD || f->kind == WK_OPTNUM_BOX)) {
        step_numeric_widget(f, k == KEY_RIGHT ? 1 : -1, &dirty, status_msg, sizeof(status_msg));
        reloaded_flash = false;
      } else if (f && f->kind == WK_TRISTATE_BTN && f->tptr) {
        int dir = (k == KEY_RIGHT) ? 1 : -1;
        *f->tptr = (TriState)(((int)(*f->tptr) + dir + 3) % 3);
        dirty = true;
        reloaded_flash = false;
      } else {
        focus_idx = find_spatial_next(widgets, focusables, fcount, focus_idx, k);
        if (fcount > 0) ensure_widget_visible(&widgets[focusables[focus_idx]], g.body_h, &scroll_y);
      }
    } else if (f && (k == KEY_ENTER || (k == KEY_CHAR && ch == ' '))) {
      if (f->kind == WK_PALETTE_CARD && f->palette_idx >= 0) {
        if (f->palette_idx >= PALETTE_COUNT) {
          safe_copy(state.palette_preset, sizeof(state.palette_preset), "custom");
          snprintf(status_msg, sizeof(status_msg), "Palette: Custom");
        } else {
          safe_copy(state.palette_preset, sizeof(state.palette_preset), PALETTES[f->palette_idx].id);
          tui_sync_palette_hex_from_preset(&state, PALETTES[f->palette_idx].id);
          snprintf(status_msg, sizeof(status_msg), "Palette: %s", PALETTES[f->palette_idx].name);
        }
        dirty = true;
        reloaded_flash = false;
      } else if (f->kind == WK_TOGGLE_CARD && f->bptr) {
        *f->bptr = !(*f->bptr);
        dirty = true;
        reloaded_flash = false;
      } else if (f->kind == WK_SEGMENT_BTN) {
        if (f->sptr && f->seg_val) safe_copy(f->sptr, f->scap, f->seg_val);
        else if (f->iptr) *f->iptr = f->int_choice;
        dirty = true;
        reloaded_flash = false;
      } else if (f->kind == WK_TRISTATE_BTN && f->tptr) {
        *f->tptr = (TriState)(((int)(*f->tptr) + 1) % 3);
        dirty = true;
        reloaded_flash = false;
      } else if (f->kind == WK_INPUT_BOX) {
        start_inline_edit(f, &editing_str, edit_buf, sizeof(edit_buf), &edit_cursor,
                          status_msg, sizeof(status_msg));
      } else if (f->kind == WK_OPTNUM_BOX) {
        if (k == KEY_CHAR && ch == ' ' && f->has_ptr && *f->has_ptr) {
          *f->has_ptr = false;
          dirty = true;
          reloaded_flash = false;
        } else {
          start_inline_edit(f, &editing_str, edit_buf, sizeof(edit_buf), &edit_cursor,
                            status_msg, sizeof(status_msg));
        }
      } else if (f->kind == WK_ACCENT_BTN && f->is_add_rule) {
        if (state.rule_count < MAX_RULES) {
          rule_init_empty(&state.rules[state.rule_count++]);
          dirty = true;
          reloaded_flash = false;
        }
      } else if (f->kind == WK_DANGER_ICON_BTN && f->is_del_rule) {
        int ri = f->rule_idx;
        if (ri >= 0 && ri < state.rule_count) {
          for (int j = ri; j + 1 < state.rule_count; j++) state.rules[j] = state.rules[j + 1];
          state.rule_count--;
          dirty = true;
          reloaded_flash = false;
        }
      } else if (f->kind == WK_ACCENT_BTN && f->is_add_keybind) {
        if (state.custom_keybind_count < MAX_CUSTOM_KEYBINDS) {
          keybind_init_empty(&state.custom_keybinds[state.custom_keybind_count++]);
          dirty = true;
          reloaded_flash = false;
        }
      } else if (f->kind == WK_DANGER_ICON_BTN && f->is_del_keybind) {
        int ki = f->keybind_idx;
        if (ki >= 0 && ki < state.custom_keybind_count) {
          for (int j = ki; j + 1 < state.custom_keybind_count; j++) state.custom_keybinds[j] = state.custom_keybinds[j + 1];
          state.custom_keybind_count--;
          dirty = true;
          reloaded_flash = false;
        }
      } else if (f->kind == WK_ACCENT_BTN && f->is_lock_now) {
        if (send_ipc_command("lock_session", NULL, 0)) {
          snprintf(status_msg, sizeof(status_msg), "Sent lock_session to ModernWM");
        } else {
          snprintf(status_msg, sizeof(status_msg), "ModernWM IPC socket not active (start ModernWM session to test lock)");
        }
      } else if (f->kind == WK_SLIDER_CARD) {
        step_numeric_widget(f, 1, &dirty, status_msg, sizeof(status_msg));
        reloaded_flash = false;
      }
    }

    render_ui(&state, tab_idx, &focus_idx, &scroll_y, &side_scroll,
              hover_tab, hover_widget_id, hover_save, hover_quit,
              editing_str, edit_buf, edit_cursor, dirty, reloaded_flash, status_msg,
              widgets, &wcount, &canvas_h);
  }

  return 0;
}

/* ---- shared const tables (single definition; declared extern in header) ---- */
const TuiPalette PALETTES[] = {
  {
    "astral-cyan", "Astral Cyan",
    {28, 32, 39}, {36, 41, 51}, {44, 50, 62},
    {65, 74, 92}, {34, 211, 238}, {167, 139, 250},
    {232, 237, 245}, {150, 163, 184}, {224, 242, 254},
    {52, 211, 153}, {251, 113, 133},
  },
  {
    "phosphor-amber", "Phosphor Amber",
    {31, 29, 27}, {40, 37, 34}, {49, 45, 41},
    {75, 68, 61}, {229, 154, 36}, {56, 189, 248},
    {245, 239, 230}, {175, 161, 141}, {253, 230, 138},
    {52, 211, 153}, {251, 113, 133},
  },
  {
    "pc98-emerald", "PC-98 Jade",
    {26, 33, 30}, {34, 43, 39}, {43, 54, 49},
    {62, 82, 73}, {52, 211, 153}, {251, 191, 36},
    {232, 244, 237}, {139, 178, 158}, {209, 250, 229},
    {56, 189, 248}, {251, 113, 133},
  },
  {
    "solaris-crimson", "Solaris Crimson",
    {33, 27, 36}, {42, 35, 46}, {51, 43, 56},
    {79, 64, 89}, {251, 113, 133}, {251, 191, 36},
    {248, 237, 241}, {178, 145, 166}, {255, 228, 230},
    {52, 211, 153}, {251, 113, 133},
  },
  {
    "nordic-mono", "Nordic Mono",
    {30, 34, 42}, {38, 43, 53}, {47, 53, 66},
    {70, 79, 99}, {96, 165, 250}, {203, 213, 225},
    {241, 245, 249}, {148, 163, 184}, {248, 250, 252},
    {163, 190, 140}, {251, 113, 133},
  },};
const int PALETTE_COUNT = (int)(sizeof(PALETTES) / sizeof(PALETTES[0]));

const char *TABS[] = {
  "wallpaper",
  "decoration",
  "tiling",
  "colors",
  "status_bar",
  "keybinds",
  "session",
  "renderer",
  "lock_idle",};
const char *TAB_LABELS[] = {
  "Wallpaper",
  "Borders & FX",
  "Tiling",
  "Colors",
  "Status Bar",
  "Keybinds",
  "Session & Sandbox",
  "Display",
  "Lock & Idle",};
const int TAB_COUNT = (int)(sizeof(TABS) / sizeof(TABS[0]));
