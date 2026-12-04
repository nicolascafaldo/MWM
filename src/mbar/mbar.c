/*
 * mbar - ModernWM Unified Wayland Shell (Status Bar, System Menu & App Launcher)
 * Copyright (c) 2026 ModernWM Contributors — MIT License
 *
 * Lightweight Wayland layer-shell client (namespace "mbar") using wl_shm +
 * PangoCairo + xkbcommon. Owns:
 *   - Top/bottom status bar & hardware telemetry tray
 *   - On-demand System Menu overlay (mbar --toggle-menu / mmenu symlink)
 *   - On-demand Graphical App Launcher overlay (mbar --toggle-launcher / modernwm-launcher symlink)
 *   - Headless/TTY CLI launcher fallback (--launcher-cli, --list, --run, <query>)
 *
 * Reads ~/.config/modernwm/modernwm.config, supports SIGUSR2 reload, listens on
 * $XDG_RUNTIME_DIR/mbar-ctrl.sock (UID-verified) for instant overlay toggles, and
 * communicates with modernwm-compositor via $MODERNWM_IPC_SOCK.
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

#include "mbar_internal.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include "mwm_backlight.h"
#include "mwm_mpris.h"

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

static bool parse_hex_rgb(const char *raw, MbarRgb *out) {
  if (!raw || !out) return false;
  const char *p = raw;
  if (*p == '#') p++;
  if (strlen(p) != 6) return false;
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
  modernwm_safe_copy(c->border_style, sizeof(c->border_style), "chromatic-ring");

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
    char *s = modernwm_trim_inplace(line);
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
    char *k = modernwm_trim_inplace(s);
    char *v = modernwm_trim_inplace(eq + 1);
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
      if (strcmp(k, "rounding") == 0) c->rounding = atoi(v);
      else if (strcmp(k, "border_size") == 0) c->border_size = atoi(v);
      else if (strcmp(k, "border_angle") == 0) c->border_angle = atoi(v);
      else if (strcmp(k, "border_style") == 0) modernwm_safe_copy(c->border_style, sizeof(c->border_style), v);
      else if (strcmp(k, "border_color_a") == 0 && parse_hex_rgb(v, &c->border_a)) c->has_border_a = true;
      else if (strcmp(k, "border_color_b") == 0 && parse_hex_rgb(v, &c->border_b)) c->has_border_b = true;
    } else if (strcmp(sec, "palette") == 0) {
      if (strcmp(k, "preset") == 0 || strcmp(k, "id") == 0 || strcmp(k, "theme") == 0) {
        has_pal_preset = true;
        modernwm_safe_copy(pal_preset, sizeof(pal_preset), v);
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

/* ---- Shared compositor IPC & mbar control socket ---- */

bool mbar_ipc_request(const char *cmd, char *reply, size_t cap) {
  return mwm_ipc_client_call(cmd, reply, cap, 300) == MWM_OK;
}

static bool mbar_ctrl_socket_path(char *out, size_t cap) {
  const char *rt = getenv("XDG_RUNTIME_DIR");
  if (!rt || !rt[0]) return false;
  int n = snprintf(out, cap, "%s/mbar-ctrl.sock", rt);
  return n > 0 && (size_t)n < cap;
}

static bool mbar_ctrl_send(const char *cmd) {
  char path[256];
  if (!mbar_ctrl_socket_path(path, sizeof(path))) return false;
  char reply[64] = "";
  return mwm_ipc_client_call_path(path, cmd, reply, sizeof(reply), 250) == MWM_OK;
}

static int mbar_ctrl_listen(char *out_path, size_t cap) {
  if (!mbar_ctrl_socket_path(out_path, cap)) return -1;
  if (strlen(out_path) >= sizeof(((struct sockaddr_un *)0)->sun_path)) return -1;
  unlink(out_path);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (fd < 0) return -1;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", out_path);
  mode_t old_um = umask(0177);
  int rc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
  umask(old_um);
  if (rc < 0) {
    close(fd);
    return -1;
  }
  chmod(out_path, 0600);
  if (listen(fd, 8) < 0) {
    close(fd);
    unlink(out_path);
    return -1;
  }
  return fd;
}

static void mbar_ctrl_handle(MbarApp *app) {
  if (app->ctrl_fd < 0) return;
  for (;;) {
    int cfd = accept4(app->ctrl_fd, NULL, NULL, SOCK_CLOEXEC);
    if (cfd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (mwm_ipc_verify_peer_uid(cfd, getuid(), NULL) != MWM_OK) {
      close(cfd);
      continue;
    }
    struct timeval tv = {.tv_sec = 0, .tv_usec = 100000};
    setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    char buf[128];
    ssize_t n = recv(cfd, buf, sizeof(buf) - 1, 0);
    if (n > 0) {
      buf[n] = '\0';
      char *cmd = modernwm_trim_inplace(buf);
      if (strcmp(cmd, "toggle_menu") == 0) {
        mbar_overlay_toggle(app, MBAR_OV_MENU);
      } else if (strcmp(cmd, "toggle_launcher") == 0) {
        mbar_overlay_toggle(app, MBAR_OV_LAUNCHER);
      } else if (strcmp(cmd, "open_menu") == 0) {
        mbar_overlay_open(app, MBAR_OV_MENU);
      } else if (strcmp(cmd, "open_launcher") == 0) {
        mbar_overlay_open(app, MBAR_OV_LAUNCHER);
      } else if (strcmp(cmd, "close_overlay") == 0) {
        mbar_overlay_close(app);
      } else if (strcmp(cmd, "reload") == 0) {
        g_reload_req = 1;
      }
      const char *ack = "{\"ok\":true}\n";
      (void)send(cfd, ack, strlen(ack), MSG_NOSIGNAL);
    }
    close(cfd);
  }
}

/* ---- Minimal string/brace-aware JSON scanning for compositor IPC ---- */

static const char *json_str_end(const char *s) {
  if (!s || *s != '"') return s;
  for (const char *p = s + 1; *p; p++) {
    if (*p == '\\') { if (p[1]) p++; continue; }
    if (*p == '"') return p + 1;
  }
  return s + strlen(s);
}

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
        case 'u': p += (end - p >= 5) ? 4 : (end - p - 1); c = '?'; break;
        default: c = *p; break;
      }
    }
    dst[o++] = c;
  }
  dst[o] = '\0';
}

