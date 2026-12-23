#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "modernwm-common.h"
#include "mwm_ipc_proto.h"
#include "mwm-config-engine.h"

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

/* Keywords that identify each palette (case-insensitive) for config value
 * matching; must stay in sync with the compositor's apply_palette_preset. */
static const char *const PALETTE_KEYWORDS[][4] = {
  {NULL},                              /* astral-cyan (default/fallback) */
  {"amber", "phosphor", NULL, NULL}, /* phosphor-amber */
  {"emerald", "jade", "pc98", NULL}, /* pc98-emerald */
  {"crimson", "solaris", NULL, NULL},/* solaris-crimson */
  {"nordic", "mono", NULL, NULL},    /* nordic-mono */
};

/* case-insensitive substring search (NULL-safe) */
static bool ci_str_contains(const char *hay, const char *needle) {
  if (!hay || !needle || !*needle || !*hay) return false;
  size_t nl = strlen(needle);
  for (size_t i = 0; i + nl <= strlen(hay); i++) {
    if (strncasecmp(hay + i, needle, nl) == 0) return true;
  }
  return false;
}

static const MwmPalette *find_palette(const char *id) {
  for (int i = 0; i < PALETTE_COUNT; i++) {
    if (id && strcmp(PALETTES[i].id, id) == 0) return &PALETTES[i];
  }
  if (id) {
    for (int i = 0; i < PALETTE_COUNT; i++) {
      for (int k = 0; PALETTE_KEYWORDS[i][k]; k++) {
        if (ci_str_contains(id, PALETTE_KEYWORDS[i][k])) return &PALETTES[i];
      }
    }
  }
  return &PALETTES[0];
}

static void rgb_to_hex(Rgb c, char *out, size_t cap) {
  snprintf(out, cap, "#%02X%02X%02X",
           clamp_i(c.r, 0, 255), clamp_i(c.g, 0, 255), clamp_i(c.b, 0, 255));
}

