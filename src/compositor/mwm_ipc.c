#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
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

#include <poll.h>

int handle_sigusr2_reload(int sig, void *data) {
  (void)sig;
  struct modernwm_server *server = data;
  ensure_user_config_and_load(server, true);
  return 0;
}

const char *detect_renderer_name(struct wlr_renderer *renderer) {
  if (!renderer) return "unknown";
#ifdef MODERNWM_HAS_WLR_GLES2
  if (wlr_renderer_is_gles2(renderer)) return "gles2";
#endif
#ifdef MODERNWM_HAS_WLR_VULKAN
  if (wlr_renderer_is_vk(renderer)) return "vulkan";
#endif
#ifdef MODERNWM_HAS_WLR_PIXMAN
  if (wlr_renderer_is_pixman(renderer)) return "pixman";
#endif
  return "wlroots-auto";
}

static void write_all_fd(int fd, const char *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
    if (n < 0 && errno == ENOTSOCK) {
      n = write(fd, buf + off, len - off);
    }
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        struct pollfd pfd = { .fd = fd, .events = POLLOUT, .revents = 0 };
        if (poll(&pfd, 1, 250) > 0) continue;
        break;
      }
      break;
    }
    off += (size_t)n;
  }
}

static bool is_valid_wallpaper_mode_token(const char *tok) {
  if (!tok || !tok[0]) return false;
  return strcasecmp(tok, "fill") == 0 || strcasecmp(tok, "cover") == 0 ||
         strcasecmp(tok, "fit") == 0 || strcasecmp(tok, "contain") == 0 ||
         strcasecmp(tok, "stretch") == 0 || strcasecmp(tok, "center") == 0 ||
         strcasecmp(tok, "tile") == 0 || strcasecmp(tok, "solid") == 0;
}

static void parse_set_wallpaper_args(const char *arg,
                                     char *path_out, size_t path_cap,
                                     ModernwmWallpaperMode *mode_out,
                                     bool *has_mode_out) {
  path_out[0] = '\0';
  *has_mode_out = false;
  if (!arg) return;
  while (*arg == ' ' || *arg == '\t') arg++;
  if (!*arg) return;

  char buf[640];
  modernwm_safe_copy(buf, sizeof(buf), arg);
  size_t len = strlen(buf);
  while (len > 0 && (buf[len - 1] == ' ' || buf[len - 1] == '\t' ||
                     buf[len - 1] == '\n' || buf[len - 1] == '\r')) {
    buf[--len] = '\0';
  }
  if (len == 0) return;

  /* Quoted path: "path with spaces" [mode] */
  if (buf[0] == '"' || buf[0] == '\'') {
    char q = buf[0];
    char *endq = strchr(buf + 1, q);
    if (endq) {
      *endq = '\0';
      modernwm_safe_copy(path_out, path_cap, buf + 1);
      char *rest = endq + 1;
      while (*rest == ' ' || *rest == '\t') rest++;
      if (is_valid_wallpaper_mode_token(rest)) {
        *mode_out = modernwm_parse_wallpaper_mode(rest);
        *has_mode_out = true;
      }
      return;
    }
  }

  /* Optional trailing mode token after last space */
  char *last_sp = strrchr(buf, ' ');
  if (last_sp && is_valid_wallpaper_mode_token(last_sp + 1)) {
    *mode_out = modernwm_parse_wallpaper_mode(last_sp + 1);
    *has_mode_out = true;
    while (last_sp > buf && (*last_sp == ' ' || *last_sp == '\t')) {
      *last_sp-- = '\0';
    }
  }
  modernwm_safe_copy(path_out, path_cap, buf);
}

static void format_hex_rgb_u32(uint32_t col, char *out, size_t cap) {
  if (col == 0) {
    out[0] = '\0';
    return;
  }
  snprintf(out, cap, "#%02X%02X%02X",
           (unsigned)((col >> 16) & 0xFFu),
           (unsigned)((col >> 8) & 0xFFu),
           (unsigned)(col & 0xFFu));
}

static int count_workspace_windows(struct modernwm_server *server, int ws_idx) {
  int cnt = 0;
  struct modernwm_window *p;
  wl_list_for_each(p, &server->windows, link) {
    if (p->mapped && !p->is_override_redirect && p->workspace_idx == ws_idx) {
      cnt++;
    }
  }
  return cnt;
}

static bool parse_ipc_transform(const char *s, enum wl_output_transform *out) {
  if (!s || !out) return false;
  if (strcasecmp(s, "normal") == 0 || strcmp(s, "0") == 0) {
    *out = WL_OUTPUT_TRANSFORM_NORMAL;
    return true;
  }
  if (strcmp(s, "90") == 0) {
    *out = WL_OUTPUT_TRANSFORM_90;
    return true;
  }
  if (strcmp(s, "180") == 0) {
    *out = WL_OUTPUT_TRANSFORM_180;
    return true;
  }
  if (strcmp(s, "270") == 0) {
    *out = WL_OUTPUT_TRANSFORM_270;
    return true;
  }
  if (strcasecmp(s, "flipped") == 0) {
    *out = WL_OUTPUT_TRANSFORM_FLIPPED;
    return true;
  }
  if (strcasecmp(s, "flipped-90") == 0) {
    *out = WL_OUTPUT_TRANSFORM_FLIPPED_90;
    return true;
  }
  if (strcasecmp(s, "flipped-180") == 0) {
    *out = WL_OUTPUT_TRANSFORM_FLIPPED_180;
    return true;
  }
  if (strcasecmp(s, "flipped-270") == 0) {
    *out = WL_OUTPUT_TRANSFORM_FLIPPED_270;
    return true;
  }
  return false;
}

static const char *output_transform_str(enum wl_output_transform t) {
  switch (t) {
    case WL_OUTPUT_TRANSFORM_90: return "90";
    case WL_OUTPUT_TRANSFORM_180: return "180";
    case WL_OUTPUT_TRANSFORM_270: return "270";
    case WL_OUTPUT_TRANSFORM_FLIPPED: return "flipped";
    case WL_OUTPUT_TRANSFORM_FLIPPED_90: return "flipped-90";
    case WL_OUTPUT_TRANSFORM_FLIPPED_180: return "flipped-180";
    case WL_OUTPUT_TRANSFORM_FLIPPED_270: return "flipped-270";
    case WL_OUTPUT_TRANSFORM_NORMAL:
    default: return "normal";
  }
}

/* Audit F8: parse a "WxH[@Hz]" mode value with hard bounds BEFORE any use.
 * Width/height are capped at 16384 (the largest sane framebuffer dimension
 * for this compositor) and refresh must be finite and within [0, 1000] Hz,
 * so the llround(hz*1000) conversion below can never overflow int. Parsing
 * is token-exact (strtol/strtod with full-consumption checks) and rejects
 * non-finite values such as "inf"/"1e308" instead of clamping them into a
 * bogus mode. Returns false on any malformation; callers ignore the token. */