static const char *json_find_key(const char *obj, size_t len, const char *key, const char **vend) {
  size_t klen = strlen(key);
  int depth = 0;
  for (size_t i = 0; i < len; i++) {
    char c = obj[i];
    if (c == '"') {
      const char *str_end = json_str_end(obj + i);
      size_t adv = (size_t)(str_end - (obj + i));
      if (adv == 0) adv = 1;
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
  while (cnt < MBAR_MAX_WORKSPACES && p < end) {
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

    int idx = (int)strtol(v, NULL, 10);
    memset(&parsed[cnt], 0, sizeof(parsed[cnt]));
    parsed[cnt].index = idx;
    if (*nkey == '"') {
      const char *ns = nkey + 1;
      const char *ne = json_str_end(nkey) - 1;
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

void mbar_poll_ipc_state(MbarApp *app) {
  char buf[8192];
  if (mbar_ipc_request("get_workspaces", buf, sizeof(buf))) {
    parse_ipc_workspaces(app, buf);
  }
  if (mbar_ipc_request("get_config", buf, sizeof(buf))) {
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
        if (strcasecmp(lay, "fibonacci") == 0) modernwm_safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "FIBO");
        else if (strcasecmp(lay, "master") == 0) modernwm_safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "MAST");
        else if (strcasecmp(lay, "centered-master") == 0) modernwm_safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "CMST");
        else if (strcasecmp(lay, "columns") == 0) modernwm_safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "COLS");
        else if (strcasecmp(lay, "monocle") == 0) modernwm_safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "MONO");
        else if (strcasecmp(lay, "float") == 0) modernwm_safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "FLOAT");
        else modernwm_safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "DWIN");
      }
    }
  }
  if (!app->metrics.layout_label[0]) {
    modernwm_safe_copy(app->metrics.layout_label, sizeof(app->metrics.layout_label), "DWIN");
  }
}

/* ---- Async wpctl volume probe ---- */
static int g_wp_pid = -1;
static int g_wp_fd = -1;
static char g_wp_buf[128];
static size_t g_wp_off = 0;
static struct timespec g_wp_deadline;
static MbarMetrics *g_wp_target = NULL;

static void wp_reap(void) {
  if (g_wp_pid > 0) {
    int st = 0;
    pid_t r;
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
      if (rn == 0) eof = true;
      break;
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
          if (di > dt) di = dt;
          int pct = (int)(((dt - di) * 100) / dt);
          if (pct < 0) pct = 0; else if (pct > 100) pct = 100;
          m->cpu_pct = pct;
        }
        m->prev_cpu_total = total;
        m->prev_cpu_idle = idle;
      }
      fclose(fp);
    }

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
        if (got) {
          m->has_gpu = true;
          m->gpu_pct = pct;
          break;
        }
      }
    }
  }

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

  m->net_up = false;
  m->net_is_wifi = false;
  modernwm_safe_copy(m->net_label, sizeof(m->net_label), "OFF");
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
            modernwm_safe_copy(m->net_label, sizeof(m->net_label), ent->d_name);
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

  if (cfg->show_volume) {
    wp_kick(m, true);
  }

  m->has_brightness = false;
  if (cfg->show_brightness) {
    MwmBacklightInfo bl;
    if (mwm_backlight_probe(NULL, &bl) == MWM_OK) {
      m->has_brightness = true;
      m->bright_pct = bl.percent;
    }
  }

  m->has_media = false;
  m->media_playing = false;
  m->media_title[0] = '\0';
  if (cfg->show_media) {
    bool playing = false;
    char title[64] = "";
    if (mwm_mpris_get_status(title, sizeof(title), &playing) == MWM_OK && title[0]) {
      m->has_media = true;
      m->media_playing = playing;
      modernwm_safe_copy(m->media_title, sizeof(m->media_title), title);
    }
  }
}

/* ---- Shared process launch helpers ---- */

