/*
 * waykey_ui.c — Hardened Dark Ash zwlr-layer-shell-v1 + PangoCairo + xkbcommon
 * exclusive-focus overlay UI for waykeyd (Polkit & Keyring unlock).
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "waykey_ui.h"
#include "waykey_common.h"

#include <cairo/cairo.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "wlr-layer-shell-unstable-v1-client-protocol.h"

typedef struct {
  double x, y, w, h;
} UiRect;

typedef struct {
  double r, g, b;
} UiRgb;

typedef struct {
  UiRgb void_bg;
  UiRgb surface_bg;
  UiRgb panel_bg;
  UiRgb border_col;
  UiRgb accent;
  UiRgb text;
  UiRgb muted;
} WaykeyTheme;

struct WaykeyUi {
  WaykeyUiSpec spec;
  WaykeyTheme theme;

  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct wl_seat *seat;
  struct wl_keyboard *keyboard;
  struct wl_pointer *pointer;
  struct zwlr_layer_shell_v1 *layer_shell;

  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer_surface;
  struct wl_buffer *buffers[2];
  void *shm_data[2];
  size_t shm_size[2];
  int shm_fd[2];
  bool buf_busy[2];
  int last_buf;

  struct xkb_context *xkb_ctx;
  struct xkb_keymap *xkb_keymap;
  struct xkb_state *xkb_state;

  int width;
  int height;
  bool configured;
  bool closed;
  bool dirty;
  bool caps_lock;
  bool show_details;

  double ptr_x;
  double ptr_y;
  int hover_id; /* 0=none, 1=cancel, 2=submit, 3=details, 4=identity */

  UiRect rc_cancel;
  UiRect rc_submit;
  UiRect rc_details;
  UiRect rc_identity;

  char secret[WAYKEY_MAX_PASS_LEN + 1];
  size_t secret_len;

  WaykeyUiEventType pending_event;
  char submitted_secret[WAYKEY_MAX_PASS_LEN + 1];
  size_t submitted_len;
};

static bool parse_hex_rgb(const char *s, UiRgb *out) {
  if (!s || !out) return false;
  while (*s && isspace((unsigned char)*s)) s++;
  if (*s == '#') s++;
  if (strlen(s) != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (!isxdigit((unsigned char)s[i])) return false;
  }
  unsigned int rv = 0, gv = 0, bv = 0;
  if (sscanf(s, "%2x%2x%2x", &rv, &gv, &bv) != 3) return false;
  out->r = rv / 255.0;
  out->g = gv / 255.0;
  out->b = bv / 255.0;
  return true;
}

static void apply_theme_preset(WaykeyTheme *t, const char *preset) {
  t->void_bg    = (UiRgb){0.047, 0.051, 0.063};
  t->surface_bg = (UiRgb){0.102, 0.106, 0.118};
  t->panel_bg   = (UiRgb){0.149, 0.157, 0.180};
  t->border_col = (UiRgb){0.220, 0.235, 0.270};
  t->accent     = (UiRgb){0.280, 0.780, 0.880};
  t->text       = (UiRgb){0.940, 0.950, 0.970};
  t->muted      = (UiRgb){0.620, 0.670, 0.740};
  if (!preset || !preset[0]) return;
  if (strcasecmp(preset, "pc98-jade") == 0) t->accent = (UiRgb){0.250, 0.860, 0.620};
  else if (strcasecmp(preset, "solaris-crimson") == 0) t->accent = (UiRgb){0.920, 0.340, 0.420};
  else if (strcasecmp(preset, "nordic-mono") == 0) t->accent = (UiRgb){0.780, 0.830, 0.900};
  else if (strcasecmp(preset, "phosphor-amber") == 0) t->accent = (UiRgb){0.940, 0.690, 0.240};
}

static void load_waykey_theme(WaykeyTheme *t) {
  apply_theme_preset(t, "astral-cyan");
  const char *home = getenv("HOME");
  const char *xcfg = getenv("XDG_CONFIG_HOME");
  char cfg_path[512];
  if (xcfg && xcfg[0]) {
    snprintf(cfg_path, sizeof(cfg_path), "%.460s/modernwm/modernwm.config", xcfg);
  } else if (home && home[0]) {
    snprintf(cfg_path, sizeof(cfg_path), "%.450s/.config/modernwm/modernwm.config", home);
  } else {
    return;
  }
  FILE *f = fopen(cfg_path, "r");
  if (!f) return;

  char line[512];
  for (int pass = 0; pass < 2; pass++) {
    if (pass == 1) rewind(f);
    bool in_palette = false;
    while (fgets(line, sizeof(line), f)) {
      char *p = line;
      while (*p && isspace((unsigned char)*p)) p++;
      if (*p == '[') {
        in_palette = (strncmp(p, "[palette]", 9) == 0);
        continue;
      }
      if (!in_palette || *p == '#' || *p == '\0') continue;
      char *eq = strchr(p, '=');
      if (!eq) continue;
      *eq = '\0';
      char *k = p, *ke = eq - 1;
      while (ke >= k && isspace((unsigned char)*ke)) *ke-- = '\0';
      char *v = eq + 1;
      while (*v && (isspace((unsigned char)*v) || *v == '"')) v++;
      char *ve = v + strlen(v);
      while (ve > v && (isspace((unsigned char)ve[-1]) || ve[-1] == '"')) *--ve = '\0';
      if (pass == 0) {
        if (strcmp(k, "preset") == 0) apply_theme_preset(t, v);
      } else {
        if (strcmp(k, "void_bg") == 0) (void)parse_hex_rgb(v, &t->void_bg);
        else if (strcmp(k, "surface_bg") == 0) (void)parse_hex_rgb(v, &t->surface_bg);
        else if (strcmp(k, "panel_bg") == 0) (void)parse_hex_rgb(v, &t->panel_bg);
        else if (strcmp(k, "border_color") == 0) (void)parse_hex_rgb(v, &t->border_col);
        else if (strcmp(k, "accent_color") == 0) (void)parse_hex_rgb(v, &t->accent);
        else if (strcmp(k, "text_color") == 0) (void)parse_hex_rgb(v, &t->text);
        else if (strcmp(k, "muted_color") == 0) (void)parse_hex_rgb(v, &t->muted);
      }
    }
  }
  fclose(f);
}