bool mwm_cfg_parse_hex_rgb(const char *raw, Rgb *out) {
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

void mwm_cfg_normalize_hex_opt(const char *raw, char *out, size_t cap, bool allow_empty) {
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
  if (mwm_cfg_parse_hex_rgb(t, &c)) {
    rgb_to_hex(c, out, cap);
  } else if (allow_empty) {
    out[0] = '\0';
  }
}

void mwm_cfg_sync_palette_hex_from_preset(ModernwmConfigState *s, const char *preset_id) {
  if (!s) return;
  const MwmPalette *p = find_palette(preset_id ? preset_id : "astral-cyan");
  rgb_to_hex(p->void_bg, s->pal_void_bg, sizeof(s->pal_void_bg));
  rgb_to_hex(p->surface_bg, s->pal_surface_bg, sizeof(s->pal_surface_bg));
  rgb_to_hex(p->panel_bg, s->pal_panel_bg, sizeof(s->pal_panel_bg));
  rgb_to_hex(p->border, s->pal_border_color, sizeof(s->pal_border_color));
  rgb_to_hex(p->accent, s->pal_accent_color, sizeof(s->pal_accent_color));
  rgb_to_hex(p->sec, s->pal_secondary_color, sizeof(s->pal_secondary_color));
  rgb_to_hex(p->text, s->pal_text_color, sizeof(s->pal_text_color));
  rgb_to_hex(p->muted, s->pal_muted_color, sizeof(s->pal_muted_color));
}

static bool palette_matches_named_preset(const ModernwmConfigState *s, const MwmPalette *p) {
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

bool mwm_cfg_palette_matches_preset(const ModernwmConfigState *s, const MwmPalette *p) {
  return palette_matches_named_preset(s, p);
}

void mwm_cfg_resolve_active_palette(const ModernwmConfigState *s, MwmPalette *out) {
  const MwmPalette *base = find_palette(s->palette_preset);
  *out = *base;
  if (ci_eq(s->palette_preset, "custom")) {
    out->id = "custom";
    out->name = "Custom";
  }
  mwm_cfg_parse_hex_rgb(s->pal_void_bg, &out->void_bg);
  mwm_cfg_parse_hex_rgb(s->pal_surface_bg, &out->surface_bg);
  mwm_cfg_parse_hex_rgb(s->pal_panel_bg, &out->panel_bg);
  mwm_cfg_parse_hex_rgb(s->pal_border_color, &out->border);
  mwm_cfg_parse_hex_rgb(s->pal_accent_color, &out->accent);
  mwm_cfg_parse_hex_rgb(s->pal_secondary_color, &out->sec);
  mwm_cfg_parse_hex_rgb(s->pal_text_color, &out->text);
  mwm_cfg_parse_hex_rgb(s->pal_muted_color, &out->muted);
  if (ci_eq(s->palette_preset, "custom")) {
    out->star_core = mix_rgb(out->text, out->accent, 0.25);
  }
}

void mwm_cfg_resolve_border_rgbs(const ModernwmConfigState *s, const MwmPalette *pal,
                             bool active, Rgb *out_a, Rgb *out_b) {
  Rgb primary = pal->accent;
  Rgb secondary = pal->sec;
  Rgb inactive = pal->border;
  mwm_cfg_parse_hex_rgb(s->border_color_a, &primary);
  mwm_cfg_parse_hex_rgb(s->border_color_b, &secondary);
  mwm_cfg_parse_hex_rgb(s->border_inactive_color, &inactive);
  if (out_a) *out_a = active ? primary : inactive;
  if (out_b) *out_b = active ? secondary : mix_rgb(inactive, secondary, 0.28);
}

void mwm_cfg_free_config(ModernwmConfigState *s);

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

void mwm_cfg_free_config(ModernwmConfigState *s) { free_config_lines(s); }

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
  mwm_cfg_sync_palette_hex_from_preset(s, "astral-cyan");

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

  /* [default_apps] — empty means auto-detect from PATH */
  s->default_terminal[0] = '\0';
  s->default_browser[0] = '\0';
  s->default_file_manager[0] = '\0';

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
    "session","sandbox","keybinds","apps","default_apps",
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
        mwm_cfg_normalize_hex_opt(val, s->wallpaper_color, sizeof(s->wallpaper_color), true);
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
        mwm_cfg_normalize_hex_opt(val, s->border_color_a, sizeof(s->border_color_a), true);
      } else if (strcmp(key, "border_color_b") == 0) {
        mwm_cfg_normalize_hex_opt(val, s->border_color_b, sizeof(s->border_color_b), true);
      } else if (strcmp(key, "border_inactive_color") == 0) {
        mwm_cfg_normalize_hex_opt(val, s->border_inactive_color, sizeof(s->border_inactive_color), true);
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
        mwm_cfg_normalize_hex_opt(val, pal_ov_void, sizeof(pal_ov_void), true);
        if (pal_ov_void[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "surface_bg") == 0) {
        mwm_cfg_normalize_hex_opt(val, pal_ov_surface, sizeof(pal_ov_surface), true);
        if (pal_ov_surface[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "panel_bg") == 0) {
        mwm_cfg_normalize_hex_opt(val, pal_ov_panel, sizeof(pal_ov_panel), true);
        if (pal_ov_panel[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "border_color") == 0) {
        mwm_cfg_normalize_hex_opt(val, pal_ov_border, sizeof(pal_ov_border), true);
        if (pal_ov_border[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "accent_color") == 0) {
        mwm_cfg_normalize_hex_opt(val, pal_ov_accent, sizeof(pal_ov_accent), true);
        if (pal_ov_accent[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "secondary_color") == 0) {
        mwm_cfg_normalize_hex_opt(val, pal_ov_sec, sizeof(pal_ov_sec), true);
        if (pal_ov_sec[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "text_color") == 0) {
        mwm_cfg_normalize_hex_opt(val, pal_ov_text, sizeof(pal_ov_text), true);
        if (pal_ov_text[0]) has_pal_custom_hex = true;
      } else if (strcmp(key, "muted_color") == 0) {
        mwm_cfg_normalize_hex_opt(val, pal_ov_muted, sizeof(pal_ov_muted), true);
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
    } else if (strcmp(sec, "apps") == 0 || strcmp(sec, "default_apps") == 0) {
      if (strcmp(key, "terminal") == 0) safe_copy(s->default_terminal, sizeof(s->default_terminal), val);
      else if (strcmp(key, "browser") == 0) safe_copy(s->default_browser, sizeof(s->default_browser), val);
      else if (strcmp(key, "file_manager") == 0) safe_copy(s->default_file_manager, sizeof(s->default_file_manager), val);
      else {
        preserve_key(s, sec, trim_inplace(raw));   /* no known match -> preserve verbatim */
      }
    }
  }
  if (in_unknown) { preserve_append(s, "\n"); }
  fclose(fp);

  bool use_named_preset = has_pal_preset && strcmp(pal_preset_buf, "custom") != 0;
  if (use_named_preset) {
    safe_copy(s->palette_preset, sizeof(s->palette_preset), pal_preset_buf);
    mwm_cfg_sync_palette_hex_from_preset(s, pal_preset_buf);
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
      const MwmPalette *np = find_palette("astral-cyan");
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

  fprintf(fp, "[apps]\n");
  kv_quoted(fp, "terminal", s->default_terminal[0] ? s->default_terminal : "");
  kv_quoted(fp, "browser", s->default_browser[0] ? s->default_browser : "");
  kv_quoted(fp, "file_manager", s->default_file_manager[0] ? s->default_file_manager : "");
  preserve_key_section(s, "apps", fp);   /* known first, then unknown inside section */
  fprintf(fp, "\n");
  if (has_preserved_key_section(s, "default_apps")) {   /* alias section keeps its own unknown keys */
    fprintf(fp, "[default_apps]\n");
    preserve_key_section(s, "default_apps", fp);
    fprintf(fp, "\n");
  }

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

void mwm_cfg_rescan_wallpapers(void) {
  g_scanned_wp_done = true;
  g_scanned_wp_count = modernwm_scan_wallpapers(g_scanned_wallpapers, 32);
}

int mwm_cfg_scanned_wallpaper_count(void) {
  ensure_wallpapers_scanned();
  return g_scanned_wp_count;
}

const char *mwm_cfg_scanned_wallpaper_path(int idx) {
  ensure_wallpapers_scanned();
  if (idx < 0 || idx >= g_scanned_wp_count) return "";
  return g_scanned_wallpapers[idx];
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
  if (!cmd || !cmd[0]) return false;
  /* mwm_ipc_send_request rejects control bytes; fail closed on empty cmd. */
  for (const unsigned char *p = (const unsigned char *)cmd; *p; p++) {
    if (*p < 0x20u || *p == 0x7Fu) return false;
  }
  if (reply && reply_cap > 0) reply[0] = '\0';
  return mwm_ipc_send_request(cmd, reply, reply_cap) == MWM_OK;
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
          strcmp(base, "mnotify") == 0) {
        if (kill(pid, SIGUSR2) == 0) sent++;
      }
    }
    closedir(dir);
  }
  return sent;
}

/* ---------- Public Shared API (for mwm-config-wayland.c) ---------- */

void mwm_cfg_safe_copy(char *dst, size_t cap, const char *src) { safe_copy(dst, cap, src); }
char *mwm_cfg_trim_inplace(char *s) { return trim_inplace(s); }
int mwm_cfg_ci_eq(const char *a, const char *b) { return ci_eq(a, b); }
double mwm_cfg_clamp_d(double v, double lo, double hi) { return clamp_d(v, lo, hi); }
int mwm_cfg_clamp_i(int v, int lo, int hi) { return clamp_i(v, lo, hi); }
Rgb mwm_cfg_mix_rgb(Rgb a, Rgb b, double t) { return mix_rgb(a, b, t); }
void mwm_cfg_rule_init_empty(DecoRule *r) { rule_init_empty(r); }
void mwm_cfg_keybind_init_empty(CustomKeybind *kb) { keybind_init_empty(kb); }
const char *mwm_cfg_tristate_str(TriState t) { return tristate_str(t); }
const MwmPalette *mwm_cfg_find_palette(const char *id) { return find_palette(id); }
bool mwm_cfg_send_ipc_command(const char *cmd) { return send_ipc_command(cmd, NULL, 0); }
bool mwm_cfg_wallpaper_path_ipc_safe(const char *path) { return wallpaper_path_ipc_safe(path); }
int mwm_cfg_find_tab_index(const char *name) {
  if (!name || !name[0]) return 0;
  for (int i = 0; i < TAB_COUNT; i++) {
    if (ci_eq(name, TABS[i]) || ci_eq(name, TAB_LABELS[i])) return i;
  }
  if (ci_eq(name, "borders") || ci_eq(name, "fx")) return 1;
  if (ci_eq(name, "palette") || ci_eq(name, "theme")) return 3;
  if (ci_eq(name, "bar")) return 4;
  if (ci_eq(name, "keys") || ci_eq(name, "binds")) return 5;
  if (ci_eq(name, "display") || ci_eq(name, "gpu")) return 6;
  if (ci_eq(name, "lock") || ci_eq(name, "idle") || ci_eq(name, "lockscreen") ||
      ci_eq(name, "lock_screen") || ci_eq(name, "mlock")) return 7;
  return 0;
}

/* returns true if name maps to a known tab (including aliases) */
bool mwm_cfg_tab_name_valid(const char *name) {
  if (!name || !name[0]) return false;
  for (int i = 0; i < TAB_COUNT; i++)
    if (ci_eq(name, TABS[i]) || ci_eq(name, TAB_LABELS[i])) return true;
  if (ci_eq(name, "borders") || ci_eq(name, "fx")) return true;
  if (ci_eq(name, "palette") || ci_eq(name, "theme")) return true;
  if (ci_eq(name, "bar")) return true;
  if (ci_eq(name, "keys") || ci_eq(name, "binds")) return true;
  if (ci_eq(name, "display") || ci_eq(name, "gpu")) return true;
  if (ci_eq(name, "lock") || ci_eq(name, "idle") || ci_eq(name, "lockscreen") ||
      ci_eq(name, "lock_screen") || ci_eq(name, "mlock")) return true;
  return false;
}

bool mwm_cfg_load_config(ModernwmConfigState *s, const char *config_path) {
  safe_copy(g_config_path, sizeof(g_config_path), config_path);
  return load_config(s);
}

void mwm_cfg_write_full_config(FILE *fp, const ModernwmConfigState *s) {
  write_full_config(fp, s);
}

bool mwm_cfg_save_and_reload(const ModernwmConfigState *s, const char *config_dir,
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

size_t mwm_cfg_utf8_decode_cp(const char *s, uint32_t *out_cp) {
  return utf8_decode_cp(s, out_cp);
}

int mwm_cfg_utf8_char_count(const char *s) {
  return utf8_char_count(s);
}

int mwm_cfg_handle_wallpaper_cli(int argc, char **argv) {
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
      mwm_cfg_free_config(&state);
      return 0;
    }
    /* JSON-escape path / mode / color */
    char ep[2 * 512 + 1], em[2 * 64 + 1], ec[2 * 32 + 1];
    escape_quoted(state.wallpaper_path, ep, sizeof(ep));
    escape_quoted(state.wallpaper_mode, em, sizeof(em));
    escape_quoted(state.wallpaper_color, ec, sizeof(ec));
    printf("{\"path\":\"%s\",\"mode\":\"%s\",\"color\":\"%s\"}\n", ep, em, ec);
    mwm_cfg_free_config(&state);
    return 0;
  }

  if (strcmp(flag, "--list-wallpapers") == 0) {
    int n = mwm_cfg_scanned_wallpaper_count();
    if (n == 0) {
      printf("No wallpapers found in ~/Pictures/Wallpapers, ~/Pictures, or /usr/share/backgrounds.\n");
    } else {
      for (int i = 0; i < n; i++) printf("%s\n", mwm_cfg_scanned_wallpaper_path(i));
    }
    mwm_cfg_free_config(&state);
    return 0;
  }

  if (strcmp(flag, "--set-wallpaper") == 0) {
    if (argc < 2) {
      fprintf(stderr, "Usage: mwm-config-cli --set-wallpaper <path|none> [fill|fit|stretch|center|tile|solid]\n");
      mwm_cfg_free_config(&state);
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
      mwm_cfg_free_config(&state);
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
    mwm_cfg_free_config(&state);
    return 0;
  }

  if (strcmp(flag, "--wallpaper-mode") == 0) {
    if (argc < 2) {
      fprintf(stderr, "Usage: mwm-config-cli --wallpaper-mode <fill|fit|stretch|center|tile|solid>\n");
      mwm_cfg_free_config(&state);
      return 1;
    }
    safe_copy(state.wallpaper_mode, sizeof(state.wallpaper_mode),
              modernwm_wallpaper_mode_str(modernwm_parse_wallpaper_mode(argv[1])));
    char err[256] = "";
    if (!save_config_atomic_file(&state, g_config_dir, g_config_path, err, sizeof(err))) {
      fprintf(stderr, "Failed writing %s: %s\n", g_config_path, err);
      mwm_cfg_free_config(&state);
      return 1;
    }

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "set_wallpaper_mode %s", state.wallpaper_mode);
    bool live = send_ipc_command(cmd, NULL, 0);
    if (!live) (void)signal_compositor_usr2();
    printf("Wallpaper mode set: %s%s\n", state.wallpaper_mode, live ? " [applied live]" : " [saved]");
    mwm_cfg_free_config(&state);
    return 0;
  }

  if (strcmp(flag, "--wallpaper-color") == 0) {
    if (argc < 2) {
      fprintf(stderr, "Usage: mwm-config-cli --wallpaper-color <#RRGGBB|none>\n");
      mwm_cfg_free_config(&state);
      return 1;
    }
    mwm_cfg_normalize_hex_opt(argv[1], state.wallpaper_color, sizeof(state.wallpaper_color), true);
    char err[256] = "";
    if (!save_config_atomic_file(&state, g_config_dir, g_config_path, err, sizeof(err))) {
      fprintf(stderr, "Failed writing %s: %s\n", g_config_path, err);
      mwm_cfg_free_config(&state);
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
    mwm_cfg_free_config(&state);
    return 0;
  }

  mwm_cfg_free_config(&state);
  return rc;
}

/* ---- shared const tables (single definition; declared extern in header) ---- */
const MwmPalette PALETTES[] = {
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