bool mbar_has_executable(const char *cmd) {
  if (!cmd || !cmd[0]) return false;
  if (strchr(cmd, '/')) return access(cmd, X_OK) == 0;
  const char *path = getenv("PATH");
  if (!path || !path[0]) path = "/usr/local/bin:/usr/bin:/bin";
  char copy[1024];
  modernwm_safe_copy(copy, sizeof(copy), path);
  char *save = NULL;
  for (char *dir = strtok_r(copy, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
    char cand[512];
    int n = snprintf(cand, sizeof(cand), "%s/%s", dir, cmd);
    if (n > 0 && (size_t)n < sizeof(cand) && access(cand, X_OK) == 0) return true;
  }
  return false;
}

const char *mbar_detect_terminal(void) {
  const char *env = getenv("TERMINAL");
  if (env && env[0] && mbar_has_executable(env)) return env;
  static const char *const terms[] = {"foot", "kitty", "alacritty", "wezterm", "xterm", NULL};
  for (int i = 0; terms[i]; i++) {
    if (mbar_has_executable(terms[i])) return terms[i];
  }
  return "foot";
}

void mbar_spawn_argv(char *const argv[]) {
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

void mbar_spawn_in_terminal(char *const inner_argv[]) {
  const char *term = mbar_detect_terminal();
  char *argv[16];
  int idx = 0;
  argv[idx++] = (char *)term;
  if (strcmp(term, "wezterm") == 0) {
    argv[idx++] = "start";
    argv[idx++] = "--";
  } else if (strcmp(term, "gnome-terminal") == 0 || strcmp(term, "kgx") == 0 ||
             strcmp(term, "ptyxis") == 0) {
    argv[idx++] = "--";
  } else {
    argv[idx++] = "-e";
  }
  for (int i = 0; inner_argv[i] && idx < 15; i++) {
    argv[idx++] = inner_argv[i];
  }
  argv[idx] = NULL;
  mbar_spawn_argv(argv);
}

bool mbar_ipc_exec_or_fallback(const char *exec_str, char *const fallback_argv[]) {
  char cmd[320];
  char reply[128] = "";
  int n = snprintf(cmd, sizeof(cmd), "exec %s", exec_str);
  if (n > 0 && (size_t)n < sizeof(cmd) && mbar_ipc_request(cmd, reply, sizeof(reply))) {
    if (strstr(reply, "\"ok\":true") != NULL) return true;
  }
  mbar_spawn_argv(fallback_argv);
  return true;
}

/* ---- Shared Cairo/Pango drawing helpers ---- */

void mbar_rounded_rect_path(cairo_t *cr, double x, double y, double w, double h, double r) {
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

void mbar_draw_styled_box(cairo_t *cr, const MbarConfig *cfg,
                          double x, double y, double w, double h, double r,
                          MbarRgb fill, double fill_alpha,
                          MbarRgb ca, MbarRgb cb, double border_alpha, double bw) {
  mbar_rounded_rect_path(cr, x, y, w, h, r);
  cairo_set_source_rgba(cr, fill.r, fill.g, fill.b, fill_alpha);
  cairo_fill_preserve(cr);

  if (bw > 0.0 && border_alpha > 0.001) {
    double ang_rad = (double)cfg->border_angle * (M_PI / 180.0);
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
        mbar_rounded_rect_path(cr, x + off, y + off, w - off * 2.0, h - off * 2.0, fmax(0.0, r - off));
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

void mbar_draw_shield_icon(cairo_t *cr, double cx, double cy, double sz, MbarRgb col) {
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

#define MBAR_FONT_CACHE_MAX 20
static PangoFontDescription *g_font_cache[MBAR_FONT_CACHE_MAX];
static char g_font_cache_name[MBAR_FONT_CACHE_MAX][64];
static int g_font_cache_count = 0;

PangoFontDescription *mbar_cached_font_desc(const char *font) {
  if (!font) font = "JetBrains Mono, Monospace 9";
  for (int i = 0; i < g_font_cache_count; i++) {
    if (strcmp(g_font_cache_name[i], font) == 0) return g_font_cache[i];
  }
  PangoFontDescription *d = pango_font_description_from_string(font);
  if (!d) return NULL;
  if (g_font_cache_count < MBAR_FONT_CACHE_MAX) {
    modernwm_safe_copy(g_font_cache_name[g_font_cache_count], sizeof(g_font_cache_name[0]), font);
    g_font_cache[g_font_cache_count++] = d;
  }
  return d;
}

static void free_font_cache(void) {
  for (int i = 0; i < g_font_cache_count; i++) {
    if (g_font_cache[i]) {
      pango_font_description_free(g_font_cache[i]);
      g_font_cache[i] = NULL;
    }
  }
  g_font_cache_count = 0;
}

void mbar_draw_label(cairo_t *cr, PangoLayout *layout, const char *font,
                     int x, int y, MbarRgb col, const char *txt) {
  if (!cr || !layout) return;
  PangoFontDescription *d = mbar_cached_font_desc(font);
  if (d) pango_layout_set_font_description(layout, d);
  pango_layout_set_text(layout, txt ? txt : "", -1);
  cairo_set_source_rgba(cr, col.r, col.g, col.b, 1.0);
  cairo_move_to(cr, x, y);
  pango_cairo_show_layout(cr, layout);
}

static PangoFontDescription *bar_font_desc(bool bold) {
  return mbar_cached_font_desc(bold ? "JetBrains Mono, Monospace Bold 9"
                                    : "JetBrains Mono, Monospace 9");
}

static bool ws_name_is_plain_index(const char *name, int index) {
  char buf[16];
  int n = snprintf(buf, sizeof(buf), "%d", index);
  return n > 0 && (size_t)n < sizeof(buf) && strcmp(name, buf) == 0;
}

static int measure_pill_w(PangoLayout *layout, const char *txt, bool bold) {
  pango_layout_set_font_description(layout, bar_font_desc(bold));
  pango_layout_set_text(layout, txt, -1);
  int tw = 0, th = 0;
  pango_layout_get_pixel_size(layout, &tw, &th);
  return tw + 16;
}

static int draw_pill_icon(cairo_t *cr, PangoLayout *layout, const MbarConfig *cfg,
                          int x, int y, int h, double r, const char *txt,
                          bool with_shield, MbarRgb shield_col,
                          MbarRgb fill, double fill_alpha,
                          MbarRgb txt_col, MbarRgb ca, MbarRgb cb, double border_alpha, bool bold) {
  pango_layout_set_font_description(layout, bar_font_desc(bold));
  pango_layout_set_text(layout, txt, -1);
  int tw = 0, th = 0;
  pango_layout_get_pixel_size(layout, &tw, &th);
  int icon_w = with_shield ? 14 : 0;
  int w = tw + 16 + icon_w;
  mbar_draw_styled_box(cr, cfg, x + 0.5, y + 0.5, w - 1, h - 1, r,
                       fill, fill_alpha, ca, cb, border_alpha, 1.0);
  if (with_shield) {
    mbar_draw_shield_icon(cr, x + 12.0, y + h * 0.5, 11.0, shield_col);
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

static void add_zone(MbarApp *app, int x, int y, int w, int h, MbarActionKind kind, int arg) {
  if (app->zone_count >= MBAR_MAX_ZONES) return;
  app->zones[app->zone_count++] = (MbarHitZone){x, y, w, h, kind, arg};
}

static void buffer_release(void *data, struct wl_buffer *buf) {
  (void)data;
  wl_buffer_destroy(buf);
}

const struct wl_buffer_listener g_mbar_buf_listener = {
    .release = buffer_release,
};

static void render_mbar(MbarApp *app) {
  if (!app->surface || !app->configured || !app->shm || app->width <= 0 || app->height <= 0) return;

  int w = app->width;
  int h = app->height;
  if (w > INT32_MAX / 4 || h > INT32_MAX / 4) return;
  int stride = w * 4;
  if ((size_t)h > (size_t)-1 / (size_t)stride) return;
  size_t size = (size_t)stride * (size_t)h;
  if (size == 0 || size > (size_t)INT32_MAX) return;
  int fd = modernwm_create_shm_file(size);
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

  mbar_draw_styled_box(cr, c, 0.75, 0.75, w - 1.5, h - 1.5, bar_r,
                       c->surface_bg, 0.88, c->border_a, c->border_b, 1.0, bw);
  cairo_save(cr);
  mbar_rounded_rect_path(cr, 1.5, 1.5, w - 3.0, h - 3.0, fmax(0.0, bar_r - 1.0));
  cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.06);
  cairo_set_line_width(cr, 1.0);
  cairo_stroke(cr);
  cairo_restore(cr);

  app->zone_count = 0;
  int lx = 8;
  int py = 5;
  int ph = h - 10;

  /* Start menu button (in-process MBAR_OV_MENU toggle) */
  {
    bool active = (app->ov_mode == MBAR_OV_MENU);
    int pw = draw_pill(cr, layout, c, lx, py, ph, pill_r, "Start",
                       c->accent, active ? 1.0 : 0.94, c->void_bg,
                       c->border_a, c->border_b, active ? 1.0 : 0.90, true);
    add_zone(app, lx, py, pw, ph, MBAR_ACT_START_MENU, 0);
    lx += pw + 6;
  }
  /* Apps button (in-process MBAR_OV_LAUNCHER toggle) */
  {
    bool active = (app->ov_mode == MBAR_OV_LAUNCHER);
    int pw = draw_pill(cr, layout, c, lx, py, ph, pill_r, "Apps",
                       active ? c->accent : c->panel_bg, active ? 0.95 : 0.64,
                       active ? c->void_bg : c->text,
                       c->border_a, c->border_b, active ? 0.96 : 0.44, true);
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

  /* Layout indicator pill */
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
    int pw = measure_pill_w(layout, app->metrics.clock_str, true);
    rx -= pw;
    bool hov = (app->hover_zone == app->zone_count);
    draw_pill(cr, layout, c, rx, py, ph, pill_r, app->metrics.clock_str,
              c->panel_bg, hov ? 0.88 : 0.66, c->text, c->border_a, c->border_b,
              hov ? 0.90 : 0.46, true);
    add_zone(app, rx, py, pw, ph, MBAR_ACT_CLOCK, 0);
    rx -= 6;
  }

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
    int pw = measure_pill_w(layout, vstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill(cr, layout, c, rx, py, ph, pill_r, vstr,
                c->panel_bg, hov ? 0.84 : 0.58,
                app->metrics.vol_muted ? c->muted : c->sec,
                c->border_col, c->border_a, hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_VOL_TOGGLE, 0);
      rx -= 6;
    }
  }

  if (c->show_media && app->metrics.has_media && app->metrics.media_title[0]) {
    char mstr[48];
    snprintf(mstr, sizeof(mstr), "%s %.26s",
             app->metrics.media_playing ? "▶" : "❚❚", app->metrics.media_title);
    int pw = measure_pill_w(layout, mstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill(cr, layout, c, rx, py, ph, pill_r, mstr,
                c->panel_bg, hov ? 0.84 : 0.58,
                app->metrics.media_playing ? c->accent : c->muted,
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
    int pw = measure_pill_w(layout, nstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill(cr, layout, c, rx, py, ph, pill_r, nstr,
                c->panel_bg, hov ? 0.84 : 0.58, app->metrics.net_up ? c->sec : c->muted,
                c->border_col, c->border_b, hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_NET, 0);
      rx -= 6;
    }
  }

  if (c->show_gpu && app->metrics.has_gpu) {
    char gstr[32];
    snprintf(gstr, sizeof(gstr), "GPU %d%%", app->metrics.gpu_pct);
    int pw = measure_pill_w(layout, gstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill(cr, layout, c, rx, py, ph, pill_r, gstr,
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
    int pw = measure_pill_w(layout, cstr, false);
    if (rx - pw > lx + 12) {
      rx -= pw;
      bool hov = (app->hover_zone == app->zone_count);
      draw_pill(cr, layout, c, rx, py, ph, pill_r, cstr,
                c->panel_bg, hov ? 0.84 : 0.58, c->text, c->border_col, c->border_a,
                hov ? 0.84 : 0.36, false);
      add_zone(app, rx, py, pw, ph, MBAR_ACT_CPU_MEM, 0);
    }
  }

  cairo_surface_flush(cs);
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

  wl_buffer_add_listener(buf, &g_mbar_buf_listener, NULL);
  wl_surface_attach(app->surface, buf, 0, 0);
  wl_surface_damage_buffer(app->surface, 0, 0, w, h);
  wl_surface_commit(app->surface);
  app->dirty = false;
}

/* ---- Wayland listeners ---- */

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
  (void)p; (void)serial;
  MbarApp *app = data;
  app->ptr_surface = s;
  app->ptr_x = wl_fixed_to_double(x);
  app->ptr_y = wl_fixed_to_double(y);
  if (s && s == app->ov_surface) {
    mbar_overlay_pointer_motion(app, app->ptr_x, app->ptr_y);
  }
}

static void pointer_leave(void *data, struct wl_pointer *p, uint32_t serial, struct wl_surface *s) {
  (void)p; (void)serial;
  MbarApp *app = data;
  if (s && s == app->ov_surface) {
    mbar_overlay_pointer_leave(app);
  } else if (app->hover_zone != -1) {
    app->hover_zone = -1;
    app->dirty = true;
  }
  if (app->ptr_surface == s) app->ptr_surface = NULL;
}

static void pointer_motion(void *data, struct wl_pointer *p, uint32_t t, wl_fixed_t x, wl_fixed_t y) {
  (void)p; (void)t;
  MbarApp *app = data;
  app->ptr_x = wl_fixed_to_double(x);
  app->ptr_y = wl_fixed_to_double(y);
  if (app->ptr_surface && app->ptr_surface == app->ov_surface) {
    mbar_overlay_pointer_motion(app, app->ptr_x, app->ptr_y);
    return;
  }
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
  if (app->ptr_surface && app->ptr_surface == app->ov_surface) {
    mbar_overlay_pointer_button(app, button, state);
    return;
  }
  if (button != BTN_LEFT || state != WL_POINTER_BUTTON_STATE_PRESSED) return;
  for (int i = 0; i < app->zone_count; i++) {
    const MbarHitZone *z = &app->zones[i];
    if (app->ptr_x >= z->x && app->ptr_x <= z->x + z->w &&
        app->ptr_y >= z->y && app->ptr_y <= z->y + z->h) {
      if (z->kind == MBAR_ACT_START_MENU) {
        mbar_overlay_toggle(app, MBAR_OV_MENU);
        app->dirty = true;
      } else if (z->kind == MBAR_ACT_APPS) {
        mbar_overlay_toggle(app, MBAR_OV_LAUNCHER);
        app->dirty = true;
      } else if (z->kind == MBAR_ACT_WORKSPACE) {
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "switch_workspace %d", z->arg);
        mbar_ipc_request(cmd, NULL, 0);
        mbar_poll_ipc_state(app);
        app->dirty = true;
      } else if (z->kind == MBAR_ACT_LAYOUT) {
        mbar_ipc_request("cycle_layout", NULL, 0);
        mbar_poll_ipc_state(app);
        app->dirty = true;
      } else if (z->kind == MBAR_ACT_CPU_MEM) {
        const char *mon = mbar_has_executable("btop") ? "btop"
                        : (mbar_has_executable("htop") ? "htop" : "top");
        char *const inner[] = {(char *)mon, NULL};
        mbar_spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_GPU) {
        const char *mon = mbar_has_executable("nvtop") ? "nvtop"
                        : (mbar_has_executable("amdgpu_top") ? "amdgpu_top"
                        : (mbar_has_executable("btop") ? "btop" : "top"));
        char *const inner[] = {(char *)mon, NULL};
        mbar_spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_NET) {
        char *const inner[] = {"nmtui", NULL};
        mbar_spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_BT) {
        char *const inner[] = {"bluetoothctl", NULL};
        mbar_spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_VOL_TOGGLE) {
        char *const argv[] = {"wpctl", "set-mute", "@DEFAULT_AUDIO_SINK@", "toggle", NULL};
        mbar_spawn_argv(argv);
        app->last_metric_sec = 0;
      } else if (z->kind == MBAR_ACT_MEDIA) {
        mwm_mpris_send(MWM_MPRIS_PLAY_PAUSE, NULL, 0);
        app->last_metric_sec = 0;
      } else if (z->kind == MBAR_ACT_BATTERY) {
        char *const inner[] = {"sh", "-c", "upower -d | less", NULL};
        mbar_spawn_in_terminal(inner);
      } else if (z->kind == MBAR_ACT_CFG) {
        char *const argv[] = {"mwm-config-cli", NULL};
        mbar_spawn_argv(argv);
      } else if (z->kind == MBAR_ACT_CLOCK) {
        char *const inner[] = {"sh", "-c", "cal -y; echo; read -n1 -r -p 'Press any key...'", NULL};
        mbar_spawn_in_terminal(inner);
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
  if (app->ptr_surface && app->ptr_surface == app->ov_surface) {
    mbar_overlay_pointer_axis(app, dv);
    return;
  }
  for (int i = 0; i < app->zone_count; i++) {
    const MbarHitZone *z = &app->zones[i];
    if (app->ptr_x >= z->x && app->ptr_x <= z->x + z->w &&
        app->ptr_y >= z->y && app->ptr_y <= z->y + z->h) {
      if (z->kind == MBAR_ACT_VOL_TOGGLE) {
        if (dv < 0.0) {
          char *const argv[] = {"wpctl", "set-volume", "-l", "1.5", "@DEFAULT_AUDIO_SINK@", "5%+", NULL};
          mbar_spawn_argv(argv);
        } else if (dv > 0.0) {
          char *const argv[] = {"wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", "5%-", NULL};
          mbar_spawn_argv(argv);
        }
        app->last_metric_sec = 0;
        break;
      } else if (z->kind == MBAR_ACT_BRIGHTNESS) {
        int delta = (dv < 0.0) ? 5 : -5;
        mwm_backlight_adjust(NULL, delta, NULL);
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

/* ---- Keyboard / XKB listener for overlay menu & graphical launcher ---- */

static void kbd_keymap(void *d, struct wl_keyboard *k, uint32_t format, int fd, uint32_t size) {
  (void)k;
  MbarApp *app = d;
  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || size == 0 || !app->xkb_ctx) {
    close(fd);
    return;
  }
  char *map_shm = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map_shm == MAP_FAILED) return;
  if (app->xkb_state) { xkb_state_unref(app->xkb_state); app->xkb_state = NULL; }
  if (app->xkb_keymap) { xkb_keymap_unref(app->xkb_keymap); app->xkb_keymap = NULL; }
  app->xkb_keymap = xkb_keymap_new_from_string(
      app->xkb_ctx, map_shm, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map_shm, size);
  if (app->xkb_keymap) app->xkb_state = xkb_state_new(app->xkb_keymap);
}

static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) {
  (void)d; (void)k; (void)s; (void)sf; (void)keys;
}

static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) {
  (void)k; (void)s;
  MbarApp *app = d;
  if (sf && sf == app->ov_surface && app->ov_mode != MBAR_OV_NONE) {
    mbar_overlay_close(app);
    app->dirty = true;
  }
}

static void kbd_key(void *d, struct wl_keyboard *k, uint32_t s, uint32_t t, uint32_t key, uint32_t state) {
  (void)k; (void)s; (void)t;
  MbarApp *app = d;
  mbar_overlay_key(app, key, state);
}

static void kbd_modifiers(void *d, struct wl_keyboard *k, uint32_t s,
                          uint32_t dep, uint32_t lat, uint32_t lock, uint32_t group) {
  (void)k; (void)s;
  MbarApp *app = d;
  if (app->xkb_state) {
    xkb_state_update_mask(app->xkb_state, dep, lat, lock, 0, 0, group);
  }
}

static void kbd_repeat_info(void *d, struct wl_keyboard *k, int32_t rate, int32_t delay) {
  (void)d; (void)k; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener g_kbd_listener = {
    .keymap = kbd_keymap,
    .enter = kbd_enter,
    .leave = kbd_leave,
    .key = kbd_key,
    .modifiers = kbd_modifiers,
    .repeat_info = kbd_repeat_info,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
  MbarApp *app = data;
  if (caps & WL_SEAT_CAPABILITY_POINTER) {
    if (!app->pointer) {
      app->pointer = wl_seat_get_pointer(seat);
      if (app->pointer) wl_pointer_add_listener(app->pointer, &g_ptr_listener, app);
    }
  } else if (app->pointer) {
    wl_pointer_destroy(app->pointer);
    app->pointer = NULL;
  }

  if (caps & WL_SEAT_CAPABILITY_KEYBOARD) {
    if (!app->keyboard) {
      app->keyboard = wl_seat_get_keyboard(seat);
      if (app->keyboard) wl_keyboard_add_listener(app->keyboard, &g_kbd_listener, app);
    }
  } else if (app->keyboard) {
    wl_keyboard_destroy(app->keyboard);
    app->keyboard = NULL;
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
  if (!app->layer_surface || !app->surface) return;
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

static bool ensure_bar_surface(MbarApp *app) {
  if (app->surface && app->layer_surface) return true;
  if (!app->compositor || !app->layer_shell) return false;
  app->surface = wl_compositor_create_surface(app->compositor);
  if (!app->surface) return false;
  app->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
      app->layer_shell, app->surface, NULL, ZWLR_LAYER_SHELL_V1_LAYER_TOP, "mbar");
  if (!app->layer_surface) {
    wl_surface_destroy(app->surface);
    app->surface = NULL;
    return false;
  }
  zwlr_layer_surface_v1_add_listener(app->layer_surface, &g_layer_listener, app);
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      app->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  apply_layer_geometry(app);
  return true;
}

static const char *prog_basename(const char *argv0) {
  if (!argv0) return "mbar";
  const char *sl = strrchr(argv0, '/');
  return sl ? sl + 1 : argv0;
}

static void print_usage(void) {
  printf(
      "mbar (ModernWM Unified Shell v0.2.0)\n"
      "Usage: mbar [OPTIONS]\n\n"
      "Shell Daemon Mode (default):\n"
      "  mbar                       Run status bar + overlay daemon\n\n"
      "Overlay Controls (toggles running daemon, or opens standalone):\n"
      "  --menu, --toggle-menu      Toggle the System Menu overlay (alias: mmenu)\n"
      "  --launcher, --toggle-launcher\n"
      "                             Toggle the Graphical App Launcher (alias: modernwm-launcher)\n"
      "  --close-overlay            Close any open mbar overlay\n\n"
      "CLI / Headless App Launcher Mode:\n"
      "  --launcher-cli [ARGS...]   Interactive TUI / CLI fuzzy launcher\n"
      "  --list                     List discovered applications to stdout\n"
      "  --run <cmd> [args...]      Launch command detached via compositor IPC\n\n"
      "  -h, --help                 Show this help message\n"
      "  -v, --version              Show version\n");
}

int main(int argc, char **argv) {
  const char *base = prog_basename(argv[0]);
  bool mode_menu = (strcmp(base, "mmenu") == 0);
  bool mode_launcher = (strcmp(base, "modernwm-launcher") == 0);
  bool mode_launcher_cli = false;
  bool mode_close = false;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
      printf("mbar 0.2.0 (ModernWM unified bar + menu + launcher shell)\n");
      return 0;
    }
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      if (mode_launcher) return mbar_launcher_run_cli(argc, argv);
      print_usage();
      return 0;
    }
    if (strcmp(argv[i], "--menu") == 0 || strcmp(argv[i], "--toggle-menu") == 0) {
      mode_menu = true;
    } else if (strcmp(argv[i], "--launcher") == 0 || strcmp(argv[i], "--toggle-launcher") == 0) {
      mode_launcher = true;
    } else if (strcmp(argv[i], "--close-overlay") == 0) {
      mode_close = true;
    } else if (strcmp(argv[i], "--launcher-cli") == 0 ||
               strcmp(argv[i], "--cli") == 0 ||
               strcmp(argv[i], "--list") == 0 ||
               strcmp(argv[i], "--run") == 0) {
      mode_launcher_cli = true;
    } else if (mode_launcher && argv[i][0] != '-') {
      /* Positional query passed to `modernwm-launcher <query>` -> run CLI mode */
      mode_launcher_cli = true;
    }
  }

  if (mode_launcher_cli) {
    return mbar_launcher_run_cli(argc, argv);
  }

  if (mode_close) {
    return mbar_ctrl_send("close_overlay") ? 0 : 1;
  }

  if (mode_menu) {
    if (mbar_ctrl_send("toggle_menu")) return 0;
  }

  if (mode_launcher) {
    const char *wld = getenv("WAYLAND_DISPLAY");
    if (!wld || !wld[0]) {
      return mbar_launcher_run_cli(argc, argv);
    }
    if (mbar_ctrl_send("toggle_launcher")) return 0;
  }

  signal(SIGPIPE, SIG_IGN);
  signal(SIGUSR2, handle_sigusr2);
  signal(SIGTERM, handle_sigterm);
  signal(SIGINT, handle_sigterm);

  MbarApp app;
  memset(&app, 0, sizeof(app));
  app.running = true;
  app.hover_zone = -1;
  app.ov_hover_idx = -1;
  app.ctrl_fd = -1;
  app.height = MBAR_HEIGHT;
  app.ov_standalone = (mode_menu || mode_launcher);
  app.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  load_modernwm_config(&app.cfg);

  int exit_code = 1;
  app.display = wl_display_connect(NULL);
  if (!app.display) {
    if (mode_launcher) {
      if (app.xkb_ctx) xkb_context_unref(app.xkb_ctx);
      return mbar_launcher_run_cli(argc, argv);
    }
    fprintf(stderr, "mbar: failed to connect to Wayland display\n");
    if (app.xkb_ctx) xkb_context_unref(app.xkb_ctx);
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

  if (app.ov_standalone) {
    /* Standalone overlay invocation when mbar daemon isn't running */
    mbar_overlay_open(&app, mode_menu ? MBAR_OV_MENU : MBAR_OV_LAUNCHER);
    wl_display_roundtrip(app.display);
    if (app.ov_configured && app.ov_dirty) mbar_overlay_render(&app);
  } else {
    app.ctrl_fd = mbar_ctrl_listen(app.ctrl_sock_path, sizeof(app.ctrl_sock_path));
    if (app.cfg.enabled) {
      if (!ensure_bar_surface(&app)) {
        fprintf(stderr, "mbar: failed to create status bar layer surface\n");
        goto cleanup;
      }
      wl_display_roundtrip(app.display);
      poll_metrics(&app.metrics, &app.cfg);
      mbar_poll_ipc_state(&app);
      render_mbar(&app);
    }
  }

  int wl_fd = wl_display_get_fd(app.display);
  while (app.running && !g_quit_req) {
    if (!app.ov_standalone && g_reload_req) {
      g_reload_req = 0;
      load_modernwm_config(&app.cfg);
      if (!app.cfg.enabled) {
        if (app.layer_surface && app.surface) {
          zwlr_layer_surface_v1_set_exclusive_zone(app.layer_surface, 0);
          wl_surface_attach(app.surface, NULL, 0, 0);
          wl_surface_commit(app.surface);
        }
        app.dirty = false;
      } else {
        if (ensure_bar_surface(&app)) {
          apply_layer_geometry(&app);
          app.dirty = true;
        }
      }
      if (app.ov_mode != MBAR_OV_NONE) app.ov_dirty = true;
    }

    if (!app.ov_standalone && app.cfg.enabled) {
      time_t now = time(NULL);
      if (now - app.last_metric_sec >= 2) {
        MbarMetrics prev_m = app.metrics;
        MbarWorkspace prev_ws[MBAR_MAX_WORKSPACES];
        int prev_ws_cnt = app.workspace_count;
        memcpy(prev_ws, app.workspaces, sizeof(prev_ws));

        app.last_metric_sec = now;
        poll_metrics(&app.metrics, &app.cfg);
        mbar_poll_ipc_state(&app);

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
        if (changed) app.dirty = true;
      }
    }

    if (!app.ov_standalone && app.cfg.enabled && app.dirty && app.configured) {
      render_mbar(&app);
    }
    if (app.ov_mode != MBAR_OV_NONE && app.ov_dirty && app.ov_configured) {
      mbar_overlay_render(&app);
    }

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

    struct pollfd pfds[3];
    int nfds = 0;
    int wl_idx = nfds++;
    pfds[wl_idx].fd = wl_fd;
    pfds[wl_idx].events = POLLIN | (need_flush ? POLLOUT : 0);
    pfds[wl_idx].revents = 0;

    int ctrl_idx = -1;
    if (app.ctrl_fd >= 0) {
      ctrl_idx = nfds++;
      pfds[ctrl_idx].fd = app.ctrl_fd;
      pfds[ctrl_idx].events = POLLIN;
      pfds[ctrl_idx].revents = 0;
    }

    int wp_idx = -1;
    if (g_wp_fd >= 0) {
      wp_idx = nfds++;
      pfds[wp_idx].fd = g_wp_fd;
      pfds[wp_idx].events = POLLIN;
      pfds[wp_idx].revents = 0;
    }

    int timeout_ms = app.ov_standalone ? -1 : 1000;
    int pr = poll(pfds, (nfds_t)nfds, timeout_ms);
    if (pr < 0) {
      wl_display_cancel_read(app.display);
      if (errno == EINTR) continue;
      break;
    }

    bool wl_have_data = (pr > 0 && (pfds[wl_idx].revents & POLLIN));
    if (wl_have_data) {
      if (wl_display_read_events(app.display) < 0) break;
      if (wl_display_dispatch_pending(app.display) < 0) break;
    } else {
      wl_display_cancel_read(app.display);
      if (wl_display_dispatch_pending(app.display) < 0) break;
      if (pr > 0 && (pfds[wl_idx].revents & (POLLERR | POLLHUP))) break;
    }
    if (pr > 0 && (pfds[wl_idx].revents & POLLOUT)) {
      if (wl_display_flush(app.display) < 0 && errno != EAGAIN) break;
    }

    if (ctrl_idx >= 0 && pr > 0 && (pfds[ctrl_idx].revents & POLLIN)) {
      mbar_ctrl_handle(&app);
    }

    short wp_rev = (wp_idx >= 0 && pr > 0) ? pfds[wp_idx].revents : 0;
    if (wp_collect(wp_rev)) app.dirty = true;
  }

  exit_code = 0;

cleanup:
  mbar_overlay_cleanup(&app);
  if (app.ctrl_fd >= 0) {
    close(app.ctrl_fd);
    app.ctrl_fd = -1;
  }
  if (app.ctrl_sock_path[0]) {
    unlink(app.ctrl_sock_path);
    app.ctrl_sock_path[0] = '\0';
  }
  if (g_wp_fd >= 0) { close(g_wp_fd); g_wp_fd = -1; }
  if (g_wp_pid > 0) { kill(g_wp_pid, SIGKILL); wp_reap(); }
  free_font_cache();
  if (app.layer_surface) zwlr_layer_surface_v1_destroy(app.layer_surface);
  if (app.surface) wl_surface_destroy(app.surface);
  if (app.keyboard) { wl_keyboard_destroy(app.keyboard); app.keyboard = NULL; }
  if (app.pointer) { wl_pointer_destroy(app.pointer); app.pointer = NULL; }
  if (app.seat) { wl_seat_destroy(app.seat); app.seat = NULL; }
  if (app.shm) { wl_shm_destroy(app.shm); app.shm = NULL; }
  if (app.compositor) { wl_compositor_destroy(app.compositor); app.compositor = NULL; }
  if (app.layer_shell) { zwlr_layer_shell_v1_destroy(app.layer_shell); app.layer_shell = NULL; }
  if (app.registry) { wl_registry_destroy(app.registry); app.registry = NULL; }
  if (app.display) wl_display_disconnect(app.display);
  if (app.xkb_state) { xkb_state_unref(app.xkb_state); app.xkb_state = NULL; }
  if (app.xkb_keymap) { xkb_keymap_unref(app.xkb_keymap); app.xkb_keymap = NULL; }
  if (app.xkb_ctx) { xkb_context_unref(app.xkb_ctx); app.xkb_ctx = NULL; }
  return exit_code;
}