static struct wl_display *connect_wayland_display(void) {
  struct wl_display *dpy = wl_display_connect(NULL);
  if (dpy) return dpy;
  const char *xrd = getenv("XDG_RUNTIME_DIR");
  char fallback_dir[64];
  if (!xrd || !xrd[0]) {
    snprintf(fallback_dir, sizeof(fallback_dir), "/run/user/%u", (unsigned)getuid());
    xrd = fallback_dir;
  }
  DIR *dir = opendir(xrd);
  if (!dir) return NULL;
  uid_t me = getuid();
  struct dirent *ent = NULL;
  while ((ent = readdir(dir)) != NULL) {
    if (strncmp(ent->d_name, "wayland-", 8) != 0) continue;
    if (!isdigit((unsigned char)ent->d_name[8])) continue;
    if (strstr(ent->d_name, ".lock") != NULL) continue;
    char full[512];
    int n = snprintf(full, sizeof(full), "%s/%s", xrd, ent->d_name);
    if (n <= 0 || (size_t)n >= sizeof(full)) continue;
    struct stat st;
    if (stat(full, &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != me) continue;
    dpy = wl_display_connect(ent->d_name);
    if (dpy) break;
  }
  closedir(dir);
  return dpy;
}

static int create_shm_fd(size_t size) {
  int fd = -1;
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifdef SYS_memfd_create
  fd = (int)syscall(SYS_memfd_create, "waykey-ui", MFD_CLOEXEC);
#endif
  if (fd < 0) {
    const char *xrd = getenv("XDG_RUNTIME_DIR");
    if (!xrd || !xrd[0]) return -1;
    char tmpl[512];
    snprintf(tmpl, sizeof(tmpl), "%.450s/waykey-ui-XXXXXX", xrd);
    fd = mkstemp(tmpl);
    if (fd >= 0) {
      unlink(tmpl);
      (void)fchmod(fd, 0600);
    }
  }
  if (fd < 0) return -1;
  (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
  if (ftruncate(fd, (off_t)size) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static void buf_release(void *data, struct wl_buffer *buf) {
  WaykeyUi *ui = (WaykeyUi *)data;
  for (int i = 0; i < 2; i++) {
    if (ui->buffers[i] == buf) {
      ui->buf_busy[i] = false;
      break;
    }
  }
}

static const struct wl_buffer_listener buf_listener = {
    .release = buf_release,
};

static void destroy_shm(WaykeyUi *ui) {
  for (int i = 0; i < 2; i++) {
    if (ui->buffers[i]) {
      wl_buffer_destroy(ui->buffers[i]);
      ui->buffers[i] = NULL;
    }
    if (ui->shm_data[i] && ui->shm_data[i] != MAP_FAILED) {
      munmap(ui->shm_data[i], ui->shm_size[i]);
      ui->shm_data[i] = NULL;
      ui->shm_size[i] = 0;
    }
    if (ui->shm_fd[i] >= 0) {
      close(ui->shm_fd[i]);
      ui->shm_fd[i] = -1;
    }
    ui->buf_busy[i] = false;
  }
}

static bool alloc_shm(WaykeyUi *ui, int w, int h) {
  destroy_shm(ui);
  if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
  size_t stride = (size_t)w * 4U;
  size_t size = stride * (size_t)h;

  for (int i = 0; i < 2; i++) {
    int fd = create_shm_fd(size);
    if (fd < 0) {
      destroy_shm(ui);
      return false;
    }
    void *data = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
      close(fd);
      destroy_shm(ui);
      return false;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(ui->shm, fd, (int)size);
    if (!pool) {
      munmap(data, size);
      close(fd);
      destroy_shm(ui);
      return false;
    }
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, w, h, (int)stride, WL_SHM_FORMAT_ARGB8888);
    wl_shm_pool_destroy(pool);
    if (!buf) {
      munmap(data, size);
      close(fd);
      destroy_shm(ui);
      return false;
    }
    wl_buffer_add_listener(buf, &buf_listener, ui);
    ui->shm_fd[i] = fd;
    ui->shm_data[i] = data;
    ui->shm_size[i] = size;
    ui->buffers[i] = buf;
    ui->buf_busy[i] = false;
  }
  ui->last_buf = 1;
  return true;
}

static void rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
  double d = M_PI / 180.0;
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -90 * d, 0 * d);
  cairo_arc(cr, x + w - r, y + h - r, r, 0 * d, 90 * d);
  cairo_arc(cr, x + r, y + h - r, r, 90 * d, 180 * d);
  cairo_arc(cr, x + r, y + r, r, 180 * d, 270 * d);
  cairo_close_path(cr);
}

static int draw_wrapped_text(cairo_t *cr, const char *font_desc, const char *text,
                             double x, double y, double max_w,
                             double r, double g, double b, double a) {
  PangoLayout *layout = pango_cairo_create_layout(cr);
  if (!layout) return 0;
  PangoFontDescription *desc = pango_font_description_from_string(font_desc);
  pango_layout_set_font_description(layout, desc);
  pango_font_description_free(desc);
  pango_layout_set_width(layout, (int)(max_w * PANGO_SCALE));
  pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
  pango_layout_set_text(layout, text ? text : "", -1);
  cairo_set_source_rgba(cr, r, g, b, a);
  cairo_move_to(cr, x, y);
  pango_cairo_show_layout(cr, layout);
  int pw = 0, ph = 0;
  pango_layout_get_pixel_size(layout, &pw, &ph);
  g_object_unref(layout);
  return ph;
}

static void render_ui(WaykeyUi *ui) {
  if (!ui || !ui->configured || !ui->surface || !ui->buffers[0]) return;

  int bidx = -1;
  for (int i = 0; i < 2; i++) {
    int cand = (ui->last_buf + 1 + i) & 1;
    if (ui->buffers[cand] && ui->shm_data[cand] && !ui->buf_busy[cand]) {
      bidx = cand;
      break;
    }
  }
  if (bidx < 0) {
    bidx = (ui->last_buf ^ 1) & 1;
    if (!ui->buffers[bidx] || !ui->shm_data[bidx]) bidx = 0;
  }

  int w = ui->width;
  int h = ui->height;
  cairo_surface_t *cs = cairo_image_surface_create_for_data(
      (unsigned char *)ui->shm_data[bidx], CAIRO_FORMAT_ARGB32, w, h, w * 4);
  if (cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(cs);
    return;
  }
  cairo_t *cr = cairo_create(cs);
  if (cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
    cairo_destroy(cr);
    cairo_surface_destroy(cs);
    return;
  }
  const WaykeyTheme *th = &ui->theme;

  /* Translucent obsidian screen veil */
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba(cr, th->void_bg.r, th->void_bg.g, th->void_bg.b, 0.76);
  cairo_paint(cr);
  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

  /* Card dimensions */
  double card_w = (w < 540) ? (w - 40) : 480.0;
  double extra_h = 0.0;
  if (ui->spec.identity_count > 1) extra_h += 38.0;
  if (ui->show_details && ui->spec.caller_info[0]) extra_h += 74.0;
  if (ui->spec.info_banner[0]) extra_h += 28.0;
  if (ui->spec.error_banner[0]) extra_h += 30.0;
  double card_h = 278.0 + extra_h;
  double cx = (w - card_w) * 0.5;
  double cy = (h - card_h) * 0.5;

  /* Subtle drop shadow */
  rounded_rect(cr, cx - 2, cy + 4, card_w + 4, card_h + 4, 14.0);
  cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.45);
  cairo_fill(cr);