static bool parse_ipc_mode_value(const char *s, int *out_w, int *out_h, int *out_mhz) {
  if (!s || !s[0]) return false;
  char *endp = NULL;
  errno = 0;
  long w = strtol(s, &endp, 10);
  if (errno != 0 || endp == s || !endp) return false;
  if (*endp != 'x' && *endp != 'X') return false;
  const char *h_str = endp + 1;
  errno = 0;
  long h = strtol(h_str, &endp, 10);
  if (errno != 0 || endp == h_str || !endp) return false;
  if (w < 1 || w > 16384 || h < 1 || h > 16384) return false;
  int mhz = 0;
  if (*endp == '@') {
    const char *hz_str = endp + 1;
    if (!hz_str[0]) return false;
    errno = 0;
    double hz = strtod(hz_str, &endp);
    if (errno != 0 || endp == hz_str || !endp || *endp != '\0') return false;
    if (!isfinite(hz) || hz < 0.0 || hz > 1000.0) return false;
    mhz = hz > 0.0 ? (int)llround(hz * 1000.0) : 0;
  } else if (*endp != '\0') {
    return false;
  }
  *out_w = (int)w;
  *out_h = (int)h;
  *out_mhz = mhz;
  return true;
}

/* Apply a parsed mode to the pending output state (audit F8). Enumerated
 * modes are used directly; custom modes go through wlr_output_test_state()
 * first, exactly like the config path in mwm_output.c
 * (apply_output_config_to_output), falling back to the preferred mode when
 * the backend rejects the custom mode. Returns false when the mode must not
 * be committed at all (custom mode rejected and no preferred mode exists). */
static bool apply_ipc_mode_to_state(struct wlr_output *output,
                                    struct wlr_output_state *state,
                                    int mw, int mh, int mhz) {
  struct wlr_output_mode *m = find_matching_mode(output, mw, mh, mhz);
  if (m) {
    wlr_output_state_set_mode(state, m);
    return true;
  }
  wlr_output_state_set_custom_mode(state, mw, mh, mhz);
  if (!wlr_output_test_state(output, state)) {
    wlr_log(WLR_ERROR,
            "IPC output_set: custom mode %dx%d@%.3fHz rejected by backend; "
            "falling back to preferred mode",
            mw, mh, mhz / 1000.0);
    struct wlr_output_mode *pref = wlr_output_preferred_mode(output);
    if (!pref) return false;
    wlr_output_state_set_mode(state, pref);
  }
  return true;
}

static bool apply_ipc_output_set(struct modernwm_server *server, const char *args) {
  if (!server || !args || !args[0]) return false;
  char buf[512];
  modernwm_safe_copy(buf, sizeof(buf), args);
  char *savep = NULL;
  char *name = strtok_r(buf, " \t", &savep);
  if (!name || !name[0]) return false;

  struct modernwm_output *target = NULL;
  struct modernwm_output *it;
  wl_list_for_each(it, &server->outputs, link) {
    if (it->wlr_output && strcmp(it->wlr_output->name, name) == 0) {
      target = it;
      break;
    }
  }
  if (!target || !target->wlr_output) return false;

  struct wlr_output_state state;
  wlr_output_state_init(&state);
  bool want_pos = false;
  bool mode_ok = true;
  int px = 0, py = 0;

  for (char *tok = strtok_r(NULL, " \t", &savep); tok; tok = strtok_r(NULL, " \t", &savep)) {
    if (strcasecmp(tok, "enable") == 0 || strcasecmp(tok, "on") == 0) {
      wlr_output_state_set_enabled(&state, true);
    } else if (strcasecmp(tok, "disable") == 0 || strcasecmp(tok, "off") == 0) {
      wlr_output_state_set_enabled(&state, false);
    } else if (strncasecmp(tok, "scale=", 6) == 0) {
      char *sc_end = NULL;
      double sc = strtod(tok + 6, &sc_end);
      if (sc_end && sc_end != tok + 6 && *sc_end == '\0' &&
          sc >= 0.25 && sc <= 8.0) wlr_output_state_set_scale(&state, (float)sc);
    } else if (strncasecmp(tok, "transform=", 10) == 0) {
      enum wl_output_transform tr;
      if (parse_ipc_transform(tok + 10, &tr)) {
        wlr_output_state_set_transform(&state, tr);
      }
    } else if (strncasecmp(tok, "vrr=", 4) == 0) {
      const char *vv = tok + 4;
      bool vrr_on = (strcasecmp(vv, "on") == 0 || strcasecmp(vv, "true") == 0 ||
                     strcmp(vv, "1") == 0 || strcasecmp(vv, "yes") == 0);
      wlr_output_state_set_adaptive_sync_enabled(&state, vrr_on);
    } else if (strncasecmp(tok, "mode=", 5) == 0) {
      int mw = 0, mh = 0, mhz = 0;
      if (parse_ipc_mode_value(tok + 5, &mw, &mh, &mhz)) {
        if (!apply_ipc_mode_to_state(target->wlr_output, &state, mw, mh, mhz)) {
          mode_ok = false;
        }
      }
    } else if (strncasecmp(tok, "pos=", 4) == 0) {
      if (sscanf(tok + 4, "%d,%d", &px, &py) == 2 || sscanf(tok + 4, "%dx%d", &px, &py) == 2) {
        want_pos = true;
      }
    } else if (strchr(tok, 'x') != NULL || strchr(tok, 'X') != NULL) {
      int mw = 0, mh = 0, mhz = 0;
      if (parse_ipc_mode_value(tok, &mw, &mh, &mhz)) {
        if (!apply_ipc_mode_to_state(target->wlr_output, &state, mw, mh, mhz)) {
          mode_ok = false;
        }
      }
    } else {
      char *endp = NULL;
      double sc = strtod(tok, &endp);
      if (endp && endp != tok && *endp == '\0' && sc >= 0.25 && sc <= 8.0) {
        wlr_output_state_set_scale(&state, (float)sc);
      }
    }
  }

  /* A rejected custom mode with no preferred fallback must not be
   * committed (audit F8); other attributes in the same request are dropped
   * with it rather than applied against an untested mode. */
  bool ok = mode_ok && wlr_output_commit_state(target->wlr_output, &state);
  wlr_output_state_finish(&state);
  if (ok) {
    if (server->output_layout) {
      if (!target->wlr_output->enabled) {
        wlr_output_layout_remove(server->output_layout, target->wlr_output);
      } else {
        bool in_layout = (wlr_output_layout_get(server->output_layout, target->wlr_output) != NULL);
        if (want_pos || !in_layout) {
          struct wlr_output_layout_output *lo = want_pos
              ? wlr_output_layout_add(server->output_layout, target->wlr_output, px, py)
              : wlr_output_layout_add_auto(server->output_layout, target->wlr_output);
          if (lo && target->scene_output && server->scene_layout) {
            wlr_scene_output_layout_add_output(server->scene_layout, lo, target->scene_output);
          }
        }
      }
    }
    sync_all_outputs_geometry(server);
    arrange_layers(server);
    arrange_tiled_windows(server);
    sync_output_manager_config(server);
  }
  return ok;
}

typedef struct {
  char *buf;
  size_t cap;
  size_t len;
  bool overflow;
} IpcJsonBuf;

static void jb_append_raw(IpcJsonBuf *jb, const char *s) {
  if (!jb || !jb->buf || !s) return;
  if (jb->len + 1 >= jb->cap) {
    if (s[0] != '\0') jb->overflow = true;
    return;
  }
  size_t n = strlen(s);
  size_t avail = jb->cap - 1 - jb->len;
  if (n > avail) {
    jb->overflow = true;
    n = avail;
  }
  memcpy(jb->buf + jb->len, s, n);
  jb->len += n;
  jb->buf[jb->len] = '\0';
}

