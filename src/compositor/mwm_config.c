#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE
#endif

#include "mwm_internal.h"

static void init_workspaces(struct modernwm_server *server) {
  if (!server) return;
  if (server->workspace_count < 1) server->workspace_count = 5;
  if (server->workspace_count > MODERNWM_MAX_WORKSPACES) {
    server->workspace_count = MODERNWM_MAX_WORKSPACES;
  }
  for (int i = 0; i < server->workspace_count; i++) {
    server->workspaces[i].index = i;
    snprintf(server->workspaces[i].id, sizeof(server->workspaces[i].id), "ws%d", i + 1);
    snprintf(server->workspaces[i].name, sizeof(server->workspaces[i].name), "%d", i + 1);
  }
  if (server->active_workspace_idx < 0 ||
      server->active_workspace_idx >= server->workspace_count) {
    server->active_workspace_idx = 0;
  }
  struct modernwm_window *p;
  wl_list_for_each(p, &server->windows, link) {
    if (p->workspace_idx < 0 || p->workspace_idx >= server->workspace_count) {
      p->workspace_idx = 0;
    }
  }
}

void set_wallpaper_config(struct modernwm_server *server,
                                 const char *path,
                                 ModernwmWallpaperMode mode,
                                 bool set_mode,
                                 uint32_t color,
                                 bool set_color) {
  if (!server) return;
  if (path != NULL) {
    char expanded[512];
    if (path[0] == '\0' || strcasecmp(path, "none") == 0 || strcasecmp(path, "clear") == 0) {
      expanded[0] = '\0';
    } else {
      modernwm_expand_user_path(path, expanded, sizeof(expanded));
    }
    if (strcmp(server->wallpaper_path, expanded) != 0) {
      modernwm_safe_copy(server->wallpaper_path, sizeof(server->wallpaper_path), expanded);
      server->wallpaper_loaded_path[0] = '\0';
    }
  }
  if (set_mode) {
    server->wallpaper_mode = mode;
  }
  if (set_color) {
    server->wallpaper_color = color;
  }
  server->wallpaper_dirty = true;
  server->win_fx_dirty = true;
  if (server->backdrop_rect) {
    uint32_t bg_c = server->wallpaper_color ? server->wallpaper_color : server->pal_void;
    float vc[4] = {
        ((bg_c >> 16) & 0xFF) / 255.0f,
        ((bg_c >> 8) & 0xFF) / 255.0f,
        (bg_c & 0xFF) / 255.0f,
        1.0f,
    };
    wlr_scene_rect_set_color(server->backdrop_rect, vc);
  }
  wake_compositor_loop(server);
}

static void parse_trimmed_quoted(const char *raw, char *out, size_t out_sz) {
  if (!raw || out_sz == 0) return;
  while (*raw == ' ' || *raw == '\t') raw++;
  size_t len = strlen(raw);
  while (len > 0 && (raw[len - 1] == '\n' || raw[len - 1] == '\r' ||
                     raw[len - 1] == ' ' || raw[len - 1] == '\t')) {
    len--;
  }
  if (len >= 2 && raw[0] == '"' && raw[len - 1] == '"') {
    raw++;
    len -= 2;
  }
  if (len >= out_sz) len = out_sz - 1;
  memcpy(out, raw, len);
  out[len] = '\0';
}

static bool parse_bool_val(const char *raw) {
  char buf[32];
  parse_trimmed_quoted(raw ? raw : "", buf, sizeof(buf));
  return strcasecmp(buf, "true") == 0 || strcmp(buf, "1") == 0 ||
         strcasecmp(buf, "yes") == 0 || strcasecmp(buf, "on") == 0;
}


bool parse_hex_argb(const char *raw, uint32_t *out_col) {
  if (!raw || !out_col) return false;
  while (*raw == ' ' || *raw == '\t') raw++;
  if (*raw == '#') raw++;
  int n = 0;
  while (isxdigit((unsigned char)raw[n])) n++;
  /* No trailing non-whitespace allowed. */
  const char *rest = raw + n;
  while (*rest == ' ' || *rest == '\t' || *rest == '\n' || *rest == '\r') rest++;
  if (*rest != '\0') return false;
  if (n == 6) {
    char hex[7];
    memcpy(hex, raw, 6);
    hex[6] = '\0';
    uint32_t rgb = (uint32_t)strtoul(hex, NULL, 16);
    *out_col = 0xFF000000u | (rgb & 0x00FFFFFFu);
    return true;
  }
  if (n == 8) {
    /* Explicit 8-digit ARGB. */
    char hex[9];
    memcpy(hex, raw, 8);
    hex[8] = '\0';
    *out_col = (uint32_t)strtoul(hex, NULL, 16);
    return true;
  }
  return false;
}

static enum modernwm_border_style parse_border_style_str(const char *raw) {
  char buf[40];
  parse_trimmed_quoted(raw ? raw : "", buf, sizeof(buf));
  if (strcasecmp(buf, "dual-split") == 0 || strcasecmp(buf, "dual_split") == 0 ||
      strcasecmp(buf, "split") == 0) {
    return MODERNWM_BORDER_DUAL_SPLIT;
  }
  if (strcasecmp(buf, "solid") == 0) {
    return MODERNWM_BORDER_SOLID;
  }
  if (strcasecmp(buf, "bevel") == 0) {
    return MODERNWM_BORDER_BEVEL;
  }
  if (strcasecmp(buf, "chromatic-ring") == 0 || strcasecmp(buf, "chromatic_ring") == 0 ||
      strcasecmp(buf, "rainbow") == 0 || strcasecmp(buf, "chromatic") == 0) {
    return MODERNWM_BORDER_CHROMATIC_RING;
  }
  if (strcasecmp(buf, "chromatic-gradient") == 0 || strcasecmp(buf, "chromatic_gradient") == 0 ||
      strcasecmp(buf, "prism") == 0) {
    return MODERNWM_BORDER_CHROMATIC_GRADIENT;
  }
  if (strcasecmp(buf, "neon-glow") == 0 || strcasecmp(buf, "neon_glow") == 0 ||
      strcasecmp(buf, "glow") == 0 || strcasecmp(buf, "neon") == 0) {
    return MODERNWM_BORDER_NEON_GLOW;
  }
  if (strcasecmp(buf, "double-frame") == 0 || strcasecmp(buf, "double_frame") == 0 ||
      strcasecmp(buf, "double") == 0) {
    return MODERNWM_BORDER_DOUBLE_FRAME;
  }
  return MODERNWM_BORDER_DUAL_DIAGONAL;
}

const char *border_style_str(enum modernwm_border_style style) {
  switch (style) {
    case MODERNWM_BORDER_DUAL_SPLIT:
      return "dual-split";
    case MODERNWM_BORDER_SOLID:
      return "solid";
    case MODERNWM_BORDER_BEVEL:
      return "bevel";
    case MODERNWM_BORDER_CHROMATIC_RING:
      return "chromatic-ring";
    case MODERNWM_BORDER_CHROMATIC_GRADIENT:
      return "chromatic-gradient";
    case MODERNWM_BORDER_NEON_GLOW:
      return "neon-glow";
    case MODERNWM_BORDER_DOUBLE_FRAME:
      return "double-frame";
    case MODERNWM_BORDER_DUAL_DIAGONAL:
    default:
      return "dual-diagonal";
  }
}

enum modernwm_tiling_layout parse_tiling_layout_str(const char *raw) {
  char buf[40];
  parse_trimmed_quoted(raw ? raw : "", buf, sizeof(buf));
  if (strcasecmp(buf, "fibonacci") == 0 || strcasecmp(buf, "spiral") == 0 ||
      strcasecmp(buf, "fib") == 0) {
    return MODERNWM_LAYOUT_FIBONACCI;
  }
  if (strcasecmp(buf, "centered-master") == 0 || strcasecmp(buf, "centered_master") == 0 ||
      strcasecmp(buf, "center-master") == 0 || strcasecmp(buf, "cmaster") == 0) {
    return MODERNWM_LAYOUT_CENTERED_MASTER;
  }
  if (strcasecmp(buf, "master") == 0) {
    return MODERNWM_LAYOUT_MASTER;
  }
  if (strcasecmp(buf, "columns") == 0 || strcasecmp(buf, "cols") == 0 ||
      strcasecmp(buf, "grid") == 0) {
    return MODERNWM_LAYOUT_COLUMNS;
  }
  if (strcasecmp(buf, "monocle") == 0) {
    return MODERNWM_LAYOUT_MONOCLE;
  }
  if (strcasecmp(buf, "float") == 0 || strcasecmp(buf, "floating") == 0) {
    return MODERNWM_LAYOUT_FLOAT;
  }
  return MODERNWM_LAYOUT_DWINDLE;
}

const char *tiling_layout_str(enum modernwm_tiling_layout layout) {
  switch (layout) {
    case MODERNWM_LAYOUT_FIBONACCI:
      return "fibonacci";
    case MODERNWM_LAYOUT_MASTER:
      return "master";
    case MODERNWM_LAYOUT_CENTERED_MASTER:
      return "centered-master";
    case MODERNWM_LAYOUT_COLUMNS:
      return "columns";
    case MODERNWM_LAYOUT_MONOCLE:
      return "monocle";
    case MODERNWM_LAYOUT_FLOAT:
      return "float";
    case MODERNWM_LAYOUT_DWINDLE:
    default:
      return "dwindle";
  }
}