  /* Card body */
  rounded_rect(cr, cx, cy, card_w, card_h, 12.0);
  cairo_set_source_rgba(cr, th->surface_bg.r, th->surface_bg.g, th->surface_bg.b, 0.98);
  cairo_fill_preserve(cr);

  /* Accent border */
  if (ui->spec.risk == WAYKEY_RISK_HIGH) {
    cairo_set_source_rgba(cr, 0.92, 0.31, 0.36, 0.92);
  } else if (ui->spec.risk == WAYKEY_RISK_ELEVATED) {
    cairo_set_source_rgba(cr, 0.94, 0.69, 0.24, 0.90);
  } else {
    cairo_set_source_rgba(cr, th->accent.r, th->accent.g, th->accent.b, 0.88);
  }
  cairo_set_line_width(cr, 2.0);
  cairo_stroke(cr);

  double pad = 24.0;
  double inner_w = card_w - pad * 2.0;
  double cur_y = cy + 22.0;

  /* Header title + risk / mode badge */
  const char *hdr = ui->spec.title[0]
                        ? ui->spec.title
                        : (ui->spec.mode == WAYKEY_UI_MODE_KEYRING
                               ? "Unlock ModernWM Keyring"
                               : "Authentication Required");
  draw_wrapped_text(cr, "Sans Bold 12", hdr, cx + pad, cur_y, inner_w - 110.0,
                    0.94, 0.95, 0.97, 1.0);

  const char *badge = (ui->spec.mode == WAYKEY_UI_MODE_KEYRING)
                          ? "WAYKEY VAULT"
                          : waykey_risk_label(ui->spec.risk);
  double bx = cx + card_w - pad - 102.0;
  rounded_rect(cr, bx, cur_y - 2.0, 102.0, 22.0, 6.0);
  if (ui->spec.risk == WAYKEY_RISK_HIGH) {
    cairo_set_source_rgba(cr, 0.88, 0.24, 0.30, 0.22);
  } else if (ui->spec.risk == WAYKEY_RISK_ELEVATED) {
    cairo_set_source_rgba(cr, 0.94, 0.69, 0.24, 0.22);
  } else {
    cairo_set_source_rgba(cr, 0.28, 0.78, 0.88, 0.18);
  }
  cairo_fill(cr);
  draw_wrapped_text(cr, "Monospace Bold 8", badge, bx + 8.0, cur_y + 3.0, 90.0,
                    ui->spec.risk == WAYKEY_RISK_HIGH ? 0.98 :
                    (ui->spec.risk == WAYKEY_RISK_ELEVATED ? 0.98 : 0.56),
                    ui->spec.risk == WAYKEY_RISK_HIGH ? 0.55 :
                    (ui->spec.risk == WAYKEY_RISK_ELEVATED ? 0.80 : 0.90),
                    ui->spec.risk == WAYKEY_RISK_HIGH ? 0.58 :
                    (ui->spec.risk == WAYKEY_RISK_ELEVATED ? 0.42 : 0.96), 1.0);
  cur_y += 32.0;

  /* Action message */
  int msg_h = draw_wrapped_text(cr, "Sans 10", ui->spec.message, cx + pad, cur_y, inner_w,
                                0.82, 0.84, 0.88, 1.0);
  cur_y += (msg_h > 20 ? msg_h : 20) + 12.0;