static void jb_append_ch(IpcJsonBuf *jb, char c) {
  if (!jb || !jb->buf) return;
  if (jb->len + 1 >= jb->cap) {
    jb->overflow = true;
    return;
  }
  jb->buf[jb->len++] = c;
  jb->buf[jb->len] = '\0';
}

static void jb_append_str(IpcJsonBuf *jb, const char *s) {
  jb_append_ch(jb, '"');
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      unsigned char c = *p;
      if (c == '"') jb_append_raw(jb, "\\\"");
      else if (c == '\\') jb_append_raw(jb, "\\\\");
      else if (c == '\b') jb_append_raw(jb, "\\b");
      else if (c == '\f') jb_append_raw(jb, "\\f");
      else if (c == '\n') jb_append_raw(jb, "\\n");
      else if (c == '\r') jb_append_raw(jb, "\\r");
      else if (c == '\t') jb_append_raw(jb, "\\t");
      else if (c < 0x20u) {
        char esc[8];
        snprintf(esc, sizeof(esc), "\\u%04x", (unsigned)c);
        jb_append_raw(jb, esc);
      } else {
        jb_append_ch(jb, (char)c);
      }
    }
  }
  jb_append_ch(jb, '"');
}

static void jb_kv_str(IpcJsonBuf *jb, bool *first, const char *k, const char *v) {
  if (!*first) jb_append_ch(jb, ',');
  *first = false;
  jb_append_str(jb, k);
  jb_append_ch(jb, ':');
  jb_append_str(jb, v ? v : "");
}

static void jb_kv_bool(IpcJsonBuf *jb, bool *first, const char *k, bool v) {
  if (!*first) jb_append_ch(jb, ',');
  *first = false;
  jb_append_str(jb, k);
  jb_append_raw(jb, v ? ":true" : ":false");
}

static void jb_kv_int(IpcJsonBuf *jb, bool *first, const char *k, int v) {
  char num[32];
  snprintf(num, sizeof(num), "%d", v);
  if (!*first) jb_append_ch(jb, ',');
  *first = false;
  jb_append_str(jb, k);
  jb_append_ch(jb, ':');
  jb_append_raw(jb, num);
}

static void jb_kv_u32(IpcJsonBuf *jb, bool *first, const char *k, uint32_t v) {
  char num[32];
  snprintf(num, sizeof(num), "%u", v);
  if (!*first) jb_append_ch(jb, ',');
  *first = false;
  jb_append_str(jb, k);
  jb_append_ch(jb, ':');
  jb_append_raw(jb, num);
}

static void jb_kv_double(IpcJsonBuf *jb, bool *first, const char *k, double v) {
  char num[48];
  if (!isfinite(v)) v = 0.0;
  snprintf(num, sizeof(num), "%.4g", v);
  if (!*first) jb_append_ch(jb, ',');
  *first = false;
  jb_append_str(jb, k);
  jb_append_ch(jb, ':');
  jb_append_raw(jb, num);
}

static bool json_extract_str_field(const char *json, const char *key,
                                   char *out, size_t cap) {
  return modernwm_json_extract_str(json, key, out, cap);
}

static bool json_extract_int_field(const char *json, const char *key, int *out) {
  return modernwm_json_extract_int(json, key, out);
}

/* Strict numeric parse: full-token match, bounds-checked. */
static bool parse_strict_long(const char *s, long *out, long lo, long hi) {
  if (!s || !*s) return false;
  while (*s == ' ' || *s == '\t') s++;
  if (!*s) return false;
  errno = 0;
  char *endp = NULL;
  long v = strtol(s, &endp, 10);
  if (errno != 0 || endp == s || !endp) return false;
  while (*endp == ' ' || *endp == '\t') endp++;
  if (*endp != '\0') return false;
  if (v < lo || v > hi) return false;
  *out = v;
  return true;
}