static bool parse_optional_hex_argb(const char *raw, uint32_t *out_col) {
  if (!out_col) return false;
  char buf[32];
  parse_trimmed_quoted(raw ? raw : "", buf, sizeof(buf));
  if (!buf[0] || strcasecmp(buf, "inherit") == 0 || strcasecmp(buf, "auto") == 0 ||
      strcasecmp(buf, "none") == 0 || strcasecmp(buf, "default") == 0) {
    *out_col = 0;
    return true;
  }
  return parse_hex_argb(buf, out_col);
}

static void apply_palette_preset(struct modernwm_server *server, const char *name) {
  if (name && strcasecmp(name, "custom") == 0) {
    return;
  }
  if (name && (ci_contains(name, "amber") || ci_contains(name, "phosphor"))) {
    server->pal_void = 0xFF1F1D1Bu;
    server->pal_surface = 0xFF282522u;
    server->pal_panel = 0xFF312D29u;
    server->pal_border = 0xFF4B443Du;
    server->pal_accent = 0xFFE59A24u;
    server->pal_secondary = 0xFF38BDF8u;
    server->pal_text = 0xFFF5EFE6u;
    server->pal_muted = 0xFFAFA18Du;
  } else if (name && (ci_contains(name, "emerald") || ci_contains(name, "jade") || ci_contains(name, "pc98"))) {
    server->pal_void = 0xFF1A211Eu;
    server->pal_surface = 0xFF222B27u;
    server->pal_panel = 0xFF2B3631u;
    server->pal_border = 0xFF3E5249u;
    server->pal_accent = 0xFF34D399u;
    server->pal_secondary = 0xFFFBBF24u;
    server->pal_text = 0xFFE8F4EDu;
    server->pal_muted = 0xFF8BB29Eu;
  } else if (name && (ci_contains(name, "crimson") || ci_contains(name, "solaris"))) {
    server->pal_void = 0xFF211B24u;
    server->pal_surface = 0xFF2A232Eu;
    server->pal_panel = 0xFF332B38u;
    server->pal_border = 0xFF4F4059u;
    server->pal_accent = 0xFFFB7185u;
    server->pal_secondary = 0xFFFBBF24u;
    server->pal_text = 0xFFF8EDF1u;
    server->pal_muted = 0xFFB291A6u;
  } else if (name && (ci_contains(name, "nordic") || ci_contains(name, "mono"))) {
    server->pal_void = 0xFF1E222Au;
    server->pal_surface = 0xFF262B35u;
    server->pal_panel = 0xFF2F3542u;
    server->pal_border = 0xFF464F63u;
    server->pal_accent = 0xFF60A5FAu;
    server->pal_secondary = 0xFFCBD5E1u;
    server->pal_text = 0xFFF1F5F9u;
    server->pal_muted = 0xFF94A3B8u;
  } else {
    /* Astral Cyan (Dark Ash) default */
    server->pal_void = 0xFF1C2027u;
    server->pal_surface = 0xFF242933u;
    server->pal_panel = 0xFF2C323Eu;
    server->pal_border = 0xFF414A5Cu;
    server->pal_accent = 0xFF22D3EEu;
    server->pal_secondary = 0xFFA78BFAu;
    server->pal_text = 0xFFE8EDF5u;
    server->pal_muted = 0xFF96A3B8u;
  }
}

static bool parse_keybind_spec(const char *raw, struct modernwm_keybind_spec *out) {
  if (!raw || !out) return false;
  char buf[128];
  parse_trimmed_quoted(raw, buf, sizeof(buf));
  if (!buf[0]) return false;

  char orig[128];
  snprintf(orig, sizeof(orig), "%s", buf);

  uint32_t mods = 0;
  xkb_keysym_t sym = XKB_KEY_NoSymbol;
  bool has_key = false;
  char *p = buf;
  while (*p) {
    char *plus = strchr(p, '+');
    if (plus) *plus = '\0';

    while (*p == ' ' || *p == '\t') p++;
    size_t tlen = strlen(p);
    while (tlen > 0 && (p[tlen - 1] == ' ' || p[tlen - 1] == '\t')) p[--tlen] = '\0';
    if (tlen == 0) {
      wlr_log(WLR_ERROR, "keybinds: ignoring malformed keybind '%s'", orig);
      return false;
    }

    if (strcasecmp(p, "Alt") == 0 || strcasecmp(p, "Mod1") == 0 ||
        strcasecmp(p, "Alt_L") == 0 || strcasecmp(p, "Alt_R") == 0 ||
        strcasecmp(p, "Option") == 0) {
      mods |= WLR_MODIFIER_ALT;
    } else if (strcasecmp(p, "Ctrl") == 0 || strcasecmp(p, "Control") == 0 ||
               strcasecmp(p, "Ctrl_L") == 0 || strcasecmp(p, "Ctrl_R") == 0 ||
               strcasecmp(p, "Control_L") == 0 || strcasecmp(p, "Control_R") == 0) {
      mods |= WLR_MODIFIER_CTRL;
    } else if (strcasecmp(p, "Shift") == 0 ||
               strcasecmp(p, "Shift_L") == 0 || strcasecmp(p, "Shift_R") == 0) {
      mods |= WLR_MODIFIER_SHIFT;
    } else if (strcasecmp(p, "Super") == 0 || strcasecmp(p, "Mod4") == 0 ||
               strcasecmp(p, "Logo") == 0 || strcasecmp(p, "Win") == 0 ||
               strcasecmp(p, "Windows") == 0 || strcasecmp(p, "Meta") == 0 ||
               strcasecmp(p, "Cmd") == 0 || strcasecmp(p, "Command") == 0 ||
               strcasecmp(p, "Super_L") == 0 || strcasecmp(p, "Super_R") == 0 ||
               strcasecmp(p, "Meta_L") == 0 || strcasecmp(p, "Meta_R") == 0) {
      mods |= WLR_MODIFIER_LOGO;
    } else {
      xkb_keysym_t s = XKB_KEY_NoSymbol;
      if (strcasecmp(p, "Return") == 0 || strcasecmp(p, "Enter") == 0) {
        s = XKB_KEY_Return;
      } else if (strcasecmp(p, "Space") == 0) {
        s = XKB_KEY_space;
      } else if (strcasecmp(p, "Escape") == 0 || strcasecmp(p, "Esc") == 0) {
        s = XKB_KEY_Escape;
      } else if (strcasecmp(p, "BackSpace") == 0) {
        s = XKB_KEY_BackSpace;
      } else if (strcasecmp(p, "Tab") == 0) {
        s = XKB_KEY_Tab;
      } else if (strcasecmp(p, "Delete") == 0 || strcasecmp(p, "Del") == 0) {
        s = XKB_KEY_Delete;
      } else if (strcasecmp(p, "Print") == 0 || strcasecmp(p, "PrintScreen") == 0) {
        s = XKB_KEY_Print;
      } else {
        s = xkb_keysym_from_name(p, XKB_KEYSYM_CASE_INSENSITIVE);
        if (s != XKB_KEY_NoSymbol) {
          s = xkb_keysym_to_lower(s);
        }
      }
      if (s == XKB_KEY_NoSymbol || has_key) {
        wlr_log(WLR_ERROR, "keybinds: ignoring invalid keybind '%s' (bad token '%s')", orig, p);
        return false;
      }
      sym = s;
      has_key = true;
    }

    if (!plus) break;
    p = plus + 1;
    if (!*p) {
      wlr_log(WLR_ERROR, "keybinds: ignoring trailing '+' in keybind '%s'", orig);
      return false;
    }
  }
  if (!has_key || sym == XKB_KEY_NoSymbol) return false;
  if (!mwm_keybind_is_safe_global(mods, (uint32_t)sym)) {
    wlr_log(WLR_ERROR,
            "keybinds: ignoring unsafe unmodified typing keybind '%s' (requires Alt/Ctrl/Super)",
            orig);
    return false;
  }
  out->mods = mods;
  out->sym = sym;
  out->valid = true;
  return true;
}