  /* Identity switcher (if multiple admin users are offered by Polkit) */
  memset(&ui->rc_identity, 0, sizeof(ui->rc_identity));
  if (ui->spec.identity_count > 1) {
    ui->rc_identity = (UiRect){cx + pad, cur_y, inner_w, 28.0};
    rounded_rect(cr, ui->rc_identity.x, ui->rc_identity.y, ui->rc_identity.w, ui->rc_identity.h, 6.0);
    cairo_set_source_rgba(cr, 0.16, 0.17, 0.20, ui->hover_id == 4 ? 1.0 : 0.85);
    cairo_fill(cr);
    char id_line[128];
    const char *uname = ui->spec.identities[ui->spec.selected_identity];
    snprintf(id_line, sizeof(id_line), "Identity: %s  (Tab / Click to switch)", uname);
    draw_wrapped_text(cr, "Monospace 9", id_line, cx + pad + 10.0, cur_y + 6.0, inner_w - 20.0,
                      0.78, 0.86, 0.92, 1.0);
    cur_y += 36.0;
  } else if (ui->spec.identity_count == 1) {
    char id_line[96];
    snprintf(id_line, sizeof(id_line), "Authenticating as: %s", ui->spec.identities[0]);
    draw_wrapped_text(cr, "Monospace 8.5", id_line, cx + pad, cur_y, inner_w, 0.60, 0.65, 0.72, 1.0);
    cur_y += 20.0;
  }

  /* Prompt label + Caps Lock warning */
  const char *plbl = ui->spec.prompt_label[0] ? ui->spec.prompt_label : "Password:";
  draw_wrapped_text(cr, "Sans Bold 9", plbl, cx + pad, cur_y, inner_w - 95.0, 0.88, 0.90, 0.94, 1.0);
  if (ui->caps_lock) {
    draw_wrapped_text(cr, "Monospace Bold 8", "CAPS LOCK", cx + card_w - pad - 76.0, cur_y + 1.0,
                      76.0, 0.96, 0.42, 0.42, 1.0);
  }
  cur_y += 22.0;

  /* Recessed input well */
  rounded_rect(cr, cx + pad, cur_y, inner_w, 40.0, 8.0);
  cairo_set_source_rgba(cr, th->panel_bg.r, th->panel_bg.g, th->panel_bg.b, 1.0);
  cairo_fill_preserve(cr);
  cairo_set_source_rgba(cr, th->accent.r, th->accent.g, th->accent.b, ui->spec.waiting_input ? 0.65 : 0.25);
  cairo_set_line_width(cr, 1.2);
  cairo_stroke(cr);

  if (ui->spec.verifying) {
    draw_wrapped_text(cr, "Monospace 10", "Verifying credentials...", cx + pad + 12.0, cur_y + 11.0,
                      inner_w - 24.0, 0.56, 0.86, 0.94, 1.0);
  } else if (!ui->spec.waiting_input) {
    draw_wrapped_text(cr, "Sans 9.5", "Waiting for authenticator...", cx + pad + 12.0, cur_y + 11.0,
                      inner_w - 24.0, 0.75, 0.82, 0.88, 1.0);
  } else {
    char display_buf[256];
    if (ui->spec.echo_input) {
      size_t cp = ui->secret_len < sizeof(display_buf) - 1 ? ui->secret_len : sizeof(display_buf) - 1;
      if (cp > 0) memcpy(display_buf, ui->secret, cp);
      display_buf[cp] = '\0';
    } else {
      size_t dots = ui->secret_len;
      if (dots > 42) dots = 42;
      size_t pos = 0;
      for (size_t i = 0; i < dots && pos + 4 < sizeof(display_buf); i++) {
        /* UTF-8 bullet U+2022 */
        display_buf[pos++] = (char)0xE2;
        display_buf[pos++] = (char)0x80;
        display_buf[pos++] = (char)0xA2;
      }
      display_buf[pos] = '\0';
    }
    draw_wrapped_text(cr, "Monospace 11", display_buf[0] ? display_buf : "",
                      cx + pad + 12.0, cur_y + 10.0, inner_w - 24.0, 0.96, 0.97, 0.99, 1.0);
    waykey_secure_zero(display_buf, sizeof(display_buf));
  }
  cur_y += 50.0;

  /* PAM Info banner (e.g. fingerprint / FIDO2 touch guidance) */
  if (ui->spec.info_banner[0]) {
    draw_wrapped_text(cr, "Sans 9", ui->spec.info_banner, cx + pad, cur_y, inner_w,
                      0.56, 0.86, 0.94, 1.0);
    cur_y += 26.0;
  }

  /* Inline error banner */
  if (ui->spec.error_banner[0]) {
    draw_wrapped_text(cr, "Sans Bold 9", ui->spec.error_banner, cx + pad, cur_y, inner_w,
                      0.96, 0.42, 0.44, 1.0);
    cur_y += 28.0;
  }

  /* Collapsible Caller Details drawer */
  memset(&ui->rc_details, 0, sizeof(ui->rc_details));
  if (ui->spec.caller_info[0]) {
    ui->rc_details = (UiRect){cx + pad, cur_y, 140.0, 20.0};
    draw_wrapped_text(cr, "Monospace 8.5",
                      ui->show_details ? "[-] Hide Details" : "[+] Caller Details",
                      cx + pad, cur_y, 160.0, 0.56, 0.72, 0.80, 1.0);
    cur_y += 22.0;
    if (ui->show_details) {
      rounded_rect(cr, cx + pad, cur_y, inner_w, 60.0, 6.0);
      cairo_set_source_rgba(cr, 0.08, 0.09, 0.11, 0.92);
      cairo_fill(cr);
      draw_wrapped_text(cr, "Monospace 8", ui->spec.caller_info,
                        cx + pad + 8.0, cur_y + 6.0, inner_w - 16.0, 0.68, 0.73, 0.80, 1.0);
      cur_y += 68.0;
    }
  }