static void build_ipc_reply(struct modernwm_server *server, const char *req,
                            char *out, size_t out_sz) {
  if (!out || out_sz == 0) return;
  char cmd[640] = "";
  char json_wp_path[512] = "";
  bool has_json_wp_path = false;
  char json_wp_mode[32] = "";
  bool has_json_wp_mode = false;
  char json_wp_color[32] = "";
  bool has_json_wp_color = false;
  int json_ws_idx = -1;
  bool has_json_ws_idx = false;

  if (req && req[0]) {
    if (req[0] == '{') {
      if (!json_extract_str_field(req, "command", cmd, sizeof(cmd)) &&
          !json_extract_str_field(req, "type", cmd, sizeof(cmd))) {
        json_extract_str_field(req, "cmd", cmd, sizeof(cmd));
      }
      has_json_wp_path = json_extract_str_field(req, "path", json_wp_path, sizeof(json_wp_path));
      has_json_wp_mode = json_extract_str_field(req, "mode", json_wp_mode, sizeof(json_wp_mode));
      has_json_wp_color = json_extract_str_field(req, "color", json_wp_color, sizeof(json_wp_color));
      has_json_ws_idx = json_extract_int_field(req, "index", &json_ws_idx) ||
                        json_extract_int_field(req, "workspace", &json_ws_idx);
    }
    if (!cmd[0]) {
      snprintf(cmd, sizeof(cmd), "%.639s", req);
      size_t clen = strlen(cmd);
      while (clen > 0 && (cmd[clen - 1] == '\n' || cmd[clen - 1] == '\r' ||
                          cmd[clen - 1] == ' ' || cmd[clen - 1] == '\t')) {
        cmd[--clen] = '\0';
      }
    }
  }
  if (!cmd[0]) snprintf(cmd, sizeof(cmd), "get_version");

  char wp_color_hex[16];
  format_hex_rgb_u32(server->wallpaper_color, wp_color_hex, sizeof(wp_color_hex));

  IpcJsonBuf jb = {.buf = out, .cap = out_sz, .len = 0, .overflow = false};
  out[0] = '\0';
  bool first = true;
  jb_append_ch(&jb, '{');

  if (strcasecmp(cmd, "reload") == 0) {
    ensure_user_config_and_load(server, true);
    jb_kv_bool(&jb, &first, "ok", true);
    jb_kv_str(&jb, &first, "action", "reload");
  } else if (strcasecmp(cmd, "lock_session") == 0 || strcasecmp(cmd, "lock") == 0) {
    lock_session_now(server);
    jb_kv_bool(&jb, &first, "ok", true);
    jb_kv_str(&jb, &first, "action", "lock_session");
  } else if (strcasecmp(cmd, "cycle_layout") == 0) {
    cycle_tiling_layout(server);
    jb_kv_bool(&jb, &first, "ok", true);
    jb_kv_bool(&jb, &first, "autotile", server->autotile_enabled);
    jb_kv_str(&jb, &first, "layout", tiling_layout_str(server->tiling_layout));
  } else if (strncasecmp(cmd, "set_layout ", 11) == 0) {
    server->autotile_enabled = true;
    server->tiling_layout = parse_tiling_layout_str(cmd + 11);
    server->monocle_fullscreen = false;
    arrange_tiled_windows(server);
    wake_compositor_loop(server);
    jb_kv_bool(&jb, &first, "ok", true);
    jb_kv_str(&jb, &first, "layout", tiling_layout_str(server->tiling_layout));
  } else if (strcasecmp(cmd, "set_wallpaper") == 0 || strncasecmp(cmd, "set_wallpaper ", 14) == 0) {
    char wp_path[512] = "";
    const char *path_arg = NULL;
    ModernwmWallpaperMode wp_mode = server->wallpaper_mode;
    bool set_mode = false;
    uint32_t wp_col = server->wallpaper_color;
    bool set_col = false;
    if (strncasecmp(cmd, "set_wallpaper ", 14) == 0) {
      parse_set_wallpaper_args(cmd + 14, wp_path, sizeof(wp_path), &wp_mode, &set_mode);
      path_arg = wp_path;
    } else {
      if (has_json_wp_path) path_arg = json_wp_path;
      if (has_json_wp_mode && is_valid_wallpaper_mode_token(json_wp_mode)) {
        wp_mode = modernwm_parse_wallpaper_mode(json_wp_mode);
        set_mode = true;
      }
      if (has_json_wp_color) {
        if (!json_wp_color[0] || strcasecmp(json_wp_color, "none") == 0) {
          wp_col = 0;
          set_col = true;
        } else if (parse_hex_argb(json_wp_color, &wp_col)) {
          set_col = true;
        }
      }
    }
    set_wallpaper_config(server, path_arg, wp_mode, set_mode, wp_col, set_col);
    format_hex_rgb_u32(server->wallpaper_color, wp_color_hex, sizeof(wp_color_hex));
    jb_kv_bool(&jb, &first, "ok", true);
    jb_kv_str(&jb, &first, "path", server->wallpaper_path);
    jb_kv_str(&jb, &first, "mode", modernwm_wallpaper_mode_str(server->wallpaper_mode));
    jb_kv_str(&jb, &first, "color", wp_color_hex);
  } else if (strncasecmp(cmd, "set_wallpaper_mode ", 19) == 0) {
    const char *marg = cmd + 19;
    while (*marg == ' ' || *marg == '\t') marg++;
    bool ok = is_valid_wallpaper_mode_token(marg);
    if (ok) set_wallpaper_config(server, NULL, modernwm_parse_wallpaper_mode(marg), true, 0, false);
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_str(&jb, &first, "mode", modernwm_wallpaper_mode_str(server->wallpaper_mode));
  } else if (strncasecmp(cmd, "set_wallpaper_color ", 20) == 0) {
    const char *carg = cmd + 20;
    while (*carg == ' ' || *carg == '\t') carg++;
    uint32_t col = 0;
    bool ok = false;
    if (!carg[0] || strcasecmp(carg, "none") == 0 || strcasecmp(carg, "default") == 0) {
      set_wallpaper_config(server, NULL, server->wallpaper_mode, false, 0, true);
      ok = true;
    } else if (parse_hex_argb(carg, &col)) {
      set_wallpaper_config(server, NULL, server->wallpaper_mode, false, col, true);
      ok = true;
    }
    format_hex_rgb_u32(server->wallpaper_color, wp_color_hex, sizeof(wp_color_hex));
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_str(&jb, &first, "color", wp_color_hex);
  } else if (strcasecmp(cmd, "get_wallpaper") == 0) {
    jb_kv_str(&jb, &first, "path", server->wallpaper_path);
    jb_kv_str(&jb, &first, "mode", modernwm_wallpaper_mode_str(server->wallpaper_mode));
    jb_kv_str(&jb, &first, "color", wp_color_hex);
    jb_kv_bool(&jb, &first, "loaded", server->wallpaper_src_valid);
  } else if (strncasecmp(cmd, "switch_workspace ", 17) == 0 ||
             strncasecmp(cmd, "switch_system ", 14) == 0 ||
             (strcasecmp(cmd, "switch_workspace") == 0 && has_json_ws_idx)) {
    int idx = has_json_ws_idx ? json_ws_idx : -1;
    if (!has_json_ws_idx) {
      long parsed = -1;
      const char *num = strncasecmp(cmd, "switch_workspace ", 17) == 0 ? cmd + 17 : cmd + 14;
      if (parse_strict_long(num, &parsed, 0, server->workspace_count - 1)) idx = (int)parsed;
    }
    bool ok = (idx >= 0 && idx < server->workspace_count);
    if (ok) switch_to_workspace(server, idx);
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_int(&jb, &first, "active", server->active_workspace_idx);
  } else if (strcasecmp(cmd, "exit") == 0) {
    jb_kv_bool(&jb, &first, "ok", true);
    wl_display_terminate(server->wl_display);
  } else if (strncasecmp(cmd, "exec ", 5) == 0) {
    const char *ecmd = cmd + 5;
    while (*ecmd == ' ' || *ecmd == '\t') ecmd++;
    /* Audit F4: IPC `exec` is argv-form only. spawn_command() would route
     * shell metacharacters (pipes, redirection, $(), globs, ...) to
     * `/bin/sh -c`; over IPC that makes any token holder a shell, which is
     * more than every in-tree caller needs: modernwm-launcher shell-quotes
     * argv tokens before sending, mmenu sends bare program names or a
     * quoted home path, and .desktop Exec strings are argv-shaped. A
     * metachar-bearing command is refused (ok:false, fail-closed for the
     * launcher/menu fallbacks) instead of being silently shell-expanded.
     * Compositor-internal spawns (keybinds, config commands) are unaffected
     * and keep their existing spawn_command() semantics. */
    bool ok = (ecmd[0] != '\0') && !mwm_cmd_needs_shell(ecmd);
    if (ecmd[0] != '\0' && !ok) {
      wlr_log(WLR_ERROR, "Rejected IPC exec with shell metacharacters (argv form required)");
    }
    if (ok) spawn_in_active_workspace(server, ecmd);
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_str(&jb, &first, "action", "exec");
  } else if (strcasecmp(cmd, "sandbox_clipboard_paste") == 0) {
    bool ok = (server->active_workspace_idx >= 0 &&
               server->active_workspace_idx < server->workspace_count &&
               server->workspaces[server->active_workspace_idx].sandbox.mode != MWM_SANDBOX_OFF);
    if (ok) server->allow_oneway_paste_once = true;
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_int(&jb, &first, "workspace", server->active_workspace_idx);
  } else if (strcasecmp(cmd, "output_save") == 0) {
    bool ok = mwm_save_outputs_config(server);
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_str(&jb, &first, "action", "output_save");
  } else if (strncasecmp(cmd, "output_set ", 11) == 0) {
    bool ok = apply_ipc_output_set(server, cmd + 11);
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_str(&jb, &first, "action", "output_set");
  } else if (strcasecmp(cmd, "backlight") == 0 || strncasecmp(cmd, "backlight ", 10) == 0) {
    const char *arg = (cmd[9] == ' ') ? cmd + 10 : "get";
    while (*arg == ' ' || *arg == '\t') arg++;
    MwmBacklightInfo binfo;
    memset(&binfo, 0, sizeof(binfo));
    MwmErr berr = MWM_OK;
    long pct = 0, delta = 0;
    if (strncasecmp(arg, "set ", 4) == 0) {
      if (parse_strict_long(arg + 4, &pct, 0, 100)) berr = mwm_backlight_set_pct(NULL, (int)pct, &binfo);
      else berr = MWM_ERR_INVALID_ARG;
    } else if (strncasecmp(arg, "step ", 5) == 0) {
      if (parse_strict_long(arg + 5, &delta, -100, 100)) berr = mwm_backlight_adjust(NULL, (int)delta, &binfo);
      else berr = MWM_ERR_INVALID_ARG;
    } else if (arg[0] == '+' || arg[0] == '-') {
      if (parse_strict_long(arg, &delta, -100, 100)) berr = mwm_backlight_adjust(NULL, (int)delta, &binfo);
      else berr = MWM_ERR_INVALID_ARG;
    } else if (isdigit((unsigned char)arg[0])) {
      if (parse_strict_long(arg, &pct, 0, 100)) berr = mwm_backlight_set_pct(NULL, (int)pct, &binfo);
      else berr = MWM_ERR_INVALID_ARG;
    } else {
      berr = mwm_backlight_probe(NULL, &binfo);
    }
    jb_kv_bool(&jb, &first, "ok", berr == MWM_OK);
    jb_kv_int(&jb, &first, "percent", binfo.percent);
  } else if (strcasecmp(cmd, "media") == 0 || strncasecmp(cmd, "media ", 6) == 0) {
    const char *act = (cmd[5] == ' ') ? cmd + 6 : "play-pause";
    while (*act == ' ' || *act == '\t') act++;
    if (!act[0]) act = "play-pause";
    MwmMprisAction ma = MWM_MPRIS_PLAY_PAUSE;
    if (strcasecmp(act, "next") == 0) ma = MWM_MPRIS_NEXT;
    else if (strcasecmp(act, "previous") == 0 || strcasecmp(act, "prev") == 0) ma = MWM_MPRIS_PREVIOUS;
    else if (strcasecmp(act, "stop") == 0) ma = MWM_MPRIS_STOP;
    char player[128] = "";
    MwmErr merr = mwm_mpris_send(ma, player, sizeof(player));
    jb_kv_bool(&jb, &first, "ok", merr == MWM_OK);
    jb_kv_str(&jb, &first, "action", act);
    if (player[0]) jb_kv_str(&jb, &first, "player", player);
  } else if (strcasecmp(cmd, "screenshot") == 0 || strncasecmp(cmd, "screenshot ", 11) == 0) {
    const char *mode = (cmd[10] == ' ') ? cmd + 11 : "full";
    while (*mode == ' ' || *mode == '\t') mode++;
    if (!mode[0]) mode = "full";
    char mshot_bin[512];
    bool ok = resolve_sibling_or_path_bin("mshot", mshot_bin, sizeof(mshot_bin));
    if (ok) {
      const char *flag = "--full";
      if (strcasecmp(mode, "region") == 0) flag = "--region";
      else if (strcasecmp(mode, "window") == 0) flag = "--window";
      char *argv[] = { mshot_bin, (char *)flag, "--copy", NULL };
      spawn_exec_argv(mshot_bin, argv);
    }
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_str(&jb, &first, "mode", mode);
  } else if (strncasecmp(cmd, "workspace_sandbox ", 18) == 0) {
    char sbuf[256];
    modernwm_safe_copy(sbuf, sizeof(sbuf), cmd + 18);
    char *sp = NULL;
    char *t_idx = strtok_r(sbuf, " \t", &sp);
    char *t_mode = strtok_r(NULL, " \t", &sp);
    int ws_idx = server->active_workspace_idx;
    if (t_idx) {
      long parsed = ws_idx;
      if (parse_strict_long(t_idx, &parsed, 0, server->workspace_count - 1)) ws_idx = (int)parsed;
      else ws_idx = -1;
    }
    MwmSandboxMode smode = t_mode ? mwm_sandbox_parse_mode(t_mode) : MWM_SANDBOX_EPHEMERAL;
    bool net_en = false, gpu_en = false, audio_en = false;
    MwmSandboxClipboard clip = MWM_CLIP_ISOLATED;
    for (char *tok = strtok_r(NULL, " \t", &sp); tok; tok = strtok_r(NULL, " \t", &sp)) {
      if (strncasecmp(tok, "net=", 4) == 0) net_en = (strcmp(tok + 4, "1") == 0 || strcasecmp(tok + 4, "true") == 0);
      else if (strncasecmp(tok, "gpu=", 4) == 0) gpu_en = (strcmp(tok + 4, "1") == 0 || strcasecmp(tok + 4, "true") == 0);
      else if (strncasecmp(tok, "audio=", 6) == 0) audio_en = (strcmp(tok + 6, "1") == 0 || strcasecmp(tok + 6, "true") == 0);
      else if (strncasecmp(tok, "clipboard=", 10) == 0) clip = mwm_sandbox_parse_clipboard(tok + 10);
    }
    bool ok = mwm_workspace_set_sandbox(server, ws_idx, smode, net_en, gpu_en, audio_en, clip);
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_int(&jb, &first, "workspace", ws_idx);
    jb_kv_str(&jb, &first, "mode", mwm_sandbox_mode_str(smode));
  } else if (strncasecmp(cmd, "sandbox_wipe ", 13) == 0) {
    long ws_idx = -1;
    bool wok = parse_strict_long(cmd + 13, &ws_idx, 0, server->workspace_count - 1);
    bool ok = wok && mwm_workspace_wipe_sandbox(server, (int)ws_idx);
    if (!wok) ws_idx = -1;
    jb_kv_bool(&jb, &first, "ok", ok);
    jb_kv_int(&jb, &first, "workspace", (int)ws_idx);
  } else if (strcasecmp(cmd, "get_outputs") == 0 || strcasecmp(cmd, "outputs") == 0) {
    jb_append_raw(&jb, "\"outputs\":[");
    bool ofirst = true;
    struct modernwm_output *outp;
    wl_list_for_each(outp, &server->outputs, link) {
      if (!outp->wlr_output) continue;
      if (!ofirst) jb_append_ch(&jb, ',');
      ofirst = false;
      const struct modernwm_output_config *ocfg =
          find_output_config(server, outp->wlr_output->name);
      const char *icc = (ocfg && ocfg->icc_profile[0]) ? ocfg->icc_profile : server->icc_profile_name;
      bool f2 = true;
      jb_append_ch(&jb, '{');
      jb_kv_str(&jb, &f2, "name", outp->wlr_output->name);
      jb_kv_bool(&jb, &f2, "enabled", outp->wlr_output->enabled);
      jb_kv_double(&jb, &f2, "scale", outp->scale);
      jb_kv_int(&jb, &f2, "x", outp->geometry.x);
      jb_kv_int(&jb, &f2, "y", outp->geometry.y);
      jb_kv_int(&jb, &f2, "width", outp->geometry.width);
      jb_kv_int(&jb, &f2, "height", outp->geometry.height);
      jb_kv_int(&jb, &f2, "refresh_mhz", outp->wlr_output->refresh);
      jb_kv_str(&jb, &f2, "transform", output_transform_str(outp->wlr_output->transform));
      jb_kv_bool(&jb, &f2, "vrr",
                 outp->wlr_output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED);
      jb_kv_str(&jb, &f2, "make", outp->wlr_output->make ? outp->wlr_output->make : "");
      jb_kv_str(&jb, &f2, "model", outp->wlr_output->model ? outp->wlr_output->model : "");
      jb_kv_str(&jb, &f2, "icc_profile", icc ? icc : "");
      jb_kv_int(&jb, &f2, "usable_width", outp->usable_area.width);
      jb_kv_int(&jb, &f2, "usable_height", outp->usable_area.height);
      jb_append_raw(&jb, ",\"modes\":[");
      bool mfirst = true;
      struct wlr_output_mode *m;
      wl_list_for_each(m, &outp->wlr_output->modes, link) {
        if (!mfirst) jb_append_ch(&jb, ',');
        mfirst = false;
        bool f3 = true;
        jb_append_ch(&jb, '{');
        jb_kv_int(&jb, &f3, "width", m->width);
        jb_kv_int(&jb, &f3, "height", m->height);
        jb_kv_int(&jb, &f3, "refresh_mhz", m->refresh);
        jb_kv_bool(&jb, &f3, "preferred", m->preferred);
        jb_append_ch(&jb, '}');
      }
      jb_append_ch(&jb, ']');
      jb_append_ch(&jb, '}');
    }
    jb_append_ch(&jb, ']');
  } else if (strcasecmp(cmd, "get_workspaces") == 0) {
    jb_append_raw(&jb, "\"workspaces\":[");
    for (int i = 0; i < server->workspace_count; i++) {
      const struct modernwm_workspace *w = &server->workspaces[i];
      int wcnt = count_workspace_windows(server, i);
      if (i > 0) jb_append_ch(&jb, ',');
      bool f2 = true;
      jb_append_ch(&jb, '{');
      jb_kv_int(&jb, &f2, "index", i);
      jb_kv_str(&jb, &f2, "id", w->id);
      jb_kv_str(&jb, &f2, "name", w->name);
      jb_kv_bool(&jb, &f2, "active", i == server->active_workspace_idx);
      jb_kv_int(&jb, &f2, "windows", wcnt);
      jb_kv_str(&jb, &f2, "sandbox_mode", mwm_sandbox_mode_str(w->sandbox.mode));
      jb_kv_bool(&jb, &f2, "sandbox_net", w->sandbox.net_enabled);
      jb_kv_str(&jb, &f2, "sandbox_clipboard", mwm_sandbox_clipboard_str(w->sandbox.clipboard));
      jb_append_ch(&jb, '}');
    }
    jb_append_ch(&jb, ']');
  } else if (strcasecmp(cmd, "get_windows") == 0 || strcasecmp(cmd, "get_tree") == 0) {
    jb_append_raw(&jb, "\"windows\":[");
    bool wfirst = true;
    struct modernwm_window *p;
    wl_list_for_each(p, &server->windows, link) {
      if (!p->mapped) continue;
      if (!wfirst) jb_append_ch(&jb, ',');
      wfirst = false;
      bool f2 = true;
      jb_append_ch(&jb, '{');
      jb_kv_str(&jb, &f2, "app_id", window_app_id(p));
      jb_kv_str(&jb, &f2, "title", p->title);
      jb_kv_bool(&jb, &f2, "xwayland", p->is_xwayland);
      jb_kv_bool(&jb, &f2, "floating", p->is_floating);
      jb_kv_bool(&jb, &f2, "focused", p == server->focused_window);
      jb_kv_bool(&jb, &f2, "sandboxed", p->is_sandboxed);
      jb_kv_int(&jb, &f2, "workspace", p->workspace_idx);
      jb_kv_int(&jb, &f2, "x", p->tile_x);
      jb_kv_int(&jb, &f2, "y", p->tile_y);
      jb_kv_int(&jb, &f2, "width", p->tile_w);
      jb_kv_int(&jb, &f2, "height", p->tile_h);
      jb_append_ch(&jb, '}');
    }
    jb_append_ch(&jb, ']');
  } else if (strcasecmp(cmd, "get_config") == 0) {
    jb_kv_str(&jb, &first, "renderer_configured", server->renderer_backend);
    jb_kv_str(&jb, &first, "renderer_active", server->detected_renderer);
    jb_kv_str(&jb, &first, "icc_profile", server->icc_profile_name);
    jb_kv_bool(&jb, &first, "autotile", server->autotile_enabled);
    jb_kv_str(&jb, &first, "layout", tiling_layout_str(server->tiling_layout));
    jb_kv_int(&jb, &first, "gaps_in", server->gaps_in);
    jb_kv_int(&jb, &first, "gaps_out", server->gaps_out);
    jb_kv_double(&jb, &first, "spiral_ratio", server->spiral_ratio);
    jb_kv_bool(&jb, &first, "smart_gaps", server->smart_gaps);
    jb_kv_int(&jb, &first, "window_rules", server->deco_rule_count);
    jb_kv_int(&jb, &first, "workspace_count", server->workspace_count);
    jb_kv_int(&jb, &first, "idle_lock_timeout", server->idle_lock_timeout_sec);
    jb_kv_bool(&jb, &first, "idle_respect_inhibitors", server->idle_respect_inhibitors);
    jb_kv_bool(&jb, &first, "idle_lock_on_lid_close", server->idle_lock_on_lid_close);
    jb_kv_str(&jb, &first, "lock_command", server->lock_command);
    jb_kv_str(&jb, &first, "polkit_agent", server->polkit_agent_cmd);
    jb_kv_str(&jb, &first, "secret_service", server->secret_service_cmd);
    jb_kv_bool(&jb, &first, "keyring_lock_with_mlock", server->keyring_lock_with_mlock);
    jb_kv_str(&jb, &first, "wallpaper_path", server->wallpaper_path);
    jb_kv_str(&jb, &first, "wallpaper_mode", modernwm_wallpaper_mode_str(server->wallpaper_mode));
    jb_kv_str(&jb, &first, "wallpaper_color", wp_color_hex);
    jb_kv_str(&jb, &first, "border_style", border_style_str(server->deco_border_style));
    jb_kv_int(&jb, &first, "border_size", server->deco_border_size);
    jb_kv_int(&jb, &first, "border_angle", server->deco_border_angle);
    jb_kv_int(&jb, &first, "rounding", server->deco_rounding);
    jb_kv_bool(&jb, &first, "status_bar_floating", server->status_bar_floating);
    jb_kv_bool(&jb, &first, "status_bar_bottom", server->status_bar_bottom);
    jb_kv_u32(&jb, &first, "pal_void", server->pal_void);
    jb_kv_u32(&jb, &first, "pal_surface", server->pal_surface);
    jb_kv_u32(&jb, &first, "pal_panel", server->pal_panel);
    jb_kv_u32(&jb, &first, "pal_border", server->pal_border);
    jb_kv_u32(&jb, &first, "pal_accent", server->pal_accent);
    jb_kv_u32(&jb, &first, "pal_secondary", server->pal_secondary);
    jb_kv_u32(&jb, &first, "pal_text", server->pal_text);
    jb_kv_u32(&jb, &first, "pal_muted", server->pal_muted);
  } else {
    jb_kv_str(&jb, &first, "compositor", "modernwm");
    jb_kv_str(&jb, &first, "version", MODERNWM_VERSION);
    jb_kv_str(&jb, &first, "renderer", server->detected_renderer[0] ? server->detected_renderer : "unknown");
    jb_kv_str(&jb, &first, "icc_profile", server->icc_profile_name);
#ifdef MODERNWM_HAS_LCMS2
    jb_kv_bool(&jb, &first, "lcms2", server->lcms_transform != NULL);
#else
    jb_kv_bool(&jb, &first, "lcms2", false);
#endif
    jb_kv_bool(&jb, &first, "posix_regex", true);
    jb_kv_bool(&jb, &first, "native_img", true);
#ifdef MODERNWM_HAS_CAIRO_PANGO
    jb_kv_bool(&jb, &first, "cairo_pango", true);
#else
    jb_kv_bool(&jb, &first, "cairo_pango", false);
#endif
#ifdef MODERNWM_HAS_XWAYLAND
    jb_kv_bool(&jb, &first, "xwayland", server->xwayland != NULL);
#else
    jb_kv_bool(&jb, &first, "xwayland", false);
#endif
  }

  jb_append_raw(&jb, "}\n");
  if (jb.overflow) {
    snprintf(out, out_sz, "{\"ok\":false,\"error\":\"response_too_large\"}\n");
  }
}