static bool parse_custom_bind_value(const char *val_raw, char *out_combo, size_t combo_sz,
                                    char *out_cmd, size_t cmd_sz) {
  if (!val_raw || !out_combo || !out_cmd || combo_sz == 0 || cmd_sz == 0) return false;
  out_combo[0] = '\0';
  out_cmd[0] = '\0';

  char buf[384];
  parse_trimmed_quoted(val_raw, buf, sizeof(buf));
  if (!buf[0]) return false;

  /* Unescape \" inside quoted bind string */
  char unesc[384];
  size_t ui = 0;
  for (size_t i = 0; buf[i] != '\0' && ui + 1 < sizeof(unesc); i++) {
    if (buf[i] == '\\' && (buf[i + 1] == '"' || buf[i + 1] == '\\')) {
      unesc[ui++] = buf[++i];
    } else {
      unesc[ui++] = buf[i];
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

  const char *c_start = unesc;
  const char *c_end = sep;
  while (c_start < c_end && (*c_start == ' ' || *c_start == '\t')) c_start++;
  while (c_end > c_start && (c_end[-1] == ' ' || c_end[-1] == '\t')) c_end--;
  size_t clen = (size_t)(c_end - c_start);
  if (clen == 0) return false;
  if (clen >= combo_sz) clen = combo_sz - 1;
  memcpy(out_combo, c_start, clen);
  out_combo[clen] = '\0';

  const char *x_start = sep + sep_len;
  while (*x_start == ' ' || *x_start == '\t') x_start++;
  size_t xlen = strlen(x_start);
  while (xlen > 0 && (x_start[xlen - 1] == ' ' || x_start[xlen - 1] == '\t')) xlen--;
  if (xlen == 0) return false;
  if (xlen >= cmd_sz) xlen = cmd_sz - 1;
  memcpy(out_cmd, x_start, xlen);
  out_cmd[xlen] = '\0';
  return true;
}

bool matches_keybind_spec(uint32_t mods, xkb_keysym_t sym,
                                 const struct modernwm_keybind_spec *spec) {
  if (!spec || !spec->valid) return false;
  if (!mwm_keybind_is_safe_global(spec->mods, (uint32_t)spec->sym)) return false;
  uint32_t relevant = WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL |
                      WLR_MODIFIER_SHIFT | WLR_MODIFIER_LOGO;
  if ((mods & relevant) != spec->mods) return false;
  xkb_keysym_t lsym = xkb_keysym_to_lower(sym);
  if (spec->sym == XKB_KEY_Return && sym == XKB_KEY_KP_Enter) return true;
  return lsym == xkb_keysym_to_lower(spec->sym);
}

void free_lcms_icc_profile(struct modernwm_server *server) {
  if (!server) return;
#ifdef MODERNWM_HAS_LCMS2
  if (server->lcms_transform) {
    cmsDeleteTransform(server->lcms_transform);
    server->lcms_transform = NULL;
  }
  if (server->lcms_display_profile) {
    cmsCloseProfile(server->lcms_display_profile);
    server->lcms_display_profile = NULL;
  }
  if (server->lcms_srgb_profile) {
    cmsCloseProfile(server->lcms_srgb_profile);
    server->lcms_srgb_profile = NULL;
  }
#endif
  server->icc_profile_name[0] = '\0';
}

static void reload_lcms_icc_profile(struct modernwm_server *server) {
  if (!server) return;
  free_lcms_icc_profile(server);

  const char *raw_path = server->icc_profile_path;
  if (!raw_path || !raw_path[0]) {
    for (int i = 0; i < server->output_config_count; i++) {
      if (server->output_configs[i].icc_profile[0]) {
        raw_path = server->output_configs[i].icc_profile;
        break;
      }
    }
  }
  if (!raw_path || !raw_path[0]) return;

  char resolved[1024];
  if (raw_path[0] == '~' && (raw_path[1] == '/' || raw_path[1] == '\0')) {
    const char *home = getenv("HOME");
    if (home && home[0]) {
      snprintf(resolved, sizeof(resolved), "%.480s%.510s", home, raw_path + 1);
    } else {
      snprintf(resolved, sizeof(resolved), "%.511s", raw_path);
    }
  } else {
    snprintf(resolved, sizeof(resolved), "%.511s", raw_path);
  }

#ifdef MODERNWM_HAS_LCMS2
  cmsHPROFILE disp = cmsOpenProfileFromFile(resolved, "r");
  if (!disp) {
    wlr_log(WLR_ERROR, "lcms2: failed to open ICC profile '%s'", resolved);
    return;
  }
  cmsHPROFILE srgb = cmsCreate_sRGBProfile();
  if (!srgb) {
    cmsCloseProfile(disp);
    return;
  }
  cmsHTRANSFORM xform = cmsCreateTransform(srgb, TYPE_BGRA_8, disp, TYPE_BGRA_8,
                                           INTENT_PERCEPTUAL, 0);
  if (!xform) {
    wlr_log(WLR_ERROR, "lcms2: failed to create sRGB -> '%s' BGRA8 transform", resolved);
    cmsCloseProfile(srgb);
    cmsCloseProfile(disp);
    return;
  }
  server->lcms_srgb_profile = srgb;
  server->lcms_display_profile = disp;
  server->lcms_transform = xform;

  char desc[128] = "";
  if (cmsGetProfileInfoASCII(disp, cmsInfoDescription, "en", "US",
                             desc, sizeof(desc)) > 0 && desc[0]) {
    snprintf(server->icc_profile_name, sizeof(server->icc_profile_name), "%.127s", desc);
  } else {
    const char *slash = strrchr(resolved, '/');
    snprintf(server->icc_profile_name, sizeof(server->icc_profile_name), "%.127s",
             slash ? slash + 1 : resolved);
  }
  wlr_log(WLR_INFO, "lcms2: loaded ICC profile '%s' (%s)",
          server->icc_profile_name, resolved);
#else
  wlr_log(WLR_INFO, "ICC profile '%s' configured (build without lcms2-devel; passthrough)",
          resolved);
#endif
}

void free_deco_rules(struct modernwm_server *server) {
  if (!server) return;
  for (int i = 0; i < server->deco_rule_count; i++) {
    struct modernwm_window_rule *r = &server->deco_rules[i];
    for (int j = 0; j < MODERNWM_MAX_RULE_TOKENS; j++) {
      if (r->regex_valid[j]) {
        regfree(&r->regex_patterns[j]);
        r->regex_valid[j] = false;
      }
    }
    r->regex_count = 0;
  }
  server->deco_rule_count = 0;
  /* Rule set is about to be replaced (or torn down): invalidate every
   * window's rule-match memo so the next resolve recomputes (audit F6). */
  server->deco_rules_gen++;
}

static void compile_window_rule_regexes(struct modernwm_window_rule *r) {
  if (!r || !r->match[0]) return;
  r->regex_count = 0;
  char buf[128];
  snprintf(buf, sizeof(buf), "%s", r->match);
  char *tok = buf;
  while (tok && *tok && r->regex_count < MODERNWM_MAX_RULE_TOKENS) {
    char *comma = strchr(tok, ',');
    if (comma) *comma = '\0';
    while (*tok == ' ' || *tok == '\t') tok++;
    size_t len = strlen(tok);
    while (len > 0 && (tok[len - 1] == ' ' || tok[len - 1] == '\t')) {
      tok[--len] = '\0';
    }
    if (len > 0) {
      int idx = r->regex_count++;
      snprintf(r->regex_literals[idx], sizeof(r->regex_literals[idx]), "%.63s", tok);
      if (strcmp(tok, "*") == 0) {
        r->regex_valid[idx] = false;
      } else {
        const char *pat = tok;
        char scratch[128];
        bool force_regex = false;
        if (strncasecmp(tok, "regex:", 6) == 0) {
          pat = tok + 6;
          force_regex = true;
        } else if (tok[0] == '~' && tok[1] != '\0') {
          pat = tok + 1;
          force_regex = true;
        } else if (tok[0] == '/' && len >= 3) {
          if (tok[len - 1] == '/') {
            snprintf(scratch, sizeof(scratch), "%.*s", (int)(len - 2), tok + 1);
            pat = scratch;
            force_regex = true;
          } else if (len >= 4 && tok[len - 2] == '/' && tok[len - 1] == 'i') {
            snprintf(scratch, sizeof(scratch), "%.*s", (int)(len - 3), tok + 1);
            pat = scratch;
            force_regex = true;
          }
        } else {
          for (size_t k = 0; tok[k]; k++) {
            if (tok[k] == '^' || tok[k] == '$' || tok[k] == '[' ||
                tok[k] == '(' || tok[k] == '|' || tok[k] == '+' ||
                tok[k] == '?' || tok[k] == '*' || tok[k] == '\\' ||
                (tok[k] == '.' && tok[k + 1] == '*')) {
              force_regex = true;
              break;
            }
          }
        }
        if (force_regex && pat[0] != '\0') {
          int rc = regcomp(&r->regex_patterns[idx], pat,
                           REG_EXTENDED | REG_ICASE | REG_NOSUB);
          if (rc == 0) {
            r->regex_valid[idx] = true;
          } else {
            char errbuf[128];
            regerror(rc, &r->regex_patterns[idx], errbuf, sizeof(errbuf));
            wlr_log(WLR_ERROR, "regex: invalid rule pattern '%s': %s", pat, errbuf);
            r->regex_valid[idx] = false;
          }
        }
      }
    }
    tok = comma ? (comma + 1) : NULL;
  }
}

static void init_default_deco_tiling_keybinds(struct modernwm_server *server) {
  free_deco_rules(server);
  server->deco_rounding = 10;
  server->deco_blur = true;
  server->deco_blur_size = 10;
  server->deco_blur_passes = 2;
  server->deco_border_size = 2;
  server->deco_border_style = MODERNWM_BORDER_CHROMATIC_RING;
  server->deco_border_angle = 45;
  server->deco_border_color_a = 0;
  server->deco_border_color_b = 0;
  server->deco_border_inactive_color = 0;
  server->deco_active_opacity = 0.96;
  server->deco_dim_inactive = true;
  server->deco_shadow = true;
  memset(server->deco_rules, 0, sizeof(server->deco_rules));

  server->autotile_enabled = true;
  server->tiling_layout = MODERNWM_LAYOUT_DWINDLE;
  server->gaps_in = 8;
  server->gaps_out = 14;
  server->master_ratio = 0.56;
  server->spiral_ratio = 0.618;
  server->smart_gaps = false;
  server->monocle_fullscreen = false;

  apply_palette_preset(server, "astral-cyan");

  parse_keybind_spec("Alt+Return", &server->kb_terminal);
  parse_keybind_spec("Alt+w", &server->kb_browser);
  parse_keybind_spec("Alt+e", &server->kb_file_manager);
  parse_keybind_spec("Alt+d", &server->kb_launcher);
  parse_keybind_spec("Alt+m", &server->kb_system_menu);
  parse_keybind_spec("Alt+t", &server->kb_config_tui);
  parse_keybind_spec("Alt+k", &server->kb_kill_active);
  parse_keybind_spec("Alt+g", &server->kb_cycle_layout);
  parse_keybind_spec("Alt+v", &server->kb_toggle_floating);
  parse_keybind_spec("Alt+f", &server->kb_fullscreen);
  parse_keybind_spec("Super+l", &server->kb_lock_screen);
  parse_keybind_spec("Alt+Shift+s", &server->kb_toggle_sandbox);
  parse_keybind_spec("Alt+r", &server->kb_reload);
  parse_keybind_spec("Alt+Shift+Escape", &server->kb_exit);
  server->custom_bind_count = 0;
  memset(server->custom_binds, 0, sizeof(server->custom_binds));
}

void ensure_user_config_and_load(struct modernwm_server *server, bool is_reload) {
  modernwm_migrate_legacy_config_if_needed();

  char cfg_dir[512];
  modernwm_get_config_dir(cfg_dir, sizeof(cfg_dir));
  modernwm_mkdir_p(cfg_dir);

  char prev_wp_path[512];
  modernwm_safe_copy(prev_wp_path, sizeof(prev_wp_path), server->wallpaper_path);

  /* Defaults before parsing modernwm.config */
  server->idle_lock_timeout_sec = 600;
  server->idle_respect_inhibitors = true;
  server->idle_lock_on_lid_close = true;
  snprintf(server->lock_command, sizeof(server->lock_command), "mlock");
  snprintf(server->polkit_agent_cmd, sizeof(server->polkit_agent_cmd), "auto");
  snprintf(server->secret_service_cmd, sizeof(server->secret_service_cmd), "auto");
  server->keyring_lock_with_mlock = true;
  if (access("/usr/share/modernwm/wallpapers/alpine-dusk.png", R_OK) == 0) {
    modernwm_safe_copy(server->wallpaper_path, sizeof(server->wallpaper_path),
                     "/usr/share/modernwm/wallpapers/alpine-dusk.png");
  } else {
    server->wallpaper_path[0] = '\0';
  }
  server->wallpaper_mode = MODERNWM_WALLPAPER_FILL;
  server->wallpaper_color = 0;
  server->workspace_count = 5;
  snprintf(server->system_menu_cmd, sizeof(server->system_menu_cmd), "mmenu");
  server->status_bar_enabled = true;
  server->status_bar_floating = true;
  server->status_bar_bottom = false;
  server->status_bar_show_workspaces = true;
  server->status_bar_show_clock = true;
  server->status_bar_show_layout = false;
  server->status_bar_show_cfg = false;
  server->status_bar_show_cpu_mem = false;
  server->status_bar_show_gpu = false;
  server->status_bar_show_battery = false;
  server->status_bar_show_network = false;
  server->status_bar_show_bluetooth = false;
  server->status_bar_show_volume = false;
  server->status_bar_show_media = true;
  if (!server->renderer_backend[0]) {
    snprintf(server->renderer_backend, sizeof(server->renderer_backend), "auto");
  }
  server->icc_profile_path[0] = '\0';
  server->output_config_count = 0;
  memset(server->output_configs, 0, sizeof(server->output_configs));
  init_default_deco_tiling_keybinds(server);

  server->default_terminal[0] = '\0';
  server->default_browser[0] = '\0';
  server->default_file_manager[0] = '\0';

  MwmSandboxMode cfg_ws_sandbox[MODERNWM_MAX_WORKSPACES];
  bool cfg_ws_sandbox_bad[MODERNWM_MAX_WORKSPACES];
  for (int i = 0; i < MODERNWM_MAX_WORKSPACES; i++) {
    cfg_ws_sandbox[i] = MWM_SANDBOX_OFF;
    cfg_ws_sandbox_bad[i] = false;
  }
  bool cfg_sb_net = false;
  bool cfg_sb_gpu = false;
  bool cfg_sb_audio = false;
  MwmSandboxClipboard cfg_sb_clip = MWM_CLIP_ISOLATED;
  bool cfg_has_sandbox = false;

  char cfg_file[560];
  modernwm_get_config_path(cfg_file, sizeof(cfg_file));

  FILE *fp = fopen(cfg_file, "r");
  if (!fp) {
    static const char k_default_cfg[] =
        "# ~/.config/modernwm/modernwm.config\n"
        "[wallpaper]\n"
        "# Built-in wallpaper setter: path to PNG/JPG/WEBP/BMP image, or blank for themed gradient\n"
        "path = \"/usr/share/modernwm/wallpapers/alpine-dusk.png\"\n"
        "# Scaling mode: fill | fit | stretch | center | tile | solid\n"
        "mode = \"fill\"\n"
        "# Optional solid/letterbox hex color (blank inherits palette void_bg)\n"
        "color = \"\"\n\n"
        "[workspaces]\n"
        "count = 5\n\n"
        "[renderer]\n"
        "# Backend: auto | gles2 | vulkan | pixman\n"
        "backend = \"auto\"\n"
        "# icc_profile = \"~/.local/share/icc/display.icc\"\n\n"
        "[decoration]\n"
        "rounding = 10\n"
        "blur = true\n"
        "blur_size = 10\n"
        "blur_passes = 2\n"
        "border_size = 2\n"
        "border_style = \"chromatic-ring\"\n"
        "border_color_a = \"\"\n"
        "border_color_b = \"\"\n"
        "border_inactive_color = \"\"\n"
        "active_opacity = 0.96\n"
        "dim_inactive = true\n"
        "shadow = true\n"
        "rule = \"match=/^(foot|alacritty|kitty|wezterm|ghostty|ptyxis|konsole|gnome-terminal|xterm)$/i; blur=on; glassmorph=on; opacity=0.80; rounding=10; border=inherit; shadow=on\"\n\n"
        "[tiling]\n"
        "enabled = true\n"
        "layout = \"dwindle\"\n"
        "gaps_in = 8\n"
        "gaps_out = 14\n"
        "master_ratio = 0.56\n\n"
        "[palette]\n"
        "preset = \"astral-cyan\"\n\n"
        "[status_bar]\n"
        "enabled = true\n"
        "floating = true\n"
        "position = \"top\"\n"
        "show_workspaces = true\n"
        "show_clock = true\n"
        "show_layout = false\n"
        "show_cfg = false\n"
        "show_cpu_mem = false\n"
        "show_gpu = false\n"
        "show_battery = false\n"
        "show_network = false\n"
        "show_bluetooth = false\n"
        "show_volume = false\n"
        "show_media = true\n\n"
        "[menu]\n"
        "# System menu: mmenu (layer-shell system menu), xp-tray, launcher, terminal, or custom command\n"
        "command = \"mmenu\"\n\n"
        "[session]\n"
        "polkit_agent = \"auto\"\n"
        "secret_service = \"auto\"\n"
        "keyring_lock_with_mlock = true\n\n"
        "[idle]\n"
        "# Auto-lock session with native mlock after N idle seconds (0 disables)\n"
        "lock_timeout = 600\n"
        "respect_inhibitors = true\n"
        "lock_on_lid_close = true\n"
        "lock_command = \"mlock\"\n\n"
        "[lock]\n"
        "# Native mlock appearance (blank wallpaper inherits desktop wallpaper)\n"
        "wallpaper = \"\"\n"
        "blur_radius = 6\n"
        "dim_opacity = 0.58\n"
        "show_clock = true\n"
        "clock_24h = true\n"
        "show_date = true\n"
        "show_user = true\n\n"
        "[keybinds]\n"
        "terminal = \"Alt+Return\"\n"
        "browser = \"Alt+W\"\n"
        "file_manager = \"Alt+E\"\n"
        "launcher = \"Alt+D\"\n"
        "system_menu = \"Alt+M\"\n"
        "config_tui = \"Alt+T\"\n"
        "kill_active = \"Alt+K\"\n"
        "cycle_layout = \"Alt+G\"\n"
        "toggle_floating = \"Alt+V\"\n"
        "fullscreen = \"Alt+F\"\n"
        "lock_screen = \"Super+L\"\n"
        "reload_config = \"Alt+R\"\n"
        "exit_compositor = \"Alt+Shift+Escape\"\n";
    (void)modernwm_write_file_atomic(cfg_file, k_default_cfg, sizeof(k_default_cfg) - 1);
    fp = NULL;
  }

  if (fp) {
    char section[64] = "";
    char line[512];
    bool has_pal_preset = false;
    char pal_preset_name[64] = "";
    bool has_pal_void = false, has_pal_surface = false, has_pal_panel = false;
    bool has_pal_border = false, has_pal_accent = false, has_pal_secondary = false;
    bool has_pal_text = false, has_pal_muted = false;
    uint32_t pal_void_ovr = 0, pal_surface_ovr = 0, pal_panel_ovr = 0;
    uint32_t pal_border_ovr = 0, pal_accent_ovr = 0, pal_secondary_ovr = 0;
    uint32_t pal_text_ovr = 0, pal_muted_ovr = 0;
    free_deco_rules(server);

    while (fgets(line, sizeof(line), fp)) {
      bool in_quotes = false;
      for (char *cp = line; *cp; cp++) {
        if (*cp == '"' && (cp == line || cp[-1] != '\\')) {
          in_quotes = !in_quotes;
        } else if (*cp == '#' && !in_quotes) {
          int hex_digits = 0;
          while (cp[1 + hex_digits] && isxdigit((unsigned char)cp[1 + hex_digits]) && hex_digits < 9) {
            hex_digits++;
          }
          bool prev_ok = (cp > line && (cp[-1] == '=' || isspace((unsigned char)cp[-1])));
          bool is_hex_color = prev_ok && (hex_digits == 6 || hex_digits == 8);
          if (!is_hex_color) {
            *cp = '\0';
            break;
          }
        }
      }
      char *p = line;
      while (*p == ' ' || *p == '\t') p++;
      if (*p == '\0' || *p == '\n' || *p == '\r') continue;

      if (*p == '[') {
        char *rb = strchr(p, ']');
        if (rb) {
          size_t slen = (size_t)(rb - (p + 1));
          if (slen >= sizeof(section)) slen = sizeof(section) - 1;
          memcpy(section, p + 1, slen);
          section[slen] = '\0';
        }
        continue;
      }

      char *eq = strchr(p, '=');
      if (!eq) continue;
      *eq = '\0';
      char key[64];
      parse_trimmed_quoted(p, key, sizeof(key));
      const char *val_raw = eq + 1;

      if (strcmp(section, "wallpaper") == 0) {
        char wval[512];
        parse_trimmed_quoted(val_raw, wval, sizeof(wval));
        if (strcmp(key, "path") == 0 || strcmp(key, "image") == 0) {
          if (wval[0] == '\0' || strcasecmp(wval, "none") == 0) {
            server->wallpaper_path[0] = '\0';
          } else {
            modernwm_expand_user_path(wval, server->wallpaper_path, sizeof(server->wallpaper_path));
          }
        } else if (strcmp(key, "mode") == 0 || strcmp(key, "scale") == 0) {
          server->wallpaper_mode = modernwm_parse_wallpaper_mode(wval);
        } else if (strcmp(key, "color") == 0 || strcmp(key, "bg_color") == 0) {
          parse_optional_hex_argb(wval, &server->wallpaper_color);
        }
        continue;
      }

      if (strcmp(section, "workspaces") == 0) {
        if (strcmp(key, "count") == 0) {
          int wc = atoi(val_raw);
          if (wc >= 1 && wc <= MODERNWM_MAX_WORKSPACES) server->workspace_count = wc;
        }
        continue;
      }

      if (strcmp(section, "renderer") == 0) {
        char rval[512];
        parse_trimmed_quoted(val_raw, rval, sizeof(rval));
        bool is_true = (strcasecmp(rval, "true") == 0 || strcmp(rval, "1") == 0);
        if (strcmp(key, "backend") == 0 || strcmp(key, "renderer") == 0) {
          if (strcasecmp(rval, "gles2") == 0) snprintf(server->renderer_backend, sizeof(server->renderer_backend), "gles2");
          else if (strcasecmp(rval, "vulkan") == 0) snprintf(server->renderer_backend, sizeof(server->renderer_backend), "vulkan");
          else if (strcasecmp(rval, "pixman") == 0) snprintf(server->renderer_backend, sizeof(server->renderer_backend), "pixman");
          else if (strcasecmp(rval, "auto") == 0) snprintf(server->renderer_backend, sizeof(server->renderer_backend), "auto");
        } else if (strcmp(key, "icc_profile") == 0 || strcmp(key, "icc") == 0) {
          snprintf(server->icc_profile_path, sizeof(server->icc_profile_path), "%.511s", rval);
        } else if (strcmp(key, "drm_devices") == 0) {
          snprintf(server->drm_devices, sizeof(server->drm_devices), "%.255s", rval);
        } else if (strcmp(key, "drm_no_modifiers") == 0) {
          server->drm_no_modifiers = is_true;
        } else if (strcmp(key, "drm_no_atomic") == 0) {
          server->drm_no_atomic = is_true;
        } else if (strcmp(key, "allow_software") == 0) {
          server->allow_software = is_true;
        } else if (strcmp(key, "allow_no_devices") == 0) {
          server->allow_no_devices = is_true;
        } else if (strcmp(key, "cursor_theme") == 0) {
          sanitize_cursor_theme_name(server->cursor_theme, sizeof(server->cursor_theme), rval);
        } else if (strcmp(key, "cursor_size") == 0) {
          int cs = atoi(rval);
          if (cs >= 12 && cs <= 96) server->cursor_size = cs;
        }
        continue;
      }

      if (strcmp(section, "decoration") == 0) {
        bool is_true = parse_bool_val(val_raw);
        if (strcmp(key, "rounding") == 0) {
          int v = atoi(val_raw);
          server->deco_rounding = v < 0 ? 0 : (v > 28 ? 28 : v);
        } else if (strcmp(key, "blur") == 0) {
          server->deco_blur = is_true;
        } else if (strcmp(key, "blur_size") == 0) {
          int v = atoi(val_raw);
          server->deco_blur_size = v < 1 ? 1 : (v > 24 ? 24 : v);
        } else if (strcmp(key, "blur_passes") == 0) {
          int v = atoi(val_raw);
          server->deco_blur_passes = v < 1 ? 1 : (v > 4 ? 4 : v);
        } else if (strcmp(key, "border_size") == 0) {
          int v = atoi(val_raw);
          server->deco_border_size = v < 0 ? 0 : (v > 10 ? 10 : v);
        } else if (strcmp(key, "border_style") == 0) {
          server->deco_border_style = parse_border_style_str(val_raw);
        } else if (strcmp(key, "border_angle") == 0) {
          int v = atoi(val_raw) % 360;
          if (v < 0) v += 360;
          server->deco_border_angle = v;
        } else if (strcmp(key, "border_color_a") == 0) {
          parse_optional_hex_argb(val_raw, &server->deco_border_color_a);
        } else if (strcmp(key, "border_color_b") == 0) {
          parse_optional_hex_argb(val_raw, &server->deco_border_color_b);
        } else if (strcmp(key, "border_inactive_color") == 0) {
          parse_optional_hex_argb(val_raw, &server->deco_border_inactive_color);
        } else if (strcmp(key, "active_opacity") == 0) {
          double v = strtod(val_raw, NULL);
          if (v >= 0.30 && v <= 1.0) server->deco_active_opacity = v;
        } else if (strcmp(key, "dim_inactive") == 0) {
          server->deco_dim_inactive = is_true;
        } else if (strcmp(key, "shadow") == 0) {
          server->deco_shadow = is_true;
        } else if ((strcmp(key, "rule") == 0 || strcmp(key, "window_rule") == 0 ||
                    strncmp(key, "rule_", 5) == 0) &&
                   server->deco_rule_count < MODERNWM_MAX_WINDOW_RULES) {
          char rbuf[320];
          parse_trimmed_quoted(val_raw, rbuf, sizeof(rbuf));
          struct modernwm_window_rule r = {0};
          r.blur = -1;
          r.glassmorph = -1;
          r.opacity = -1.0;
          r.rounding = -1;
          r.border_size = -1;
          r.shadow = -1;
          const char *sep = strchr(rbuf, ';') ? ";" : "|";
          char *savep = NULL;
          for (char *tok = strtok_r(rbuf, sep, &savep); tok; tok = strtok_r(NULL, sep, &savep)) {
            char *eq2 = strchr(tok, '=');
            if (!eq2) continue;
            *eq2 = '\0';
            char rk[32], rv[128];
            parse_trimmed_quoted(tok, rk, sizeof(rk));
            parse_trimmed_quoted(eq2 + 1, rv, sizeof(rv));
            if (strcasecmp(rk, "match") == 0 || strcasecmp(rk, "app") == 0 ||
                strcasecmp(rk, "class") == 0) {
              snprintf(r.match, sizeof(r.match), "%s", rv);
            } else if (strcasecmp(rk, "blur") == 0) {
              if (strcasecmp(rv, "on") == 0 || strcasecmp(rv, "true") == 0) r.blur = 1;
              else if (strcasecmp(rv, "off") == 0 || strcasecmp(rv, "false") == 0) r.blur = 0;
            } else if (strcasecmp(rk, "glassmorph") == 0 || strcasecmp(rk, "glass") == 0) {
              if (strcasecmp(rv, "on") == 0 || strcasecmp(rv, "true") == 0) r.glassmorph = 1;
              else if (strcasecmp(rv, "off") == 0 || strcasecmp(rv, "false") == 0) r.glassmorph = 0;
            } else if (strcasecmp(rk, "opacity") == 0) {
              if (strcasecmp(rv, "inherit") != 0 && rv[0] != '\0') {
                double ov = strtod(rv, NULL);
                if (ov < 0.30) ov = 0.30;
                if (ov > 1.0) ov = 1.0;
                r.opacity = ov;
              }
            } else if (strcasecmp(rk, "rounding") == 0 || strcasecmp(rk, "round") == 0) {
              if (strcasecmp(rv, "inherit") != 0 && rv[0] != '\0') {
                int rdv = atoi(rv);
                r.rounding = rdv < 0 ? 0 : (rdv > 24 ? 24 : rdv);
              }
            } else if (strcasecmp(rk, "border") == 0 || strcasecmp(rk, "border_size") == 0) {
              if (strcasecmp(rv, "inherit") != 0 && rv[0] != '\0') {
                int bv = atoi(rv);
                r.border_size = bv < 0 ? 0 : (bv > 6 ? 6 : bv);
              }
            } else if (strcasecmp(rk, "shadow") == 0) {
              if (strcasecmp(rv, "on") == 0 || strcasecmp(rv, "true") == 0) r.shadow = 1;
              else if (strcasecmp(rv, "off") == 0 || strcasecmp(rv, "false") == 0) r.shadow = 0;
            }
          }
          if (r.match[0] != '\0') {
            int dup_idx = -1;
            for (int di = 0; di < server->deco_rule_count; di++) {
              if (strcmp(server->deco_rules[di].match, r.match) == 0) {
                dup_idx = di;
                break;
              }
            }
            if (dup_idx >= 0) {
              for (int ri = 0; ri < MODERNWM_MAX_RULE_TOKENS; ri++) {
                if (server->deco_rules[dup_idx].regex_valid[ri]) {
                  regfree(&server->deco_rules[dup_idx].regex_patterns[ri]);
                  server->deco_rules[dup_idx].regex_valid[ri] = false;
                }
              }
              server->deco_rules[dup_idx] = r;
              compile_window_rule_regexes(&server->deco_rules[dup_idx]);
            } else if (server->deco_rule_count < MODERNWM_MAX_WINDOW_RULES) {
              int slot = server->deco_rule_count++;
              server->deco_rules[slot] = r;
              compile_window_rule_regexes(&server->deco_rules[slot]);
            }
          }
        }
        continue;
      }

      if (strcmp(section, "tiling") == 0) {
        bool is_true = parse_bool_val(val_raw);
        if (strcmp(key, "enabled") == 0) {
          server->autotile_enabled = is_true;
        } else if (strcmp(key, "layout") == 0) {
          server->tiling_layout = parse_tiling_layout_str(val_raw);
        } else if (strcmp(key, "gaps_in") == 0) {
          int v = atoi(val_raw);
          server->gaps_in = v < 0 ? 0 : (v > 48 ? 48 : v);
        } else if (strcmp(key, "gaps_out") == 0) {
          int v = atoi(val_raw);
          server->gaps_out = v < 0 ? 0 : (v > 64 ? 64 : v);
        } else if (strcmp(key, "master_ratio") == 0) {
          double v = strtod(val_raw, NULL);
          if (v >= 0.25 && v <= 0.80) server->master_ratio = v;
        } else if (strcmp(key, "spiral_ratio") == 0) {
          double v = strtod(val_raw, NULL);
          if (v >= 0.35 && v <= 0.75) server->spiral_ratio = v;
        } else if (strcmp(key, "smart_gaps") == 0) {
          server->smart_gaps = is_true;
        }
        continue;
      }

      if (strcmp(section, "palette") == 0) {
        char val[64];
        parse_trimmed_quoted(val_raw, val, sizeof(val));
        if (strcmp(key, "preset") == 0 || strcmp(key, "id") == 0 || strcmp(key, "theme") == 0) {
          has_pal_preset = true;
          snprintf(pal_preset_name, sizeof(pal_preset_name), "%s", val);
        } else if (strcmp(key, "void_bg") == 0 && parse_hex_argb(val, &pal_void_ovr)) has_pal_void = true;
        else if (strcmp(key, "surface_bg") == 0 && parse_hex_argb(val, &pal_surface_ovr)) has_pal_surface = true;
        else if (strcmp(key, "panel_bg") == 0 && parse_hex_argb(val, &pal_panel_ovr)) has_pal_panel = true;
        else if (strcmp(key, "border_color") == 0 && parse_hex_argb(val, &pal_border_ovr)) has_pal_border = true;
        else if (strcmp(key, "accent_color") == 0 && parse_hex_argb(val, &pal_accent_ovr)) has_pal_accent = true;
        else if (strcmp(key, "secondary_color") == 0 && parse_hex_argb(val, &pal_secondary_ovr)) has_pal_secondary = true;
        else if (strcmp(key, "text_color") == 0 && parse_hex_argb(val, &pal_text_ovr)) has_pal_text = true;
        else if (strcmp(key, "muted_color") == 0 && parse_hex_argb(val, &pal_muted_ovr)) has_pal_muted = true;
        continue;
      }

      if (strcmp(section, "keybinds") == 0) {
        if (strcmp(key, "terminal") == 0) parse_keybind_spec(val_raw, &server->kb_terminal);
        else if (strcmp(key, "browser") == 0) parse_keybind_spec(val_raw, &server->kb_browser);
        else if (strcmp(key, "file_manager") == 0) parse_keybind_spec(val_raw, &server->kb_file_manager);
        else if (strcmp(key, "launcher") == 0 || strcmp(key, "app_launcher") == 0) parse_keybind_spec(val_raw, &server->kb_launcher);
        else if (strcmp(key, "system_menu") == 0) parse_keybind_spec(val_raw, &server->kb_system_menu);
        else if (strcmp(key, "config_tui") == 0) parse_keybind_spec(val_raw, &server->kb_config_tui);
        else if (strcmp(key, "kill_active") == 0) parse_keybind_spec(val_raw, &server->kb_kill_active);
        else if (strcmp(key, "cycle_layout") == 0) parse_keybind_spec(val_raw, &server->kb_cycle_layout);
        else if (strcmp(key, "toggle_floating") == 0) parse_keybind_spec(val_raw, &server->kb_toggle_floating);
        else if (strcmp(key, "fullscreen") == 0) parse_keybind_spec(val_raw, &server->kb_fullscreen);
        else if (strcmp(key, "lock_screen") == 0 || strcmp(key, "lock") == 0) parse_keybind_spec(val_raw, &server->kb_lock_screen);
        else if (strcmp(key, "toggle_sandbox") == 0 || strcmp(key, "sandbox") == 0) parse_keybind_spec(val_raw, &server->kb_toggle_sandbox);
        else if (strcmp(key, "reload_config") == 0 || strcmp(key, "reload_universe") == 0) parse_keybind_spec(val_raw, &server->kb_reload);
        else if (strcmp(key, "exit_compositor") == 0) parse_keybind_spec(val_raw, &server->kb_exit);
        else if ((strcmp(key, "bind") == 0 || strcmp(key, "custom_bind") == 0) &&
                 server->custom_bind_count < MODERNWM_MAX_CUSTOM_BINDS) {
          char cb_combo[64], cb_cmd[256];
          struct modernwm_keybind_spec cb_spec = {0};
          if (parse_custom_bind_value(val_raw, cb_combo, sizeof(cb_combo),
                                      cb_cmd, sizeof(cb_cmd)) &&
              parse_keybind_spec(cb_combo, &cb_spec)) {
            int idx = server->custom_bind_count++;
            snprintf(server->custom_binds[idx].combo,
                     sizeof(server->custom_binds[idx].combo), "%s", cb_combo);
            snprintf(server->custom_binds[idx].command,
                     sizeof(server->custom_binds[idx].command), "%s", cb_cmd);
            server->custom_binds[idx].spec = cb_spec;
          }
        } else if (strcmp(key, "bind") == 0 || strcmp(key, "custom_bind") == 0) {
          /* keybind count exceeded MODERNWM_MAX_CUSTOM_BINDS (64); drop + log */
          wlr_log(WLR_ERROR, "keybinds: dropping custom bind (max %d reached)",
                  MODERNWM_MAX_CUSTOM_BINDS);
        }
        continue;
      }

      if (strcmp(section, "default_apps") == 0 || strcmp(section, "apps") == 0) {
        char aval[128];
        parse_trimmed_quoted(val_raw, aval, sizeof(aval));
        if (strcmp(key, "terminal") == 0) {
          modernwm_expand_user_path(aval, server->default_terminal, sizeof(server->default_terminal));
        } else if (strcmp(key, "browser") == 0) {
          modernwm_expand_user_path(aval, server->default_browser, sizeof(server->default_browser));
        } else if (strcmp(key, "file_manager") == 0) {
          modernwm_expand_user_path(aval, server->default_file_manager, sizeof(server->default_file_manager));
        }
        continue;
      }

      if (strcmp(section, "status_bar") == 0) {
        char sval[64];
        parse_trimmed_quoted(val_raw, sval, sizeof(sval));
        bool is_true = (strcasecmp(sval, "true") == 0 || strcmp(sval, "1") == 0);
        if (strcmp(key, "enabled") == 0) server->status_bar_enabled = is_true;
        else if (strcmp(key, "floating") == 0) server->status_bar_floating = is_true;
        else if (strcmp(key, "position") == 0) server->status_bar_bottom = (strcasecmp(sval, "bottom") == 0 || strstr(sval, "bottom") != NULL);
        else if (strcmp(key, "show_workspaces") == 0) server->status_bar_show_workspaces = is_true;
        else if (strcmp(key, "show_clock") == 0) server->status_bar_show_clock = is_true;
        else if (strcmp(key, "show_layout") == 0) server->status_bar_show_layout = is_true;
        else if (strcmp(key, "show_cfg") == 0) server->status_bar_show_cfg = is_true;
        else if (strcmp(key, "show_cpu_mem") == 0) server->status_bar_show_cpu_mem = is_true;
        else if (strcmp(key, "show_gpu") == 0) server->status_bar_show_gpu = is_true;
        else if (strcmp(key, "show_battery") == 0) server->status_bar_show_battery = is_true;
        else if (strcmp(key, "show_network") == 0) server->status_bar_show_network = is_true;
        else if (strcmp(key, "show_bluetooth") == 0) server->status_bar_show_bluetooth = is_true;
        else if (strcmp(key, "show_volume") == 0) server->status_bar_show_volume = is_true;
        else if (strcmp(key, "show_media") == 0) server->status_bar_show_media = is_true;
        continue;
      }

      if (strcmp(section, "menu") == 0 || strcmp(section, "stable_black_hole") == 0) {
        if (strcmp(key, "command") == 0 || strcmp(key, "menu_command") == 0 ||
            strcmp(key, "menu_cmd") == 0) {
          parse_trimmed_quoted(val_raw, server->system_menu_cmd,
                               sizeof(server->system_menu_cmd));
        } else if (strcmp(key, "menu_mode") == 0) {
          char mode[32];
          parse_trimmed_quoted(val_raw, mode, sizeof(mode));
          if (strcasecmp(mode, "terminal") == 0) {
            snprintf(server->system_menu_cmd, sizeof(server->system_menu_cmd),
                     "terminal");
          }
        }
        continue;
      }

      if (strcmp(section, "idle") == 0) {
        if (strcmp(key, "lock_timeout") == 0 || strcmp(key, "timeout") == 0) {
          int v = atoi(val_raw);
          if (v < 0) v = 0;
          if (v > 86400) v = 86400;
          server->idle_lock_timeout_sec = v;
        } else if (strcmp(key, "respect_inhibitors") == 0) {
          char sval[32];
          parse_trimmed_quoted(val_raw, sval, sizeof(sval));
          server->idle_respect_inhibitors = (strcasecmp(sval, "true") == 0 || strcmp(sval, "1") == 0);
        } else if (strcmp(key, "lock_on_lid_close") == 0 || strcmp(key, "lid_lock") == 0) {
          char sval[32];
          parse_trimmed_quoted(val_raw, sval, sizeof(sval));
          server->idle_lock_on_lid_close = (strcasecmp(sval, "true") == 0 || strcmp(sval, "1") == 0);
        } else if (strcmp(key, "lock_command") == 0 || strcmp(key, "command") == 0) {
          char cval[128];
          parse_trimmed_quoted(val_raw, cval, sizeof(cval));
          snprintf(server->lock_command, sizeof(server->lock_command), "%s",
                   cval[0] ? cval : "mlock");
        }
        continue;
      }

      if (strcmp(section, "session") == 0) {
        if (strcmp(key, "polkit_agent") == 0) {
          char pval[256];
          parse_trimmed_quoted(val_raw, pval, sizeof(pval));
          snprintf(server->polkit_agent_cmd, sizeof(server->polkit_agent_cmd), "%s",
                   pval[0] ? pval : "auto");
        } else if (strcmp(key, "secret_service") == 0) {
          char sval[256];
          parse_trimmed_quoted(val_raw, sval, sizeof(sval));
          snprintf(server->secret_service_cmd, sizeof(server->secret_service_cmd), "%s",
                   sval[0] ? sval : "auto");
        } else if (strcmp(key, "keyring_lock_with_mlock") == 0) {
          char bval[32];
          parse_trimmed_quoted(val_raw, bval, sizeof(bval));
          server->keyring_lock_with_mlock =
              (strcasecmp(bval, "true") == 0 || strcmp(bval, "1") == 0 || strcasecmp(bval, "on") == 0);
        }
        continue;
      }

      if (strcmp(section, "sandbox") == 0) {
        char sval[64];
        parse_trimmed_quoted(val_raw, sval, sizeof(sval));
        bool is_true = (strcasecmp(sval, "true") == 0 || strcmp(sval, "1") == 0 || strcasecmp(sval, "on") == 0);
        if (strncmp(key, "workspace_", 10) == 0) {
          int wnum = atoi(key + 10);
          if (wnum >= 1 && wnum <= MODERNWM_MAX_WORKSPACES) {
            MwmSandboxMode parsed_mode = mwm_sandbox_parse_mode(sval);
            if (parsed_mode == MWM_SANDBOX_UNKNOWN) {
              /* Fail closed: a garbage mode must not silently disable
               * sandboxing; keep the previous policy for this workspace. */
              cfg_ws_sandbox_bad[wnum - 1] = true;
              wlr_log(WLR_ERROR,
                      "sandbox: ignoring invalid mode '%s' for workspace %d (keeping previous policy)",
                      sval, wnum);
            } else {
              cfg_ws_sandbox[wnum - 1] = parsed_mode;
              cfg_ws_sandbox_bad[wnum - 1] = false;
              cfg_has_sandbox = true;
            }
          }
        } else if (strcmp(key, "net") == 0 || strcmp(key, "network") == 0) {
          cfg_sb_net = is_true;
          cfg_has_sandbox = true;
        } else if (strcmp(key, "gpu") == 0) {
          cfg_sb_gpu = is_true;
          cfg_has_sandbox = true;
        } else if (strcmp(key, "audio") == 0) {
          cfg_sb_audio = is_true;
          cfg_has_sandbox = true;
        } else if (strcmp(key, "clipboard") == 0) {
          cfg_sb_clip = mwm_sandbox_parse_clipboard(sval);
          cfg_has_sandbox = true;
        }
        continue;
      }

      if (strcmp(section, "outputs") == 0) {
        if (strcasecmp(key, "scale") == 0) {
          float sc = (float)strtod(val_raw, NULL);
          if (sc >= 0.25f && sc <= 8.0f &&
              server->output_config_count < MODERNWM_MAX_OUTPUT_CONFIGS) {
            struct modernwm_output_config oc = {0};
            snprintf(oc.name, sizeof(oc.name), "*");
            oc.scale = sc;
            oc.has_scale = true;
            server->output_configs[server->output_config_count++] = oc;
          } else if (sc >= 0.25f && sc <= 8.0f) {
            /* output_configs full (>MODERNWM_MAX_OUTPUT_CONFIGS); drop + log */
            wlr_log(WLR_ERROR, "outputs: dropping 'scale' entry (max %d outputs reached)",
                    MODERNWM_MAX_OUTPUT_CONFIGS);
          }
        } else if (key[0] != '\0' &&
                   server->output_config_count < MODERNWM_MAX_OUTPUT_CONFIGS) {
          char obuf[384];
          parse_trimmed_quoted(val_raw, obuf, sizeof(obuf));
          struct modernwm_output_config oc = {0};
          snprintf(oc.name, sizeof(oc.name), "%s", key);
          const char *sep = strchr(obuf, ';') ? ";" : (strchr(obuf, '|') ? "|" : ",");
          char *savep = NULL;
          for (char *tok = strtok_r(obuf, sep, &savep); tok; tok = strtok_r(NULL, sep, &savep)) {
            char *eq2 = strchr(tok, '=');
            if (!eq2) {
              char flag[32];
              parse_trimmed_quoted(tok, flag, sizeof(flag));
              if (strcasecmp(flag, "disable") == 0 || strcasecmp(flag, "disabled") == 0 ||
                  strcasecmp(flag, "off") == 0) {
                oc.enabled = false;
                oc.has_enabled = true;
              } else if (strcasecmp(flag, "enable") == 0 || strcasecmp(flag, "enabled") == 0 ||
                         strcasecmp(flag, "on") == 0) {
                oc.enabled = true;
                oc.has_enabled = true;
              }
              continue;
            }
            *eq2 = '\0';
            char ok[32], ov[256];
            parse_trimmed_quoted(tok, ok, sizeof(ok));
            parse_trimmed_quoted(eq2 + 1, ov, sizeof(ov));
            if (strcasecmp(ok, "scale") == 0) {
              float sc = (float)strtod(ov, NULL);
              if (sc >= 0.25f && sc <= 8.0f) {
                oc.scale = sc;
                oc.has_scale = true;
              }
            } else if (strcasecmp(ok, "x") == 0) {
              oc.x = atoi(ov);
              oc.has_pos = true;
            } else if (strcasecmp(ok, "y") == 0) {
              oc.y = atoi(ov);
              oc.has_pos = true;
            } else if (strcasecmp(ok, "pos") == 0 || strcasecmp(ok, "position") == 0) {
              int px = 0, py = 0;
              if (sscanf(ov, "%d,%d", &px, &py) == 2 ||
                  sscanf(ov, "%dx%d", &px, &py) == 2 ||
                  sscanf(ov, "%d %d", &px, &py) == 2) {
                oc.x = px;
                oc.y = py;
                oc.has_pos = true;
              }
            } else if (strcasecmp(ok, "mode") == 0 || strcasecmp(ok, "res") == 0) {
              int mw = 0, mh = 0;
              double hz = 0.0;
              /* Audit F8: bound before llround so a hostile/absurd config
               * value (e.g. 1e308) cannot overflow the int cast. Mirrors
               * the IPC output-set validation in mwm_ipc.c. */
              if (sscanf(ov, "%dx%d@%lf", &mw, &mh, &hz) >= 2 && mw >= 1 &&
                  mw <= 16384 && mh >= 1 && mh <= 16384 && isfinite(hz) &&
                  hz >= 0.0 && hz <= 1000.0) {
                oc.width = mw;
                oc.height = mh;
                oc.refresh_mhz = hz > 0.0 ? (int)llround(hz * 1000.0) : 0;
                oc.has_mode = true;
              }
            } else if (strcasecmp(ok, "enabled") == 0) {
              oc.enabled = parse_bool_val(ov);
              oc.has_enabled = true;
            } else if (strcasecmp(ok, "vrr") == 0 || strcasecmp(ok, "adaptive_sync") == 0) {
              oc.vrr = parse_bool_val(ov);
              oc.has_vrr = true;
            } else if (strcasecmp(ok, "icc") == 0 || strcasecmp(ok, "icc_profile") == 0) {
              snprintf(oc.icc_profile, sizeof(oc.icc_profile), "%s", ov);
            } else if (strcasecmp(ok, "transform") == 0) {
              oc.has_transform = true;
              if (strcmp(ov, "90") == 0) oc.transform = WL_OUTPUT_TRANSFORM_90;
              else if (strcmp(ov, "180") == 0) oc.transform = WL_OUTPUT_TRANSFORM_180;
              else if (strcmp(ov, "270") == 0) oc.transform = WL_OUTPUT_TRANSFORM_270;
              else if (strcasecmp(ov, "flipped") == 0) oc.transform = WL_OUTPUT_TRANSFORM_FLIPPED;
              else if (strcasecmp(ov, "flipped-90") == 0) oc.transform = WL_OUTPUT_TRANSFORM_FLIPPED_90;
              else if (strcasecmp(ov, "flipped-180") == 0) oc.transform = WL_OUTPUT_TRANSFORM_FLIPPED_180;
              else if (strcasecmp(ov, "flipped-270") == 0) oc.transform = WL_OUTPUT_TRANSFORM_FLIPPED_270;
              else oc.transform = WL_OUTPUT_TRANSFORM_NORMAL;
            }
          }
          server->output_configs[server->output_config_count++] = oc;
        } else if (key[0] != '\0') {
          /* output_configs full (>MODERNWM_MAX_OUTPUT_CONFIGS); drop + log */
          wlr_log(WLR_ERROR, "outputs: dropping output '%s' (max %d outputs reached)",
                  key, MODERNWM_MAX_OUTPUT_CONFIGS);
        }
        continue;
      }
    }
    fclose(fp);

    bool use_named_preset = has_pal_preset && strcasecmp(pal_preset_name, "custom") != 0;
    if (use_named_preset) {
      apply_palette_preset(server, pal_preset_name);
    } else {
      if (has_pal_void) server->pal_void = pal_void_ovr;
      if (has_pal_surface) server->pal_surface = pal_surface_ovr;
      if (has_pal_panel) server->pal_panel = pal_panel_ovr;
      if (has_pal_border) server->pal_border = pal_border_ovr;
      if (has_pal_accent) server->pal_accent = pal_accent_ovr;
      if (has_pal_secondary) server->pal_secondary = pal_secondary_ovr;
      if (has_pal_text) server->pal_text = pal_text_ovr;
      if (has_pal_muted) server->pal_muted = pal_muted_ovr;
    }
  }

  init_workspaces(server);
  for (int i = 0; i < server->workspace_count; i++) {
    const MwmSandboxPolicy *cur = &server->workspaces[i].sandbox;
    if (is_reload) {
      if (cfg_ws_sandbox_bad[i]) {
        wlr_log(WLR_ERROR,
                "sandbox: keeping previous policy for workspace %d (invalid mode in config)",
                i + 1);
      } else if (cur->mode != cfg_ws_sandbox[i] ||
          (cfg_ws_sandbox[i] != MWM_SANDBOX_OFF &&
           (cur->net_enabled != cfg_sb_net || cur->gpu_enabled != cfg_sb_gpu ||
            cur->audio_enabled != cfg_sb_audio || cur->clipboard != cfg_sb_clip))) {
        mwm_workspace_set_sandbox(server, i, cfg_ws_sandbox[i],
                                  cfg_sb_net, cfg_sb_gpu, cfg_sb_audio, cfg_sb_clip);
      }
    } else if (!cfg_ws_sandbox_bad[i] && cfg_has_sandbox && cfg_ws_sandbox[i] != MWM_SANDBOX_OFF) {
      mwm_workspace_set_sandbox(server, i, cfg_ws_sandbox[i],
                                cfg_sb_net, cfg_sb_gpu, cfg_sb_audio, cfg_sb_clip);
    }
  }
  reload_lcms_icc_profile(server);

  if (strcmp(prev_wp_path, server->wallpaper_path) != 0) {
    server->wallpaper_loaded_path[0] = '\0';
  }
  server->wallpaper_dirty = true;

  if (server->backdrop_rect) {
    uint32_t bg_c = server->wallpaper_color ? server->wallpaper_color : server->pal_void;
    float vc[4] = {
        ((bg_c >> 16) & 0xFF) / 255.0f,
        ((bg_c >> 8) & 0xFF) / 255.0f,
        (bg_c & 0xFF) / 255.0f,
        1.0f,
    };
    wlr_scene_rect_set_color(server->backdrop_rect, vc);
  }

  if (is_reload) {
    apply_output_configs(server);
    sync_all_outputs_geometry(server);
    arrange_layers(server);
    arrange_tiled_windows(server);
    if (server->focused_window) {
      focus_window(server, server->focused_window);
    }
    server->menu_dirty = true;
    server->launcher_dirty = true;
    server->win_fx_dirty = true;
    server->wallpaper_dirty = true;
    server->hud_dirty = true;
    spawn_command("UID_NUM=\"$(id -u)\"; pkill -u \"$UID_NUM\" -USR2 -x mnotify >/dev/null 2>&1 || true");
  }
  wake_compositor_loop(server);
}

static const char *output_transform_name(enum wl_output_transform tr) {
  switch (tr) {
    case WL_OUTPUT_TRANSFORM_90: return "90";
    case WL_OUTPUT_TRANSFORM_180: return "180";
    case WL_OUTPUT_TRANSFORM_270: return "270";
    case WL_OUTPUT_TRANSFORM_FLIPPED: return "flipped";
    case WL_OUTPUT_TRANSFORM_FLIPPED_90: return "flipped-90";
    case WL_OUTPUT_TRANSFORM_FLIPPED_180: return "flipped-180";
    case WL_OUTPUT_TRANSFORM_FLIPPED_270: return "flipped-270";
    case WL_OUTPUT_TRANSFORM_NORMAL:
    default:
      return "normal";
  }
}

bool mwm_save_outputs_config(struct modernwm_server *server) {
  if (!server) return false;
  char cfg_dir[512], cfg_file[560];
  modernwm_get_config_dir(cfg_dir, sizeof(cfg_dir));
  modernwm_mkdir_p(cfg_dir);
  modernwm_get_config_path(cfg_file, sizeof(cfg_file));

  char out_buf[32768];
  size_t pos = 0;
  bool truncated = false;
  out_buf[0] = '\0';

  FILE *rfp = fopen(cfg_file, "r");
  if (rfp) {
    char line[512];
    bool in_outputs = false;
    while (fgets(line, sizeof(line), rfp)) {
      const char *p = line;
      while (*p == ' ' || *p == '\t') p++;
      if (*p == '[') {
        /* exact [outputs] match, not prefix */
        if (strncmp(p, "[outputs]", 9) == 0) {
          const char *q = p + 9;
          while (*q == ' ' || *q == '\t') q++;
          in_outputs = (*q == '\n' || *q == '\r' || *q == '\0');
        } else {
          in_outputs = false;
        }
      }
      if (!in_outputs) {
        size_t len = strlen(line);
        if (pos + len + 1 < sizeof(out_buf)) {
          memcpy(out_buf + pos, line, len);
          pos += len;
          out_buf[pos] = '\0';
        } else {
          truncated = true; /* abort save rather than truncate config */
        }
      }
    }
    fclose(rfp);
  }

  if (pos > 0 && out_buf[pos - 1] != '\n' && pos + 1 < sizeof(out_buf)) {
    out_buf[pos++] = '\n';
    out_buf[pos] = '\0';
  }
  int nw = snprintf(out_buf + pos, sizeof(out_buf) - pos, "\n[outputs]\n");
  if (nw > 0 && (size_t)nw < sizeof(out_buf) - pos) pos += (size_t)nw;
  else truncated = true;

  struct modernwm_output *out;
  wl_list_for_each(out, &server->outputs, link) {
    if (!out->wlr_output || !out->wlr_output->name || !out->wlr_output->name[0]) continue;
    struct wlr_output *wo = out->wlr_output;
    double hz = (wo->refresh > 0) ? ((double)wo->refresh / 1000.0) : 60.0;
    const char *vrr_s = (wo->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED) ? "on" : "off";
    const struct modernwm_output_config *oc = find_output_config(server, wo->name);
    if (oc && oc->icc_profile[0]) {
      nw = snprintf(out_buf + pos, sizeof(out_buf) - pos,
                    "%s = \"enabled=%s; mode=%dx%d@%.2f; scale=%.2f; pos=%d,%d; transform=%s; vrr=%s; icc=%s\"\n",
                    wo->name, wo->enabled ? "true" : "false",
                    wo->width, wo->height, hz,
                    wo->scale > 0.0f ? wo->scale : 1.0f,
                    out->geometry.x, out->geometry.y,
                    output_transform_name(wo->transform), vrr_s, oc->icc_profile);
    } else {
      nw = snprintf(out_buf + pos, sizeof(out_buf) - pos,
                    "%s = \"enabled=%s; mode=%dx%d@%.2f; scale=%.2f; pos=%d,%d; transform=%s; vrr=%s\"\n",
                    wo->name, wo->enabled ? "true" : "false",
                    wo->width, wo->height, hz,
                    wo->scale > 0.0f ? wo->scale : 1.0f,
                    out->geometry.x, out->geometry.y,
                    output_transform_name(wo->transform), vrr_s);
    }
    if (nw > 0 && (size_t)nw < sizeof(out_buf) - pos) pos += (size_t)nw;
    else truncated = true;
  }

  if (truncated) {
    wlr_log(WLR_ERROR, "config rewrite exceeds buffer; aborting output_save to avoid truncation");
    return false;
  }
  return modernwm_write_file_atomic(cfg_file, out_buf, pos);
}