  /* Bottom action buttons */
  double btn_y = cy + card_h - 52.0;
  double btn_w = 124.0;
  double btn_h = 34.0;

  ui->rc_cancel = (UiRect){cx + pad, btn_y, btn_w, btn_h};
  rounded_rect(cr, ui->rc_cancel.x, ui->rc_cancel.y, btn_w, btn_h, 7.0);
  cairo_set_source_rgba(cr, 0.22, 0.23, 0.27, ui->hover_id == 1 ? 1.0 : 0.85);
  cairo_fill(cr);
  draw_wrapped_text(cr, "Sans Bold 9.5", "Cancel (Esc)", ui->rc_cancel.x + 18.0, btn_y + 8.0,
                    btn_w - 16.0, 0.86, 0.88, 0.92, 1.0);

  ui->rc_submit = (UiRect){cx + card_w - pad - btn_w, btn_y, btn_w, btn_h};
  rounded_rect(cr, ui->rc_submit.x, ui->rc_submit.y, btn_w, btn_h, 7.0);
  cairo_set_source_rgba(cr, th->accent.r, th->accent.g, th->accent.b, ui->hover_id == 2 ? 1.0 : 0.88);
  cairo_fill(cr);
  const char *ok_lbl = (ui->spec.mode == WAYKEY_UI_MODE_KEYRING) ? "Unlock" : "Authenticate";
  draw_wrapped_text(cr, "Sans Bold 9.5", ok_lbl, ui->rc_submit.x + 18.0, btn_y + 8.0,
                    btn_w - 16.0, 0.05, 0.07, 0.09, 1.0);

  cairo_destroy(cr);
  cairo_surface_destroy(cs);

  ui->buf_busy[bidx] = true;
  ui->last_buf = bidx;
  wl_surface_attach(ui->surface, ui->buffers[bidx], 0, 0);
  wl_surface_damage_buffer(ui->surface, 0, 0, w, h);
  wl_surface_commit(ui->surface);
  wl_display_flush(ui->display);
  ui->dirty = false;
}

static bool pt_in_rect(double x, double y, UiRect r) {
  return r.w > 0 && r.h > 0 && x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

static void trigger_submit(WaykeyUi *ui) {
  if (!ui || ui->spec.verifying || !ui->spec.waiting_input) return;
  memcpy(ui->submitted_secret, ui->secret, ui->secret_len);
  ui->submitted_secret[ui->secret_len] = '\0';
  ui->submitted_len = ui->secret_len;
  waykey_secure_zero(ui->secret, sizeof(ui->secret));
  ui->secret_len = 0;
  ui->spec.verifying = true;
  ui->spec.error_banner[0] = '\0';
  ui->pending_event = WAYKEY_UI_EVENT_SUBMIT;
  ui->dirty = true;
}

static void trigger_cancel(WaykeyUi *ui) {
  if (!ui) return;
  waykey_secure_zero(ui->secret, sizeof(ui->secret));
  ui->secret_len = 0;
  waykey_secure_zero(ui->submitted_secret, sizeof(ui->submitted_secret));
  ui->submitted_len = 0;
  ui->pending_event = WAYKEY_UI_EVENT_CANCEL;
}

/* ------------------------------------------------------------------ *
 * Wayland Listeners
 * ------------------------------------------------------------------ */

static void ls_configure(void *data, struct zwlr_layer_surface_v1 *surf,
                         uint32_t serial, uint32_t width, uint32_t height) {
  WaykeyUi *ui = (WaykeyUi *)data;
  zwlr_layer_surface_v1_ack_configure(surf, serial);
  if (width == 0) width = 1280;
  if (height == 0) height = 720;
  if ((int)width != ui->width || (int)height != ui->height || !ui->buffers[0]) {
    if (!alloc_shm(ui, (int)width, (int)height)) return;
    ui->width = (int)width;
    ui->height = (int)height;
  }
  ui->configured = true;
  ui->dirty = true;
  render_ui(ui);
}

static void ls_closed(void *data, struct zwlr_layer_surface_v1 *surf) {
  (void)surf;
  WaykeyUi *ui = (WaykeyUi *)data;
  ui->closed = true;
  trigger_cancel(ui);
}

static const struct zwlr_layer_surface_v1_listener ls_listener = {
    .configure = ls_configure,
    .closed = ls_closed,
};

static void kb_keymap(void *data, struct wl_keyboard *kb, uint32_t fmt, int32_t fd, uint32_t size) {
  (void)kb;
  WaykeyUi *ui = (WaykeyUi *)data;
  if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
    close(fd);
    return;
  }
  if (size == 0) {
    close(fd);
    return;
  }
  char *map = (char *)mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map == MAP_FAILED) return;

  if (!ui->xkb_ctx) ui->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (ui->xkb_state) { xkb_state_unref(ui->xkb_state); ui->xkb_state = NULL; }
  if (ui->xkb_keymap) { xkb_keymap_unref(ui->xkb_keymap); ui->xkb_keymap = NULL; }
  if (ui->xkb_ctx) {
    ui->xkb_keymap = xkb_keymap_new_from_string(
        ui->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (ui->xkb_keymap) ui->xkb_state = xkb_state_new(ui->xkb_keymap);
  }
  munmap(map, size);
}

static void kb_enter(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface, struct wl_array *keys) {
  (void)data; (void)kb; (void)serial; (void)surface; (void)keys;
}

static void kb_leave(void *data, struct wl_keyboard *kb, uint32_t serial,
                     struct wl_surface *surface) {
  (void)data; (void)kb; (void)serial; (void)surface;
}