/* Asynchronous per-connection IPC. Accepted sockets are non-blocking and
 * serviced via per-connection wl_event_loop_add_fd handlers; no blocking
 * reads/writes or timeouts run on the compositor thread. */
#define IPC_MAX_CONNS 32
#define IPC_REQ_CAP 1024

struct ipc_conn {
  int fd;
  struct modernwm_server *server;
  struct wl_event_source *src;
  struct wl_event_source *wsrc;
  char req[IPC_REQ_CAP];
  size_t req_len;
  bool responded;
  char *reply;
  size_t reply_len;
  size_t reply_off;
};

static int g_ipc_active_conns = 0;

static char *build_ipc_reply_dynamic(struct modernwm_server *server, const char *req) {
  size_t cap = 16384;
  for (;;) {
    char *buf = malloc(cap);
    if (!buf) return NULL;
    build_ipc_reply(server, req, buf, cap);
    if (!strstr(buf, "\"response_too_large\"")) return buf;
    free(buf);
    if (cap >= (size_t)4 * 1024 * 1024) {
      return strdup("{\"ok\":false,\"error\":\"response_too_large\"}\n");
    }
    cap *= 2;
  }
}

static void ipc_conn_close(struct ipc_conn *conn) {
  if (!conn) return;
  if (conn->src) { wl_event_source_remove(conn->src); conn->src = NULL; }
  if (conn->wsrc) { wl_event_source_remove(conn->wsrc); conn->wsrc = NULL; }
  if (conn->fd >= 0) { close(conn->fd); conn->fd = -1; }
  free(conn->reply);
  free(conn);
  if (g_ipc_active_conns > 0) g_ipc_active_conns--;
}

static int ipc_conn_writable(int fd, uint32_t mask, void *data);

static void ipc_conn_start_reply(struct ipc_conn *conn) {
  if (conn->responded) return;
  conn->responded = true;
  conn->req[conn->req_len < sizeof(conn->req) ? conn->req_len : sizeof(conn->req) - 1] = '\0';
  /* Audit F4: per-session token auth. The one-request-per-connection framing
   * carries the token as a "MWM1 <token> " prefix on the request line (see
   * mwm_ipc_proto.h). Verify (constant-time) and strip it here -- the single
   * choke point every dispatch path (normal read, EOF, HUP drain) funnels
   * through -- and close without dispatching on any mismatch. Empty/zeroed
   * server token (IPC initialised fail-closed) also rejects here. Liveness
   * probes that connect and close without sending never reach this path
   * with req_len > 0 and remain harmless. */
  {
    size_t vlen = conn->req_len;
    if (mwm_ipc_verify_authed_request(conn->req, &vlen, conn->server->ipc_token) != MWM_OK) {
      wlr_log(WLR_ERROR, "Rejected IPC request: missing or invalid auth token");
      ipc_conn_close(conn);
      return;
    }
    conn->req_len = vlen;
  }
  conn->reply = build_ipc_reply_dynamic(conn->server, conn->req);
  if (!conn->reply) {
    static const char oom[] = "{\"ok\":false,\"error\":\"oom\"}\n";
    conn->reply = strdup(oom);
  }
  conn->reply_len = conn->reply ? strlen(conn->reply) : 0;
  conn->reply_off = 0;
  /* drain readable; switch to writable */
  if (conn->src) { wl_event_source_remove(conn->src); conn->src = NULL; }
  if (conn->reply_len == 0) { ipc_conn_close(conn); return; }
  conn->wsrc = wl_event_loop_add_fd(conn->server->event_loop, conn->fd,
                                    WL_EVENT_WRITABLE, ipc_conn_writable, conn);
  if (!conn->wsrc) {
    ipc_conn_close(conn);
    return;
  }
  /* Try immediate write as well. */
  ipc_conn_writable(conn->fd, WL_EVENT_WRITABLE, conn);
}