static void kb_key(void *data, struct wl_keyboard *kb, uint32_t serial,
                   uint32_t time, uint32_t key, uint32_t state) {
  (void)kb; (void)serial; (void)time;
  WaykeyUi *ui = (WaykeyUi *)data;
  if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;

  if (key == KEY_ESC) {
    trigger_cancel(ui);
    return;
  }

  if (!ui->xkb_state) {
    if (key == KEY_ENTER || key == KEY_KPENTER) trigger_submit(ui);
    return;
  }

  xkb_keycode_t kc = key + 8;
  xkb_keysym_t sym = xkb_state_key_get_one_sym(ui->xkb_state, kc);
  bool ctrl = xkb_state_mod_name_is_active(ui->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;

  if (sym == XKB_KEY_Escape) {
    trigger_cancel(ui);
    return;
  }
  if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
    trigger_submit(ui);
    return;
  }
  if (sym == XKB_KEY_Tab) {
    if (ui->spec.identity_count > 1 && !ui->spec.verifying) {
      ui->spec.selected_identity = (ui->spec.selected_identity + 1) % ui->spec.identity_count;
      waykey_secure_zero(ui->secret, sizeof(ui->secret));
      ui->secret_len = 0;
      waykey_secure_zero(ui->submitted_secret, sizeof(ui->submitted_secret));
      ui->submitted_len = 0;
      ui->pending_event = WAYKEY_UI_EVENT_IDENTITY_CHANGED;
      ui->dirty = true;
    } else if (ui->spec.caller_info[0]) {
      ui->show_details = !ui->show_details;
      ui->dirty = true;
    }
    return;
  }
  if (!ui->spec.waiting_input || ui->spec.verifying) return;

  if (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U || sym == XKB_KEY_w || sym == XKB_KEY_W)) {
    waykey_secure_zero(ui->secret, sizeof(ui->secret));
    ui->secret_len = 0;
    ui->dirty = true;
    return;
  }
  if (sym == XKB_KEY_BackSpace) {
    if (ui->secret_len > 0) {
      /* Pop last UTF-8 codepoint */
      size_t i = ui->secret_len - 1;
      while (i > 0 && ((unsigned char)ui->secret[i] & 0xC0) == 0x80) i--;
      waykey_secure_zero(ui->secret + i, ui->secret_len - i);
      ui->secret_len = i;
      ui->dirty = true;
    }
    return;
  }

  char utf8[16] = "";
  int n = xkb_state_key_get_utf8(ui->xkb_state, kc, utf8, sizeof(utf8));
  if (n > 0 && n < (int)sizeof(utf8) && (unsigned char)utf8[0] >= 0x20 && utf8[0] != 0x7F) {
    if (ui->secret_len + (size_t)n <= WAYKEY_MAX_PASS_LEN) {
      memcpy(ui->secret + ui->secret_len, utf8, (size_t)n);
      ui->secret_len += (size_t)n;
      ui->secret[ui->secret_len] = '\0';
      ui->spec.error_banner[0] = '\0';
      ui->dirty = true;
    }
  }
  explicit_bzero(utf8, sizeof(utf8)); /* don't leave keystrokes on the stack */
}

static void kb_modifiers(void *data, struct wl_keyboard *kb, uint32_t serial,
                         uint32_t depressed, uint32_t latched, uint32_t locked, uint32_t group) {
  (void)kb; (void)serial;
  WaykeyUi *ui = (WaykeyUi *)data;
  if (!ui->xkb_state) return;
  xkb_state_update_mask(ui->xkb_state, depressed, latched, locked, 0, 0, group);
  bool caps = xkb_state_mod_name_is_active(ui->xkb_state, XKB_MOD_NAME_CAPS, XKB_STATE_MODS_LOCKED) > 0;
  if (caps != ui->caps_lock) {
    ui->caps_lock = caps;
    ui->dirty = true;
  }
}

static void kb_repeat_info(void *data, struct wl_keyboard *kb, int32_t rate, int32_t delay) {
  (void)data; (void)kb; (void)rate; (void)delay;
}

static const struct wl_keyboard_listener kb_listener = {
    .keymap = kb_keymap,
    .enter = kb_enter,
    .leave = kb_leave,
    .key = kb_key,
    .modifiers = kb_modifiers,
    .repeat_info = kb_repeat_info,
};

static void ptr_enter(void *data, struct wl_pointer *ptr, uint32_t serial,
                      struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
  (void)ptr; (void)serial; (void)surface;
  WaykeyUi *ui = (WaykeyUi *)data;
  ui->ptr_x = wl_fixed_to_double(sx);
  ui->ptr_y = wl_fixed_to_double(sy);
}

static void ptr_leave(void *data, struct wl_pointer *ptr, uint32_t serial,
                      struct wl_surface *surface) {
  (void)ptr; (void)serial; (void)surface;
  WaykeyUi *ui = (WaykeyUi *)data;
  if (ui->hover_id != 0) {
    ui->hover_id = 0;
    ui->dirty = true;
  }
}

static void ptr_motion(void *data, struct wl_pointer *ptr, uint32_t time,
                       wl_fixed_t sx, wl_fixed_t sy) {
  (void)ptr; (void)time;
  WaykeyUi *ui = (WaykeyUi *)data;
  ui->ptr_x = wl_fixed_to_double(sx);
  ui->ptr_y = wl_fixed_to_double(sy);
  int nh = 0;
  if (pt_in_rect(ui->ptr_x, ui->ptr_y, ui->rc_cancel)) nh = 1;
  else if (pt_in_rect(ui->ptr_x, ui->ptr_y, ui->rc_submit)) nh = 2;
  else if (pt_in_rect(ui->ptr_x, ui->ptr_y, ui->rc_details)) nh = 3;
  else if (pt_in_rect(ui->ptr_x, ui->ptr_y, ui->rc_identity)) nh = 4;
  if (nh != ui->hover_id) {
    ui->hover_id = nh;
    ui->dirty = true;
  }
}