static int ipc_conn_writable(int fd, uint32_t mask, void *data) {
  struct ipc_conn *conn = data;
  (void)mask;
  while (conn->reply_off < conn->reply_len) {
    ssize_t n = send(conn->fd, conn->reply + conn->reply_off,
                     conn->reply_len - conn->reply_off, MSG_NOSIGNAL);
    if (n < 0 && errno == ENOTSOCK) n = write(conn->fd, conn->reply + conn->reply_off, conn->reply_len - conn->reply_off);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) return 0; /* wait for writable */
      ipc_conn_close(conn);
      return 0;
    }
    conn->reply_off += (size_t)n;
  }
  ipc_conn_close(conn);
  return 0;
}

static int ipc_conn_readable(int fd, uint32_t mask, void *data) {
  struct ipc_conn *conn = data;
  if (conn->responded) return 0;
  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
    /* Peer closed, possibly right after queueing a complete fire-and-forget
     * request (e.g. the config GUI's "reload\n" with no reply wait). EPOLLHUP
     * can arrive with those bytes still unread in the socket buffer, so drain
     * them first -- closing here would silently discard the command. */
    for (;;) {
      if (conn->req_len + 1 >= sizeof(conn->req)) break;
      ssize_t n = read(conn->fd, conn->req + conn->req_len,
                       sizeof(conn->req) - 1 - conn->req_len);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      conn->req_len += (size_t)n;
      if (memchr(conn->req + conn->req_len - (size_t)n, '\n', (size_t)n)) break;
    }
    if (conn->req_len > 0) ipc_conn_start_reply(conn);
    else ipc_conn_close(conn);
    return 0;
  }
  for (;;) {
    if (conn->req_len + 1 >= sizeof(conn->req)) { ipc_conn_start_reply(conn); return 0; }
    ssize_t n = read(conn->fd, conn->req + conn->req_len, sizeof(conn->req) - 1 - conn->req_len);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      ipc_conn_close(conn);
      return 0;
    }
    if (n == 0) {
      /* EOF: process request */
      if (conn->req_len > 0) ipc_conn_start_reply(conn);
      else ipc_conn_close(conn);
      return 0;
    }
    conn->req_len += (size_t)n;
    if (memchr(conn->req + conn->req_len - (size_t)n, '\n', (size_t)n)) {
      ipc_conn_start_reply(conn);
      return 0;
    }
  }
  return 0;
}