static void ptr_button(void *data, struct wl_pointer *ptr, uint32_t serial,
                       uint32_t time, uint32_t button, uint32_t state) {
  (void)ptr; (void)serial; (void)time;
  WaykeyUi *ui = (WaykeyUi *)data;
  if (button != BTN_LEFT || state != WL_POINTER_BUTTON_STATE_PRESSED) return;
  if (pt_in_rect(ui->ptr_x, ui->ptr_y, ui->rc_cancel)) {
    trigger_cancel(ui);
  } else if (pt_in_rect(ui->ptr_x, ui->ptr_y, ui->rc_submit)) {
    trigger_submit(ui);
  } else if (pt_in_rect(ui->ptr_x, ui->ptr_y, ui->rc_details)) {
    ui->show_details = !ui->show_details;
    ui->dirty = true;
  } else if (pt_in_rect(ui->ptr_x, ui->ptr_y, ui->rc_identity) && ui->spec.identity_count > 1 && !ui->spec.verifying) {
    ui->spec.selected_identity = (ui->spec.selected_identity + 1) % ui->spec.identity_count;
    waykey_secure_zero(ui->secret, sizeof(ui->secret));
    ui->secret_len = 0;
    waykey_secure_zero(ui->submitted_secret, sizeof(ui->submitted_secret));
    ui->submitted_len = 0;
    ui->pending_event = WAYKEY_UI_EVENT_IDENTITY_CHANGED;
    ui->dirty = true;
  }
}

static void ptr_axis(void *data, struct wl_pointer *ptr, uint32_t time,
                     uint32_t axis, wl_fixed_t val) {
  (void)data; (void)ptr; (void)time; (void)axis; (void)val;
}

static void ptr_frame(void *data, struct wl_pointer *ptr) { (void)data; (void)ptr; }
static void ptr_axis_src(void *data, struct wl_pointer *ptr, uint32_t src) { (void)data; (void)ptr; (void)src; }
static void ptr_axis_stop(void *data, struct wl_pointer *ptr, uint32_t t, uint32_t a) { (void)data; (void)ptr; (void)t; (void)a; }
static void ptr_axis_disc(void *data, struct wl_pointer *ptr, uint32_t a, int32_t d) { (void)data; (void)ptr; (void)a; (void)d; }

static const struct wl_pointer_listener ptr_listener = {
    .enter = ptr_enter,
    .leave = ptr_leave,
    .motion = ptr_motion,
    .button = ptr_button,
    .axis = ptr_axis,
    .frame = ptr_frame,
    .axis_source = ptr_axis_src,
    .axis_stop = ptr_axis_stop,
    .axis_discrete = ptr_axis_disc,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
  WaykeyUi *ui = (WaykeyUi *)data;
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !ui->keyboard) {
    ui->keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(ui->keyboard, &kb_listener, ui);
  }
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !ui->pointer) {
    ui->pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(ui->pointer, &ptr_listener, ui);
  }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
  (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = seat_caps,
    .name = seat_name,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t version) {
  WaykeyUi *ui = (WaykeyUi *)data;
  if (strcmp(iface, wl_compositor_interface.name) == 0) {
    uint32_t v = version < 4 ? version : 4;
    ui->compositor = (struct wl_compositor *)wl_registry_bind(reg, name, &wl_compositor_interface, v);
  } else if (strcmp(iface, wl_shm_interface.name) == 0) {
    ui->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
  } else if (strcmp(iface, wl_seat_interface.name) == 0) {
    uint32_t v = version < 5 ? version : 5;
    ui->seat = (struct wl_seat *)wl_registry_bind(reg, name, &wl_seat_interface, v);
    wl_seat_add_listener(ui->seat, &seat_listener, ui);
  } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
    uint32_t v = version < 4 ? version : 4;
    ui->layer_shell = (struct zwlr_layer_shell_v1 *)wl_registry_bind(
        reg, name, &zwlr_layer_shell_v1_interface, v);
  }
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
  (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

/* ------------------------------------------------------------------ *
 * Public API
 * ------------------------------------------------------------------ */

WaykeyUi *waykey_ui_open(const WaykeyUiSpec *spec) {
  if (!spec) return NULL;
  WaykeyUi *ui = (WaykeyUi *)calloc(1, sizeof(WaykeyUi));
  if (!ui) return NULL;
  ui->shm_fd[0] = -1;
  ui->shm_fd[1] = -1;
  ui->spec = *spec;
  load_waykey_theme(&ui->theme);
  waykey_lock_mem(ui->secret, sizeof(ui->secret));
  waykey_lock_mem(ui->submitted_secret, sizeof(ui->submitted_secret));

  ui->display = connect_wayland_display();
  if (!ui->display) {
    waykey_ui_close(ui);
    return NULL;
  }

  ui->registry = wl_display_get_registry(ui->display);
  wl_registry_add_listener(ui->registry, &reg_listener, ui);
  if (wl_display_roundtrip(ui->display) < 0 ||
      !ui->compositor || !ui->shm || !ui->layer_shell) {
    waykey_ui_close(ui);
    return NULL;
  }

  ui->surface = wl_compositor_create_surface(ui->compositor);
  if (!ui->surface) {
    waykey_ui_close(ui);
    return NULL;
  }

  ui->layer_surface = zwlr_layer_shell_v1_get_layer_surface(
      ui->layer_shell, ui->surface, NULL,
      ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "waykey");
  if (!ui->layer_surface) {
    waykey_ui_close(ui);
    return NULL;
  }

  zwlr_layer_surface_v1_add_listener(ui->layer_surface, &ls_listener, ui);
  zwlr_layer_surface_v1_set_anchor(ui->layer_surface,
                                   ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP |
                                   ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
                                   ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT |
                                   ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
  zwlr_layer_surface_v1_set_exclusive_zone(ui->layer_surface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      ui->layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
  wl_surface_commit(ui->surface);

  if (wl_display_roundtrip(ui->display) < 0 || !ui->configured) {
    waykey_ui_close(ui);
    return NULL;
  }

  return ui;
}

void waykey_ui_close(WaykeyUi *ui) {
  if (!ui) return;
  waykey_secure_zero(ui->secret, sizeof(ui->secret));
  waykey_secure_zero(ui->submitted_secret, sizeof(ui->submitted_secret));
  waykey_unlock_mem(ui->secret, sizeof(ui->secret));
  waykey_unlock_mem(ui->submitted_secret, sizeof(ui->submitted_secret));

  if (ui->xkb_state) xkb_state_unref(ui->xkb_state);
  if (ui->xkb_keymap) xkb_keymap_unref(ui->xkb_keymap);
  if (ui->xkb_ctx) xkb_context_unref(ui->xkb_ctx);

  if (ui->keyboard) wl_keyboard_destroy(ui->keyboard);
  if (ui->pointer) wl_pointer_destroy(ui->pointer);
  if (ui->seat) wl_seat_destroy(ui->seat);
  if (ui->layer_surface) zwlr_layer_surface_v1_destroy(ui->layer_surface);
  if (ui->surface) wl_surface_destroy(ui->surface);
  destroy_shm(ui);
  if (ui->layer_shell) zwlr_layer_shell_v1_destroy(ui->layer_shell);
  if (ui->compositor) wl_compositor_destroy(ui->compositor);
  if (ui->shm) wl_shm_destroy(ui->shm);
  if (ui->registry) wl_registry_destroy(ui->registry);
  if (ui->display) wl_display_disconnect(ui->display);
  free(ui);
}

void waykey_ui_set_prompt(WaykeyUi *ui, const char *prompt_label, bool echo_input, bool waiting_input) {
  if (!ui) return;
  snprintf(ui->spec.prompt_label, sizeof(ui->spec.prompt_label), "%s",
           (prompt_label && prompt_label[0]) ? prompt_label : "Password:");
  ui->spec.echo_input = echo_input;
  ui->spec.waiting_input = waiting_input;
  ui->spec.verifying = false;
  ui->dirty = true;
  if (ui->configured) render_ui(ui);
}

void waykey_ui_set_info(WaykeyUi *ui, const char *info_msg) {
  if (!ui) return;
  snprintf(ui->spec.info_banner, sizeof(ui->spec.info_banner), "%s", info_msg ? info_msg : "");
  ui->dirty = true;
  if (ui->configured) render_ui(ui);
}

void waykey_ui_set_error(WaykeyUi *ui, const char *err_msg) {
  if (!ui) return;
  snprintf(ui->spec.error_banner, sizeof(ui->spec.error_banner), "%s", err_msg ? err_msg : "");
  waykey_secure_zero(ui->secret, sizeof(ui->secret));
  ui->secret_len = 0;
  ui->spec.verifying = false;
  if (ui->spec.mode == WAYKEY_UI_MODE_KEYRING) {
    ui->spec.waiting_input = true;
  }
  ui->dirty = true;
  if (ui->configured) render_ui(ui);
}

void waykey_ui_set_verifying(WaykeyUi *ui, bool verifying) {
  if (!ui) return;
  ui->spec.verifying = verifying;
  ui->dirty = true;
  if (ui->configured) render_ui(ui);
}

int waykey_ui_get_fd(const WaykeyUi *ui) {
  return (ui && ui->display) ? wl_display_get_fd(ui->display) : -1;
}

bool waykey_ui_flush(WaykeyUi *ui) {
  if (!ui || !ui->display || ui->closed) return false;
  if (wl_display_flush(ui->display) < 0 && errno != EAGAIN) return false;
  return true;
}

bool waykey_ui_dispatch(WaykeyUi *ui) {
  if (!ui || !ui->display || ui->closed) return false;
  while (wl_display_prepare_read(ui->display) != 0) {
    if (wl_display_dispatch_pending(ui->display) < 0) return false;
  }
  if (wl_display_flush(ui->display) < 0 && errno != EAGAIN) {
    wl_display_cancel_read(ui->display);
    return false;
  }
  if (wl_display_read_events(ui->display) < 0) return false;
  if (wl_display_dispatch_pending(ui->display) < 0) return false;
  if (ui->dirty && ui->configured) {
    render_ui(ui);
  }
  return !ui->closed;
}

WaykeyUiEventType waykey_ui_take_event(WaykeyUi *ui,
                                       char *out_secret,
                                       size_t out_secret_sz,
                                       int *out_selected_identity) {
  if (!ui) return WAYKEY_UI_EVENT_NONE;
  WaykeyUiEventType ev = ui->pending_event;
  ui->pending_event = WAYKEY_UI_EVENT_NONE;
  if (out_selected_identity) *out_selected_identity = ui->spec.selected_identity;
  if (ev == WAYKEY_UI_EVENT_SUBMIT && out_secret && out_secret_sz > 0) {
    size_t copy_n = ui->submitted_len;
    if (copy_n >= out_secret_sz) copy_n = out_secret_sz - 1;
    memcpy(out_secret, ui->submitted_secret, copy_n);
    out_secret[copy_n] = '\0';
    waykey_secure_zero(ui->submitted_secret, sizeof(ui->submitted_secret));
    ui->submitted_len = 0;
  }
  return ev;
}