static int handle_ipc_readable(int fd, uint32_t mask, void *data) {
  (void)mask;
  struct modernwm_server *server = data;
  uid_t expected_uid = getuid();
  for (;;) {
    int cfd = accept4(fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (cfd < 0) {
      if (errno == EINTR) continue;
      break; /* EAGAIN/EWOULDBLOCK or error */
    }
    if (g_ipc_active_conns >= IPC_MAX_CONNS) {
      const char *denied = "{\"ok\":false,\"error\":\"too_many_connections\"}\n";
      write_all_fd(cfd, denied, strlen(denied));
      close(cfd);
      continue;
    }

    pid_t peer_pid = -1;
    if (mwm_ipc_verify_peer_uid(cfd, expected_uid, &peer_pid) != MWM_OK ||
        peer_pid <= 0 ||
        mwm_pid_in_foreign_user_ns(peer_pid)) {
      wlr_log(WLR_ERROR, "Rejected IPC connection from unauthorized/sandboxed peer (pid=%ld)", (long)peer_pid);
      const char *denied = "{\"ok\":false,\"error\":\"permission_denied\"}\n";
      write_all_fd(cfd, denied, strlen(denied));
      close(cfd);
      continue;
    }

    struct ipc_conn *conn = calloc(1, sizeof(*conn));
    if (!conn) { close(cfd); continue; }
    conn->fd = cfd;
    conn->server = server;
    conn->src = wl_event_loop_add_fd(server->event_loop, cfd,
                                     WL_EVENT_READABLE, ipc_conn_readable, conn);
    if (!conn->src) { close(cfd); free(conn); continue; }
    g_ipc_active_conns++;
  }
  return 0;
}

/* Audit F4: generate the per-session IPC token and persist it 0600 next to
 * the socket (path derived from the socket path: modernwm-ipc-<pid>.sock ->
 * modernwm-ipc-<pid>.token). XDG_RUNTIME_DIR ownership was just verified, so
 * unlinking a stale token from a previous crashed instance is safe here.
 * Returns false on any failure: the caller must then refuse to bind the IPC
 * socket at all (fail closed -- no unauthenticated IPC, ever). */
static bool create_ipc_token_file(struct modernwm_server *server) {
  server->ipc_token[0] = '\0';
  server->ipc_token_path[0] = '\0';
  if (mwm_ipc_token_generate(server->ipc_token, sizeof(server->ipc_token)) != MWM_OK) {
    wlr_log(WLR_ERROR, "IPC token generation failed (getrandom); refusing IPC socket");
    return false;
  }
  /* The server always uses the sibling path (it built ipc_sock_path itself);
   * MODERNWM_IPC_TOKEN_FILE is a client-side override only, so a stray
   * inherited environment variable cannot redirect the token at startup. */
  {
    size_t slen = strlen(server->ipc_sock_path);
    const char *suffix = ".sock";
    size_t suffix_len = strlen(suffix);
    if (slen <= suffix_len || strcmp(server->ipc_sock_path + slen - suffix_len, suffix) != 0) {
      wlr_log(WLR_ERROR, "Unexpected IPC socket path shape; refusing IPC socket");
      return false;
    }
    size_t base_len = slen - suffix_len;
    if (base_len + strlen(".token") + 1 > sizeof(server->ipc_token_path)) {
      wlr_log(WLR_ERROR, "IPC token path too long; refusing IPC socket");
      return false;
    }
    memcpy(server->ipc_token_path, server->ipc_sock_path, base_len);
    memcpy(server->ipc_token_path + base_len, ".token", strlen(".token") + 1);
  }
  unlink(server->ipc_token_path); /* stale file from a dead instance */
  int tfd = open(server->ipc_token_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (tfd < 0) {
    wlr_log(WLR_ERROR, "Cannot create IPC token file %s: %s; refusing IPC socket",
            server->ipc_token_path, strerror(errno));
    return false;
  }
  if (fchmod(tfd, 0600) != 0) {
    wlr_log(WLR_ERROR, "Cannot chmod IPC token file: %s; refusing IPC socket", strerror(errno));
    close(tfd);
    unlink(server->ipc_token_path);
    return false;
  }
  char line[MWM_IPC_TOKEN_HEX_LEN + 2];
  snprintf(line, sizeof(line), "%s\n", server->ipc_token);
  size_t llen = strlen(line);
  size_t off = 0;
  bool wrote = true;
  while (off < llen) {
    ssize_t n = write(tfd, line + off, llen - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      wrote = false;
      break;
    }
    off += (size_t)n;
  }
  if (close(tfd) != 0) wrote = false;
  if (!wrote) {
    wlr_log(WLR_ERROR, "Cannot write IPC token file; refusing IPC socket");
    unlink(server->ipc_token_path);
    return false;
  }
  setenv("MODERNWM_IPC_TOKEN_FILE", server->ipc_token_path, true);
  return true;
}

void init_ipc_socket(struct modernwm_server *server) {
  server->ipc_fd = -1;
  const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
  if (!runtime_dir || !runtime_dir[0]) {
    /* No world-writable /tmp fallback: refuse to bind IPC without a private
     * per-UID runtime directory. */
    wlr_log(WLR_ERROR, "XDG_RUNTIME_DIR unset; refusing to bind IPC socket");
    return;
  }
  /* Verify runtime dir ownership before binding inside it. */
  struct stat rt_st;
  if (lstat(runtime_dir, &rt_st) != 0 || !S_ISDIR(rt_st.st_mode) ||
      rt_st.st_uid != geteuid()) {
    wlr_log(WLR_ERROR, "XDG_RUNTIME_DIR not a user-owned directory; refusing IPC");
    return;
  }
  snprintf(server->ipc_sock_path, sizeof(server->ipc_sock_path),
           "%s/modernwm-ipc-%ld.sock", runtime_dir, (long)getpid());
  unlink(server->ipc_sock_path);

  /* Token first: if it cannot be created, no socket is bound (fail closed). */
  if (!create_ipc_token_file(server)) {
    server->ipc_sock_path[0] = '\0';
    return;
  }

  int sfd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (sfd < 0) return;
  int flags = fcntl(sfd, F_GETFL, 0);
  if (flags >= 0) fcntl(sfd, F_SETFL, flags | O_NONBLOCK);
  int fd_flags = fcntl(sfd, F_GETFD, 0);
  if (fd_flags >= 0) fcntl(sfd, F_SETFD, fd_flags | FD_CLOEXEC);

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(server->ipc_sock_path) >= sizeof(addr.sun_path)) {
    close(sfd);
    return;
  }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%.107s", server->ipc_sock_path);
  mode_t old_umask = umask(0077);
  int bind_rc = bind(sfd, (struct sockaddr *)&addr, sizeof(addr));
  umask(old_umask);
  if (bind_rc < 0 || chmod(server->ipc_sock_path, 0600) < 0 || listen(sfd, 16) < 0) {
    close(sfd);
    unlink(server->ipc_sock_path);
    server->ipc_sock_path[0] = '\0';
    if (server->ipc_token_path[0]) {
      unlink(server->ipc_token_path);
      server->ipc_token_path[0] = '\0';
    }
    memset(server->ipc_token, 0, sizeof(server->ipc_token));
    return;
  }
  server->ipc_fd = sfd;
  server->ipc_event = wl_event_loop_add_fd(server->event_loop, sfd,
                                           WL_EVENT_READABLE, handle_ipc_readable, server);
  setenv("MODERNWM_IPC_SOCK", server->ipc_sock_path, true);
  wlr_log(WLR_INFO, "ModernWM IPC socket listening at %s", server->ipc_sock_path);
}

void cleanup_ipc_socket(struct modernwm_server *server) {
  if (!server) return;
  if (server->ipc_event) {
    wl_event_source_remove(server->ipc_event);
    server->ipc_event = NULL;
  }
  if (server->ipc_fd >= 0) {
    close(server->ipc_fd);
    server->ipc_fd = -1;
  }
  if (server->ipc_sock_path[0]) {
    unlink(server->ipc_sock_path);
    server->ipc_sock_path[0] = '\0';
  }
  if (server->ipc_token_path[0]) {
    unlink(server->ipc_token_path);
    server->ipc_token_path[0] = '\0';
  }
  memset(server->ipc_token, 0, sizeof(server->ipc_token));
}

