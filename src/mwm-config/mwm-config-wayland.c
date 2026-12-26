#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mwm-config-engine.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <limits.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cairo/cairo.h>
#include <pango/pangocairo.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>
#include "modernwm-common.h"
#include "modernwm-img.h"

#include "xdg-shell-client-protocol.h"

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

/*
 * Native Wayland + PangoCairo GUI backend for mwm-config-cli (ModernWM Configuration).
 * Features clean Look & Feel tabs, built-in visual Wallpaper Picker with thumbnails,
 * interactive Chromatic HSV Color Wheel, live 8-style Border Preview, live 7-layout
 * Tiling Wireframe Preview, draggable sliders, smooth scrolling, and inline editors.
 */

typedef enum {
  GW_LABEL = 0,
  GW_FRAME,
  GW_PALETTE_CARD,
  GW_TOGGLE_CARD,
  GW_SEGMENT_BTN,
  GW_SLIDER_CARD,
  GW_INPUT_BOX,
  GW_TRISTATE_BTN,
  GW_OPTNUM_BOX,
  GW_ACCENT_BTN,
  GW_DANGER_ICON_BTN,
  GW_INFO_BOX,
  GW_COLOR_SWATCH,
  GW_WALLPAPER_CARD,
  GW_ACTION_BTN,
  GW_BORDER_PREVIEW,
  GW_LAYOUT_PREVIEW,
  GW_LOCK_PREVIEW,
} GuiWidgetKind;

typedef enum {
  ACT_NONE = 0,
  ACT_WP_RESCAN,
  ACT_WP_APPLY,
  ACT_WP_CLEAR,
  ACT_LOCK_NOW,
  ACT_LOCK_WP_CLEAR,
} GuiActionId;

typedef struct {
  int id;
  GuiWidgetKind kind;
  bool focusable;
  int x, y, w, h; /* Virtual coordinates inside right scrollable canvas */

  char label[96];
  char sublabel[128];
  char placeholder[96];
  Rgb card_bg;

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
  bool format_duration;
  bool show_passes_suffix;
  int *passes_ptr;
  bool use_on_off; /* [on]/[off] vs [true]/[false] */
  bool is_hex_opt;
  bool is_palette_hex;
  bool swatch_allow_empty;
  Rgb swatch_fallback;
  int wp_idx;
  GuiActionId action_id;
} GuiWidget;

#define MAX_WP_THUMBS 32
typedef struct {
  char path[512];
  bool attempted;
  cairo_surface_t *surf;
} WpThumb;

typedef struct {
  struct wl_buffer *wl_buf;
  void *data;
  size_t size;
  int w;
  int h;
  bool busy;
} ShmBuf;

typedef enum {
  CUR_ARROW = 0,
  CUR_HAND,
  CUR_IBEAM,
} CursorShape;

typedef struct {
  int header_h;
  int footer_h;
  int side_w;
  int body_y;
  int body_h;
  int right_x;
  int right_w;
  int save_x, save_y, save_w, save_h;
  int sb_x, sb_y, sb_w, sb_h;
  int side_tabs_y;
  int side_tabs_h;
  int side_tab_h;
  int side_tab_gap;
} GuiGeom;

typedef struct {
  struct wl_output *out;
  uint32_t name;
  int scale;
} WOutput;

typedef struct {
  ModernwmConfigState *state;
  const char *config_dir;
  const char *config_path;
  char display_path[600];

  /* Wayland globals */
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  uint32_t compositor_ver;
  struct wl_shm *shm;
  struct xdg_wm_base *wm_base;
  struct wl_seat *seat;
  struct wl_pointer *pointer;
  struct wl_keyboard *keyboard;
  int output_scale;

  /* Window surface */
  struct wl_surface *surface;
  struct xdg_surface *xdg_surface;
  struct xdg_toplevel *xdg_toplevel;
  ShmBuf bufs[2];

  /* Software cursor surface */
  struct wl_surface *cursor_surface;
  ShmBuf cursor_bufs[3];
  CursorShape current_cursor;
  uint32_t pointer_enter_serial;
  bool pointer_inside;

  /* Window state */
  bool running;
  bool configured;
  int pending_w;
  int pending_h;
  int win_w;
  int win_h;
  bool need_redraw;

  /* Keyboard / XKB */
  struct xkb_context *xkb_ctx;
  struct xkb_keymap *xkb_keymap;
  struct xkb_state *xkb_state;
  int repeat_rate;
  int repeat_delay;
  uint32_t repeat_key;
  int64_t next_repeat_ms;

  /* Pointer coordinates & drags */
  double ptr_x;
  double ptr_y;
  bool btn_left_down;
  int drag_slider_idx;
  bool drag_scrollbar;
  int drag_sb_offset;

  /* UI state */
  int tab_idx;
  int focus_idx;
  bool kbd_focus_visible;
  int scroll_y;
  int side_scroll;
  int hover_tab;
  int hover_widget_id;
  bool hover_save;
  bool editing_str;
  char edit_buf[512];
  int edit_cursor; /* byte offset in edit_buf */
  bool dirty;
  bool reloaded_flash;
  int64_t flash_expire_ms;
  char status_msg[512];

  GuiWidget widgets[MAX_WIDGETS];
  int wcount;
  int canvas_h;
  int scroll_to_bottom_pending;

  /* Chromatic HSV Color Wheel Modal state */
  bool picker_open;
  char *picker_target;
  size_t picker_cap;
  bool picker_allow_empty;
  bool picker_is_palette;
  char picker_title[64];
  double picker_h; /* 0..360 */
  double picker_s; /* 0..1 */
  double picker_v; /* 0..1 */
  int picker_drag_mode; /* 0=none, 1=wheel, 2=value bar */
  cairo_surface_t *wheel_surf;

  /* Wallpaper Picker thumbnail cache */
  WpThumb wp_thumbs[MAX_WP_THUMBS];

  /* tracked bound wl_output proxies by registry name */
  WOutput *outputs;
  int output_count;
  int output_cap;
  /* outputs currently entered by app->surface (for output_scale) */
  struct wl_output **surf_outputs;
  int surf_output_count;
  int surf_output_cap;
} WaylandGui;


static int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000LL + (int64_t)(ts.tv_nsec / 1000000LL);
}

static void build_display_path(const char *path, char *out, size_t cap) {
  const char *home = getenv("HOME");
  if (home && home[0]) {
    size_t hlen = strlen(home);
    if (strncmp(path, home, hlen) == 0 && (path[hlen] == '/' || path[hlen] == '\0')) {
      snprintf(out, cap, "~%s", path + hlen);
      return;
    }
  }
  mwm_cfg_safe_copy(out, cap, path);
}

/* ---------- Shared Memory Buffer Management ---------- */

static int create_shm_fd(size_t size) {
  int fd = -1;
#ifdef __NR_memfd_create
  fd = (int)syscall(__NR_memfd_create, "mwm-config-shm", MFD_CLOEXEC);
#endif
  if (fd < 0) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    char tmpl[512];
    /* check snprintf truncation before mkstemp; prefer XDG_RUNTIME_DIR (no /tmp fallback) */
    int tn;
    if (rt && rt[0]) tn = snprintf(tmpl, sizeof(tmpl), "%s/mwm-config-XXXXXX", rt);
    else tn = snprintf(tmpl, sizeof(tmpl), "/tmp/mwm-config-XXXXXX");
    if (tn <= 0 || (size_t)tn >= sizeof(tmpl)) return -1;
    fd = mkstemp(tmpl);
    if (fd >= 0) {
      fcntl(fd, F_SETFD, FD_CLOEXEC);
      unlink(tmpl);
    }
  }
  if (fd < 0) return -1;
  while (ftruncate(fd, (off_t)size) < 0) {
    if (errno == EINTR) continue;
    close(fd);
    return -1;
  }
  return fd;
}

static void shm_buf_destroy(ShmBuf *b) {
  if (!b) return;
  if (b->wl_buf) {
    wl_buffer_destroy(b->wl_buf);
    b->wl_buf = NULL;
  }
  if (b->data && b->data != MAP_FAILED && b->size > 0) {
    munmap(b->data, b->size);
    b->data = NULL;
  }
  b->size = 0;
  b->w = 0;
  b->h = 0;
  b->busy = false;
}

static void buf_release(void *data, struct wl_buffer *wl_buffer) {
  (void)wl_buffer;
  ShmBuf *b = (ShmBuf *)data;
  b->busy = false;
}

static const struct wl_buffer_listener buf_listener = {
  .release = buf_release,
};

static bool shm_buf_ensure(WaylandGui *app, ShmBuf *b, int w, int h) {
  if (b->wl_buf && b->w == w && b->h == h) return true;
  shm_buf_destroy(b);

  /* validate w,h; guard int32 truncation + size overflow */
  if (w <= 0 || h <= 0) return false;
  if ((size_t)w > (size_t)INT32_MAX / 4u || (size_t)h > (size_t)INT32_MAX) return false;
  size_t stride = (size_t)w * 4u;
  if (stride != 0 && (size_t)h > (size_t)INT32_MAX / stride) return false;   /* sz overflow */
  size_t sz = stride * (size_t)h;
  if (sz == 0 || sz > (size_t)INT32_MAX) return false;                       /* int32 truncation */
  int fd = create_shm_fd(sz);
  if (fd < 0) return false;

  void *mem = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mem == MAP_FAILED) {
    close(fd);
    return false;
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)sz);
  close(fd);
  if (!pool) {
    munmap(mem, sz);
    return false;
  }
  struct wl_buffer *wb = wl_shm_pool_create_buffer(pool, 0, w, h, (int32_t)stride,
                                                   WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  if (!wb) {
    munmap(mem, sz);
    return false;
  }
  wl_buffer_add_listener(wb, &buf_listener, b);
  b->wl_buf = wb;
  b->data = mem;
  b->size = sz;
  b->w = w;
  b->h = h;
  b->busy = false;
  return true;
}

static ShmBuf *acquire_free_buf(WaylandGui *app, int w, int h) {
  for (int i = 0; i < 2; i++) {
    if (!app->bufs[i].busy) {
      if (shm_buf_ensure(app, &app->bufs[i], w, h)) return &app->bufs[i];
    }
  }
  if (shm_buf_ensure(app, &app->bufs[0], w, h)) return &app->bufs[0];
  return NULL;
}

/* ---------- Cairo Drawing & Typography Helpers ---------- */

static void set_rgb(cairo_t *cr, Rgb c) {
  cairo_set_source_rgb(cr, c.r / 255.0, c.g / 255.0, c.b / 255.0);
}

static void set_rgba(cairo_t *cr, Rgb c, double a) {
  cairo_set_source_rgba(cr, c.r / 255.0, c.g / 255.0, c.b / 255.0, a);
}

static void fill_rect(cairo_t *cr, double x, double y, double w, double h, Rgb c) {
  set_rgb(cr, c);
  cairo_rectangle(cr, x, y, w, h);
  cairo_fill(cr);
}

static void cairo_rounded_rect_path(cairo_t *cr, double x, double y, double w, double h, double r) {
  double mr = fmin(w, h) * 0.5;
  if (r > mr) r = mr;
  if (r < 0.5) {
    cairo_rectangle(cr, x, y, w, h);
    return;
  }
  cairo_new_sub_path(cr);
  cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0.0);
  cairo_arc(cr, x + w - r, y + h - r, r, 0.0, M_PI * 0.5);
  cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
  cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
  cairo_close_path(cr);
}

static void fill_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r, Rgb c) {
  if (w <= 0 || h <= 0) return;
  cairo_rounded_rect_path(cr, x, y, w, h, r);
  set_rgb(cr, c);
  cairo_fill(cr);
}

static void stroke_rounded_box(cairo_t *cr, double x, double y, double w, double h, double r, Rgb c, double lw) {
  if (w < 2 || h < 2) return;
  cairo_save(cr);
  cairo_set_line_width(cr, lw);
  set_rgb(cr, c);
  double half = lw * 0.5;
  cairo_rounded_rect_path(cr, x + half, y + half, w - lw, h - lw, fmax(0.0, r - half));
  cairo_stroke(cr);
  cairo_restore(cr);
}

static void draw_rounded_card(cairo_t *cr, int x, int y, int w, int h, double r, Rgb fill, Rgb border) {
  fill_rounded_rect(cr, (double)x, (double)y, (double)w, (double)h, r, fill);
  stroke_rounded_box(cr, (double)x, (double)y, (double)w, (double)h, r, border, 1.0);
}

static void draw_box_card(cairo_t *cr, int x, int y, int w, int h, Rgb fill, Rgb border) {
  draw_rounded_card(cr, x, y, w, h, 7.0, fill, border);
}

static Rgb hsv_to_rgb(double h_deg, double s, double v) {
  while (h_deg < 0.0) h_deg += 360.0;
  while (h_deg >= 360.0) h_deg -= 360.0;
  s = mwm_cfg_clamp_d(s, 0.0, 1.0);
  v = mwm_cfg_clamp_d(v, 0.0, 1.0);
  double c = v * s;
  double hp = h_deg / 60.0;
  double x = c * (1.0 - fabs(fmod(hp, 2.0) - 1.0));
  double m = v - c;
  double r = 0.0, g = 0.0, b = 0.0;
  if (hp < 1.0) { r = c; g = x; }
  else if (hp < 2.0) { r = x; g = c; }
  else if (hp < 3.0) { g = c; b = x; }
  else if (hp < 4.0) { g = x; b = c; }
  else if (hp < 5.0) { r = x; b = c; }
  else { r = c; b = x; }
  Rgb out;
  out.r = mwm_cfg_clamp_i((int)lround((r + m) * 255.0), 0, 255);
  out.g = mwm_cfg_clamp_i((int)lround((g + m) * 255.0), 0, 255);
  out.b = mwm_cfg_clamp_i((int)lround((b + m) * 255.0), 0, 255);
  return out;
}

static void rgb_to_hsv(Rgb c, double *h, double *s, double *v) {
  double r = c.r / 255.0, g = c.g / 255.0, b = c.b / 255.0;
  double mx = fmax(r, fmax(g, b));
  double mn = fmin(r, fmin(g, b));
  double d = mx - mn;
  *v = mx;
  *s = (mx > 1e-6) ? (d / mx) : 0.0;
  if (d < 1e-6) {
    *h = 0.0;
  } else if (mx == r) {
    *h = 60.0 * fmod((g - b) / d + 6.0, 6.0);
  } else if (mx == g) {
    *h = 60.0 * ((b - r) / d + 2.0);
  } else {
    *h = 60.0 * ((r - g) / d + 4.0);
  }
}

static void draw_styled_box_card(cairo_t *cr, int x, int y, int w, int h,
                                 Rgb fill, const char *style,
                                 Rgb col_a, Rgb col_b) {
  double r = 8.0;
  fill_rounded_rect(cr, (double)x, (double)y, (double)w, (double)h, r, fill);
  if (w < 4 || h < 4) return;
  cairo_save(cr);
  double lw = 1.4;
  double half = lw * 0.5;
  cairo_set_line_width(cr, lw);
  cairo_rounded_rect_path(cr, (double)x + half, (double)y + half,
                          (double)w - lw, (double)h - lw, fmax(0.0, r - half));

  if (style && strcmp(style, "solid") == 0) {
    set_rgb(cr, col_a);
    cairo_stroke(cr);
  } else if (style && (strcmp(style, "chromatic-ring") == 0 || strcmp(style, "chromatic-gradient") == 0)) {
    cairo_pattern_t *pat = cairo_pattern_create_linear((double)x, (double)y, (double)(x + w), (double)(y + h));
    cairo_pattern_add_color_stop_rgb(pat, 0.0, 0.13, 0.83, 0.93);
    cairo_pattern_add_color_stop_rgb(pat, 0.35, 0.65, 0.55, 0.98);
    cairo_pattern_add_color_stop_rgb(pat, 0.70, 0.96, 0.45, 0.71);
    cairo_pattern_add_color_stop_rgb(pat, 1.0, 0.20, 0.83, 0.60);
    cairo_set_source(cr, pat);
    cairo_stroke(cr);
    cairo_pattern_destroy(pat);
  } else if (style && strcmp(style, "double-frame") == 0) {
    set_rgb(cr, col_a);
    cairo_stroke(cr);
    if (w > 10 && h > 10) {
      set_rgba(cr, col_b, 0.65);
      cairo_set_line_width(cr, 1.0);
      cairo_rounded_rect_path(cr, (double)x + 3.0, (double)y + 3.0,
                              (double)w - 6.0, (double)h - 6.0, fmax(0.0, r - 3.0));
      cairo_stroke(cr);
    }
  } else {
    cairo_pattern_t *pat = cairo_pattern_create_linear((double)x, (double)y, (double)(x + w), (double)(y + h));
    cairo_pattern_add_color_stop_rgb(pat, 0.0, col_a.r / 255.0, col_a.g / 255.0, col_a.b / 255.0);
    cairo_pattern_add_color_stop_rgb(pat, 1.0, col_b.r / 255.0, col_b.g / 255.0, col_b.b / 255.0);
    cairo_set_source(cr, pat);
    cairo_stroke(cr);
    cairo_pattern_destroy(pat);
  }
  cairo_restore(cr);
}

static void draw_toggle_pill(cairo_t *cr, double x, double y, bool on, const MwmPalette *pal) {
  double pw = 34.0, ph = 18.0, pr = 9.0;
  Rgb track = on ? pal->accent : mwm_cfg_mix_rgb(pal->border, pal->void_bg, 0.35);
  fill_rounded_rect(cr, x, y, pw, ph, pr, track);
  if (!on) {
    stroke_rounded_box(cr, x, y, pw, ph, pr, pal->border, 1.0);
  }
  double kx = on ? (x + pw - 9.0) : (x + 9.0);
  double ky = y + ph * 0.5;
  cairo_save(cr);
  cairo_arc(cr, kx, ky, 6.2, 0, 2.0 * M_PI);
  Rgb knob = on ? pal->void_bg : pal->text;
  set_rgb(cr, knob);
  cairo_fill(cr);
  cairo_restore(cr);
}

static void draw_modern_emblem(cairo_t *cr, double x, double y, double sz, const MwmPalette *pal) {
  fill_rounded_rect(cr, x, y, sz, sz, 7.0, pal->surface_bg);
  cairo_save(cr);
  cairo_pattern_t *pat = cairo_pattern_create_linear(x, y, x + sz, y + sz);
  cairo_pattern_add_color_stop_rgb(pat, 0.0, 0.13, 0.83, 0.93);
  cairo_pattern_add_color_stop_rgb(pat, 0.5, 0.65, 0.55, 0.98);
  cairo_pattern_add_color_stop_rgb(pat, 1.0, 0.96, 0.45, 0.71);
  cairo_set_source(cr, pat);
  cairo_set_line_width(cr, 1.5);
  cairo_rounded_rect_path(cr, x + 0.75, y + 0.75, sz - 1.5, sz - 1.5, 6.25);
  cairo_stroke(cr);
  cairo_pattern_destroy(pat);

  /* Crisp geometric M mark */
  set_rgb(cr, pal->text);
  cairo_set_line_width(cr, 2.0);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  double pad = sz * 0.27;
  cairo_move_to(cr, x + pad, y + sz - pad);
  cairo_line_to(cr, x + pad, y + pad);
  cairo_line_to(cr, x + sz * 0.5, y + sz * 0.54);
  cairo_line_to(cr, x + sz - pad, y + pad);
  cairo_line_to(cr, x + sz - pad, y + sz - pad);
  cairo_stroke(cr);
  cairo_restore(cr);
}

static void clear_wp_thumbs(WaylandGui *app) {
  for (int i = 0; i < MAX_WP_THUMBS; i++) {
    if (app->wp_thumbs[i].surf) {
      cairo_surface_destroy(app->wp_thumbs[i].surf);
      app->wp_thumbs[i].surf = NULL;
    }
    app->wp_thumbs[i].path[0] = '\0';
    app->wp_thumbs[i].attempted = false;
  }
}

static cairo_surface_t *get_wp_thumb(WaylandGui *app, int idx, const char *path) {
  if (idx < 0 || idx >= MAX_WP_THUMBS || !path || !path[0]) return NULL;
  WpThumb *slot = &app->wp_thumbs[idx];
  if (slot->attempted && strcmp(slot->path, path) == 0) return slot->surf;
  if (slot->surf) {
    cairo_surface_destroy(slot->surf);
    slot->surf = NULL;
  }
  mwm_cfg_safe_copy(slot->path, sizeof(slot->path), path);
  slot->attempted = true;

  const int tw = 176, th = 104;
  uint32_t *pix = NULL;
  int pw = 0, ph = 0;
  if (modernwm_img_load_scaled_argb(path, tw, th, true, true, &pix, &pw, &ph)) {
    cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
    if (cs && cairo_surface_status(cs) == CAIRO_STATUS_SUCCESS) {
      cairo_surface_flush(cs);
      unsigned char *dst = cairo_image_surface_get_data(cs);
      int ds = cairo_image_surface_get_stride(cs);
      if (dst && ds >= pw * 4) {
        for (int y = 0; y < ph; y++) {
          const uint32_t *sr = pix + (size_t)y * (size_t)pw;
          uint32_t *dr = (uint32_t *)(dst + (size_t)y * (size_t)ds);
          for (int x = 0; x < pw; x++) {
            uint32_t c = sr[x];
            uint32_t a = (c >> 24) & 0xFFu;
            uint32_t r = (((c >> 16) & 0xFFu) * a + 127u) / 255u;
            uint32_t g = (((c >> 8) & 0xFFu) * a + 127u) / 255u;
            uint32_t b = ((c & 0xFFu) * a + 127u) / 255u;
            dr[x] = (a << 24) | (r << 16) | (g << 8) | b;
          }
        }
        cairo_surface_mark_dirty(cs);
        slot->surf = cs;
      } else {
        cairo_surface_destroy(cs);
      }
    } else if (cs) {
      cairo_surface_destroy(cs);
    }
    free(pix);
  }
  return slot->surf;
}

static void ensure_wheel_surface(WaylandGui *app) {
  if (app->wheel_surf) return;
  const int sz = 184;
  const double cx = sz * 0.5, cy = sz * 0.5, rad = sz * 0.5 - 2.0;
  cairo_surface_t *cs = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sz, sz);
  if (!cs || cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {
    if (cs) cairo_surface_destroy(cs);
    return;
  }
  cairo_surface_flush(cs);
  unsigned char *data = cairo_image_surface_get_data(cs);
  int stride = cairo_image_surface_get_stride(cs);
  for (int y = 0; y < sz; y++) {
    uint32_t *row = (uint32_t *)(data + y * stride);
    for (int x = 0; x < sz; x++) {
      double dx = (x + 0.5) - cx;
      double dy = (y + 0.5) - cy;
      double dist = hypot(dx, dy);
      if (dist > rad + 1.0) {
        row[x] = 0;
        continue;
      }
      double alpha = (dist <= rad - 0.8) ? 1.0 : mwm_cfg_clamp_d((rad + 0.8 - dist) / 1.6, 0.0, 1.0);
      double sat = mwm_cfg_clamp_d(dist / rad, 0.0, 1.0);
      double hue = atan2(dy, dx) * (180.0 / M_PI);
      if (hue < 0.0) hue += 360.0;
      Rgb c = hsv_to_rgb(hue, sat, 1.0);
      uint32_t a = (uint32_t)lround(alpha * 255.0);
      uint32_t r = (uint32_t)lround(c.r * alpha);
      uint32_t g = (uint32_t)lround(c.g * alpha);
      uint32_t b = (uint32_t)lround(c.b * alpha);
      row[x] = (a << 24) | (r << 16) | (g << 8) | b;
    }
  }
  cairo_surface_mark_dirty(cs);
  app->wheel_surf = cs;
}

static PangoLayout *make_pango_layout_ex(cairo_t *cr, const char *text,
                                         double size_pt, bool bold, bool mono,
                                         int max_w_px, PangoEllipsizeMode ellip) {
  PangoLayout *layout = pango_cairo_create_layout(cr);
  PangoFontDescription *desc = pango_font_description_new();
  if (mono) {
    pango_font_description_set_family(desc, "JetBrains Mono, Noto Color Emoji, Noto Sans Symbols, monospace");
  } else {
    pango_font_description_set_family(desc, "Plus Jakarta Sans, Inter, Cantarell, Adwaita Sans, Noto Sans, sans-serif");
  }
  pango_font_description_set_size(desc, (int)llround(size_pt * PANGO_SCALE));
  pango_font_description_set_weight(desc, bold ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
  pango_layout_set_font_description(layout, desc);
  pango_font_description_free(desc);

  pango_layout_set_text(layout, text ? text : "", -1);
  if (max_w_px > 0) {
    pango_layout_set_width(layout, max_w_px * PANGO_SCALE);
    pango_layout_set_ellipsize(layout, ellip);
  }
  return layout;
}

static PangoLayout *make_pango_layout(cairo_t *cr, const char *text,
                                      double size_pt, bool bold,
                                      int max_w_px, PangoEllipsizeMode ellip) {
  return make_pango_layout_ex(cr, text, size_pt, bold, true, max_w_px, ellip);
}

static int measure_text_w_ex(cairo_t *cr, const char *text, double size_pt, bool bold, bool mono) {
  PangoLayout *layout = make_pango_layout_ex(cr, text, size_pt, bold, mono, 0, PANGO_ELLIPSIZE_NONE);
  int tw = 0, th = 0;
  pango_layout_get_pixel_size(layout, &tw, &th);
  g_object_unref(layout);
  return tw;
}

static int measure_text_w(cairo_t *cr, const char *text, double size_pt, bool bold) {
  return measure_text_w_ex(cr, text, size_pt, bold, false);
}

static void draw_text_line_ex(cairo_t *cr, double x, double y, int max_w, int box_h,
                              const char *text, double size_pt, bool bold, bool mono, Rgb col,
                              int align /* 0=left, 1=center, 2=right */) {
  if (!text || !text[0] || max_w <= 4) return;
  PangoLayout *layout = make_pango_layout_ex(cr, text, size_pt, bold, mono, max_w, PANGO_ELLIPSIZE_END);
  if (align == 1) pango_layout_set_alignment(layout, PANGO_ALIGN_CENTER);
  else if (align == 2) pango_layout_set_alignment(layout, PANGO_ALIGN_RIGHT);

  int tw = 0, th = 0;
  pango_layout_get_pixel_size(layout, &tw, &th);
  double dy = y + ((double)box_h - (double)th) * 0.5;

  set_rgb(cr, col);
  cairo_move_to(cr, x, dy);
  pango_cairo_show_layout(cr, layout);
  g_object_unref(layout);
}

static void draw_text_line(cairo_t *cr, double x, double y, int max_w, int box_h,
                           const char *text, double size_pt, bool bold, Rgb col,
                           int align /* 0=left, 1=center, 2=right */) {
  draw_text_line_ex(cr, x, y, max_w, box_h, text, size_pt, bold, false, col, align);
}

static void draw_text_mono(cairo_t *cr, double x, double y, int max_w, int box_h,
                           const char *text, double size_pt, bool bold, Rgb col,
                           int align /* 0=left, 1=center, 2=right */) {
  draw_text_line_ex(cr, x, y, max_w, box_h, text, size_pt, bold, true, col, align);
}

static void draw_icon_refresh(cairo_t *cr, double cx, double cy, Rgb col) {
  cairo_save(cr);
  set_rgb(cr, col);
  cairo_set_line_width(cr, 1.3);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_arc(cr, cx, cy, 4.4, 0.35, 5.25);
  cairo_stroke(cr);
  double ax = cx + cos(5.25) * 4.4;
  double ay = cy + sin(5.25) * 4.4;
  cairo_move_to(cr, ax - 3.0, ay - 0.5);
  cairo_line_to(cr, ax + 0.5, ay + 0.3);
  cairo_line_to(cr, ax - 0.3, ay - 3.2);
  cairo_stroke(cr);
  cairo_restore(cr);
}

static void draw_icon_check(cairo_t *cr, double x, double y, Rgb col) {
  cairo_save(cr);
  set_rgb(cr, col);
  cairo_set_line_width(cr, 1.6);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  cairo_move_to(cr, x + 2.0, y + 6.5);
  cairo_line_to(cr, x + 5.0, y + 9.5);
  cairo_line_to(cr, x + 10.5, y + 3.0);
  cairo_stroke(cr);
  cairo_restore(cr);
}

static void draw_icon_plus(cairo_t *cr, double cx, double cy, Rgb col) {
  cairo_save(cr);
  set_rgb(cr, col);
  cairo_set_line_width(cr, 1.6);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_move_to(cr, cx - 4.0, cy);
  cairo_line_to(cr, cx + 4.0, cy);
  cairo_move_to(cr, cx, cy - 4.0);
  cairo_line_to(cr, cx, cy + 4.0);
  cairo_stroke(cr);
  cairo_restore(cr);
}

static void draw_icon_trash(cairo_t *cr, double cx, double cy, Rgb col) {
  cairo_save(cr);
  set_rgb(cr, col);
  cairo_set_line_width(cr, 1.3);
  cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
  cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
  cairo_move_to(cr, cx - 5.0, cy - 3.5);
  cairo_line_to(cr, cx + 5.0, cy - 3.5);
  cairo_stroke(cr);
  cairo_move_to(cr, cx - 2.0, cy - 3.5);
  cairo_line_to(cr, cx - 2.0, cy - 5.5);
  cairo_line_to(cr, cx + 2.0, cy - 5.5);
  cairo_line_to(cr, cx + 2.0, cy - 3.5);
  cairo_stroke(cr);
  cairo_move_to(cr, cx - 3.8, cy - 3.5);
  cairo_line_to(cr, cx - 3.2, cy + 5.0);
  cairo_line_to(cr, cx + 3.2, cy + 5.0);
  cairo_line_to(cr, cx + 3.8, cy - 3.5);
  cairo_stroke(cr);
  cairo_move_to(cr, cx - 1.3, cy - 1.5);
  cairo_line_to(cr, cx - 1.1, cy + 3.0);
  cairo_move_to(cr, cx + 1.3, cy - 1.5);
  cairo_line_to(cr, cx + 1.1, cy + 3.0);
  cairo_stroke(cr);
  cairo_restore(cr);
}

/* ---------- Software Cursor Creation (Arrow / Hand / IBeam) ---------- */

static void render_cursor_buffer(WaylandGui *app, CursorShape shape) {
  ShmBuf *cb = &app->cursor_bufs[shape];
  if (cb->wl_buf) return;
  if (!shm_buf_ensure(app, cb, 24, 24)) return;

  memset(cb->data, 0, cb->size);
  cairo_surface_t *cs = cairo_image_surface_create_for_data(
      (unsigned char *)cb->data, CAIRO_FORMAT_ARGB32, 24, 24, 24 * 4);
  if (!cs || cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {   /* check Cairo surface */
    if (cs) cairo_surface_destroy(cs);
    return;
  }
  cairo_t *cr = cairo_create(cs);
  if (!cr) { cairo_surface_destroy(cs); return; }                  /* check Cairo context */

  if (shape == CUR_ARROW) {
    cairo_move_to(cr, 2.0, 2.0);
    cairo_line_to(cr, 2.0, 17.5);
    cairo_line_to(cr, 6.2, 13.5);
    cairo_line_to(cr, 9.5, 19.5);
    cairo_line_to(cr, 11.8, 18.4);
    cairo_line_to(cr, 8.5, 12.4);
    cairo_line_to(cr, 14.0, 12.2);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, 0.96, 0.94, 0.90, 0.98);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.05, 0.05, 0.05, 0.95);
    cairo_set_line_width(cr, 1.3);
    cairo_stroke(cr);
  } else if (shape == CUR_HAND) {
    cairo_move_to(cr, 7.0, 2.5);
    cairo_line_to(cr, 7.0, 11.0);
    cairo_line_to(cr, 4.0, 9.0);
    cairo_line_to(cr, 2.5, 10.6);
    cairo_line_to(cr, 7.2, 17.8);
    cairo_line_to(cr, 15.0, 17.8);
    cairo_line_to(cr, 16.5, 10.0);
    cairo_line_to(cr, 14.5, 8.8);
    cairo_line_to(cr, 12.2, 8.8);
    cairo_line_to(cr, 10.2, 8.8);
    cairo_line_to(cr, 9.8, 2.5);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, 0.96, 0.94, 0.90, 0.98);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 0.05, 0.05, 0.05, 0.95);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);
  } else {
    cairo_set_source_rgba(cr, 0.05, 0.05, 0.05, 0.90);
    cairo_set_line_width(cr, 3.0);
    cairo_move_to(cr, 12.0, 4.0);
    cairo_line_to(cr, 12.0, 20.0);
    cairo_move_to(cr, 8.5, 4.0);
    cairo_line_to(cr, 15.5, 4.0);
    cairo_move_to(cr, 8.5, 20.0);
    cairo_line_to(cr, 15.5, 20.0);
    cairo_stroke(cr);

    cairo_set_source_rgba(cr, 0.96, 0.94, 0.90, 0.98);
    cairo_set_line_width(cr, 1.4);
    cairo_move_to(cr, 12.0, 4.0);
    cairo_line_to(cr, 12.0, 20.0);
    cairo_move_to(cr, 8.5, 4.0);
    cairo_line_to(cr, 15.5, 4.0);
    cairo_move_to(cr, 8.5, 20.0);
    cairo_line_to(cr, 15.5, 20.0);
    cairo_stroke(cr);
  }

  cairo_surface_flush(cs);
  cairo_destroy(cr);
  cairo_surface_destroy(cs);
}

static void update_pointer_cursor(WaylandGui *app, CursorShape shape) {
  if (!app->pointer || !app->pointer_inside || !app->cursor_surface) return;
  if (shape == app->current_cursor && app->cursor_bufs[shape].wl_buf) return;
  render_cursor_buffer(app, shape);
  ShmBuf *cb = &app->cursor_bufs[shape];
  if (!cb->wl_buf) return;
  app->current_cursor = shape;
  int hx = (shape == CUR_IBEAM) ? 12 : (shape == CUR_HAND ? 8 : 2);
  int hy = (shape == CUR_IBEAM) ? 12 : 2;
  wl_surface_attach(app->cursor_surface, cb->wl_buf, 0, 0);
  wl_surface_damage(app->cursor_surface, 0, 0, 24, 24);
  wl_surface_commit(app->cursor_surface);
  wl_pointer_set_cursor(app->pointer, app->pointer_enter_serial,
                        app->cursor_surface, hx, hy);
}

/* ---------- Screen Geometry & Pixel Widget Layout Builder ---------- */

static void compute_geom(const WaylandGui *app, GuiGeom *g) {
  int w = app->win_w > 0 ? app->win_w : 1040;
  int h = app->win_h > 0 ? app->win_h : 720;

  g->header_h = 52;
  g->footer_h = 28;
  g->side_w = mwm_cfg_clamp_i(w / 4, 152, 204);
  if (w < 640) g->side_w = mwm_cfg_clamp_i(w / 4, 142, 168);

  g->body_y = g->header_h;
  g->body_h = h - g->header_h - g->footer_h;
  if (g->body_h < 120) g->body_h = 120;

  g->sb_w = 8;
  g->right_x = g->side_w;
  g->right_w = w - g->side_w;
  g->sb_x = w - g->sb_w;
  g->sb_y = g->body_y;
  g->sb_h = g->body_h;

  g->save_w = 148;
  g->save_h = 30;
  g->save_x = w - g->save_w - 14;
  g->save_y = (g->header_h - g->save_h) / 2;

  g->side_tabs_y = g->body_y + 34;
  g->side_tabs_h = g->body_h - 34 - 38;
  if (g->side_tabs_h < 80) g->side_tabs_h = g->body_h - 38;
  g->side_tab_h = 34;
  g->side_tab_gap = 4;
}

static GuiWidget *gw_add(GuiWidget *arr, int *cnt, GuiWidgetKind kind, bool focusable,
                         int x, int y, int w, int h) {
  if (*cnt >= MAX_WIDGETS) return NULL;
  GuiWidget *wg = &arr[*cnt];
  memset(wg, 0, sizeof(*wg));
  wg->id = (*cnt)++;
  wg->kind = kind;
  wg->focusable = focusable;
  wg->x = x;
  wg->y = y;
  wg->w = w;
  wg->h = h;
  wg->rule_idx = -1;
  wg->keybind_idx = -1;
  wg->palette_idx = -1;
  return wg;
}

static void gw_title(GuiWidget *arr, int *cnt, int *y_io, int x, int w,
                     const char *title, const char *subtitle) {
  int h = subtitle ? 40 : 22;
  GuiWidget *wg = gw_add(arr, cnt, GW_LABEL, false, x, *y_io, w, h);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), title);
  if (subtitle) mwm_cfg_safe_copy(wg->sublabel, sizeof(wg->sublabel), subtitle);
  *y_io += h + 10;
}

static void gw_toggle(GuiWidget *arr, int *cnt, int x, int y, int w,
                      const char *label, bool *bptr, Rgb bg, bool use_on_off) {
  GuiWidget *wg = gw_add(arr, cnt, GW_TOGGLE_CARD, true, x, y, w, 36);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->bptr = bptr;
  wg->card_bg = bg;
  wg->use_on_off = use_on_off;
}

static void gw_slider_i(GuiWidget *arr, int *cnt, int x, int y, int w,
                        const char *label, int *iptr, double step,
                        double minv, double maxv, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_SLIDER_CARD, true, x, y, w, 54);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->iptr = iptr;
  wg->is_int = true;
  wg->step = step;
  wg->minv = minv;
  wg->maxv = maxv;
  wg->card_bg = bg;
}

static void gw_slider_d(GuiWidget *arr, int *cnt, int x, int y, int w,
                        const char *label, double *dptr, double step,
                        double minv, double maxv, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_SLIDER_CARD, true, x, y, w, 54);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->dptr = dptr;
  wg->is_int = false;
  wg->step = step;
  wg->minv = minv;
  wg->maxv = maxv;
  wg->card_bg = bg;
}

static void gw_seg_str(GuiWidget *arr, int *cnt, int x, int y, int w,
                       const char *label, char *sptr, size_t scap,
                       const char *val, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_SEGMENT_BTN, true, x, y, w, 34);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->sptr = sptr;
  wg->scap = scap;
  wg->seg_val = val;
  wg->card_bg = bg;
}

static void gw_seg_int(GuiWidget *arr, int *cnt, int x, int y, int w,
                       const char *label, int *iptr, int choice, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_SEGMENT_BTN, true, x, y, w, 30);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->iptr = iptr;
  wg->int_choice = choice;
  wg->card_bg = bg;
}

static void gw_input(GuiWidget *arr, int *cnt, int x, int y, int w,
                     const char *label, const char *placeholder,
                     char *sptr, size_t scap, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_INPUT_BOX, true, x, y, w, 34);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label ? label : "");
  mwm_cfg_safe_copy(wg->placeholder, sizeof(wg->placeholder), placeholder ? placeholder : "");
  wg->sptr = sptr;
  wg->scap = scap;
  wg->card_bg = bg;
}

static void gw_tristate(GuiWidget *arr, int *cnt, int x, int y, int w,
                        const char *label, TriState *tptr, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_TRISTATE_BTN, true, x, y, w, 32);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->tptr = tptr;
  wg->card_bg = bg;
}

static void gw_opt_i(GuiWidget *arr, int *cnt, int x, int y, int w,
                     const char *label, bool *has_ptr, int *iptr,
                     double step, double minv, double maxv, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_OPTNUM_BOX, true, x, y, w, 32);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->has_ptr = has_ptr;
  wg->iptr = iptr;
  wg->is_int = true;
  wg->step = step;
  wg->minv = minv;
  wg->maxv = maxv;
  wg->card_bg = bg;
}

static void gw_opt_d(GuiWidget *arr, int *cnt, int x, int y, int w,
                     const char *label, bool *has_ptr, double *dptr,
                     double step, double minv, double maxv, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_OPTNUM_BOX, true, x, y, w, 32);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->has_ptr = has_ptr;
  wg->dptr = dptr;
  wg->is_int = false;
  wg->step = step;
  wg->minv = minv;
  wg->maxv = maxv;
  wg->card_bg = bg;
}

static void gw_color_swatch(GuiWidget *arr, int *cnt, int x, int y, int w,
                            const char *label, char *sptr, size_t scap,
                            bool allow_empty, bool is_palette,
                            Rgb fallback, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_COLOR_SWATCH, true, x, y, w, 46);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->sptr = sptr;
  wg->scap = scap;
  wg->swatch_allow_empty = allow_empty;
  wg->is_palette_hex = is_palette;
  wg->swatch_fallback = fallback;
  wg->card_bg = bg;
}

static void gw_action_btn(GuiWidget *arr, int *cnt, int x, int y, int w,
                          const char *label, GuiActionId act, Rgb bg) {
  GuiWidget *wg = gw_add(arr, cnt, GW_ACTION_BTN, true, x, y, w, 34);
  if (!wg) return;
  mwm_cfg_safe_copy(wg->label, sizeof(wg->label), label);
  wg->action_id = act;
  wg->card_bg = bg;
}

static int build_gui_layout(ModernwmConfigState *s, int tab_idx, int pane_w,
                            const MwmPalette *pal, GuiWidget *arr, int *out_canvas_h) {
  int cnt = 0;
  int pad = 16;
  int cw = pane_w - pad * 2 - 8;
  if (cw < 260) cw = 260;
  int y = 16;

  int gap = 8;
  int col2_w = (cw - gap) / 2;
  int col2_x1 = pad + col2_w + gap;
  int col2_w2 = cw - (col2_w + gap);

  int col3_w = (cw - gap * 2) / 3;
  int col3_x1 = pad + col3_w + gap;
  int col3_x2 = col3_x1 + col3_w + gap;
  int col3_w3 = cw - (col3_w * 2 + gap * 2);

  int col4_w = (cw - gap * 3) / 4;

  const char *tab = TABS[tab_idx];

  if (strcmp(tab, "wallpaper") == 0) {
    gw_title(arr, &cnt, &y, pad, cw, "Wallpaper Picker & Workspaces",
             "Click any thumbnail to apply immediately, or pick a scaling mode (solid/letterbox color is in Colors).");

    gw_input(arr, &cnt, pad, y, cw, "Image Path",
             "~/Pictures/Wallpapers/bg.png (blank = solid/gradient)",
             s->wallpaper_path, sizeof(s->wallpaper_path), pal->panel_bg);
    y += 34 + gap;

    gw_action_btn(arr, &cnt, pad, y, col3_w, "Rescan Folders", ACT_WP_RESCAN, pal->panel_bg);
    gw_action_btn(arr, &cnt, col3_x1, y, col3_w, "Apply Live", ACT_WP_APPLY, pal->panel_bg);
    gw_action_btn(arr, &cnt, col3_x2, y, col3_w3, "Clear to Solid", ACT_WP_CLEAR, pal->panel_bg);
    y += 34 + 12;

    GuiWidget *mlbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (mlbl) mwm_cfg_safe_copy(mlbl->sublabel, sizeof(mlbl->sublabel), "Scaling Mode");
    y += 20;
    static const char *wmodes[6] = {"fill", "fit", "stretch", "center", "tile", "solid"};
    int mw6 = (cw - gap * 5) / 6;
    for (int i = 0; i < 6; i++) {
      int mx = pad + i * (mw6 + gap);
      int cur_mw = (i == 5) ? (cw - i * (mw6 + gap)) : mw6;
      gw_seg_str(arr, &cnt, mx, y, cur_mw, wmodes[i], s->wallpaper_mode, sizeof(s->wallpaper_mode), wmodes[i], pal->panel_bg);
    }
    y += 34 + 14;

    int wp_n = mwm_cfg_scanned_wallpaper_count();
    GuiWidget *glbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 18);
    if (glbl) {
      snprintf(glbl->sublabel, sizeof(glbl->sublabel),
               "Preset & Local Wallpapers (%d available — click to apply)", wp_n);
    }
    y += 22;

    if (wp_n == 0) {
      GuiWidget *empty = gw_add(arr, &cnt, GW_INFO_BOX, false, pad, y, cw, 62);
      if (empty) {
        mwm_cfg_safe_copy(empty->label, sizeof(empty->label),
                      "No wallpapers discovered yet in ~/Pictures/Wallpapers or /usr/share/backgrounds.");
        mwm_cfg_safe_copy(empty->sublabel, sizeof(empty->sublabel),
                      "Drop PNG/JPG/WebP files into ~/Pictures/Wallpapers and click Rescan Folders.");
        empty->card_bg = pal->panel_bg;
      }
      y += 62 + 12;
    } else {
      int gcols = cw >= 540 ? 3 : 2;
      int card_w = (cw - gap * (gcols - 1)) / gcols;
      int card_h = 114;
      int show_n = wp_n > MAX_WP_THUMBS ? MAX_WP_THUMBS : wp_n;
      for (int i = 0; i < show_n; i++) {
        int col = i % gcols;
        int cx = pad + col * (card_w + gap);
        int cur_w = (col == gcols - 1) ? (cw - col * (card_w + gap)) : card_w;
        const char *p = mwm_cfg_scanned_wallpaper_path(i);
        const char *base = strrchr(p, '/');
        base = base ? base + 1 : p;
        GuiWidget *wc = gw_add(arr, &cnt, GW_WALLPAPER_CARD, true, cx, y, cur_w, card_h);
        if (wc) {
          mwm_cfg_safe_copy(wc->label, sizeof(wc->label), base);
          wc->wp_idx = i;
          wc->seg_val = p;
          wc->sptr = s->wallpaper_path;
          wc->scap = sizeof(s->wallpaper_path);
          wc->card_bg = pal->panel_bg;
        }
        if (col == gcols - 1 || i == show_n - 1) y += card_h + gap;
      }
      y += 6;
    }

    GuiWidget *wslbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (wslbl) mwm_cfg_safe_copy(wslbl->sublabel, sizeof(wslbl->sublabel),
                             "Workspaces (Alt+1..9 switch, Alt+Shift+1..9 move window)");
    y += 22;
    int bw = (cw - gap * 8) / 9;
    if (bw < 28) bw = 28;
    for (int n = 1; n <= 9; n++) {
      char nb[8];
      snprintf(nb, sizeof(nb), "%d", n);
      int bx = pad + (n - 1) * (bw + gap);
      int cur_bw = (n == 9) ? (pad + cw - bx) : bw;
      gw_seg_int(arr, &cnt, bx, y, cur_bw, nb, &s->workspace_count, n, pal->panel_bg);
    }
    y += 34 + 12;
  } else if (strcmp(tab, "colors") == 0) {
    gw_title(arr, &cnt, &y, pad, cw, "Theme Presets & All Compositor Colors",
             "All surface, text, accent, window border, and wallpaper backdrop colors live here.");

    int pcols = cw >= 540 ? 3 : 2;
    int pw = (cw - gap * (pcols - 1)) / pcols;
    for (int i = 0; i <= PALETTE_COUNT; i++) {
      int col = i % pcols;
      int px = pad + col * (pw + gap);
      int cur_pw = (col == pcols - 1) ? (cw - col * (pw + gap)) : pw;
      GuiWidget *wg = gw_add(arr, &cnt, GW_PALETTE_CARD, true, px, y, cur_pw, 38);
      if (wg) {
        mwm_cfg_safe_copy(wg->label, sizeof(wg->label), i < PALETTE_COUNT ? PALETTES[i].name : "Custom");
        wg->palette_idx = i;
        wg->card_bg = pal->panel_bg;
      }
      if (col == pcols - 1 || i == PALETTE_COUNT) y += 38 + gap;
    }
    y += 12;

    GuiWidget *srf_lbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (srf_lbl) mwm_cfg_safe_copy(srf_lbl->sublabel, sizeof(srf_lbl->sublabel),
                               "Desktop Surfaces & Typography");
    y += 22;
    struct { const char *lbl; char *ptr; size_t cap; bool opt; bool is_pal; Rgb fb; } surf_cols[] = {
      {"Canvas Background", s->pal_void_bg, sizeof(s->pal_void_bg), false, true, pal->void_bg},
      {"Window Surface", s->pal_surface_bg, sizeof(s->pal_surface_bg), false, true, pal->surface_bg},
      {"Panel & Status Bar", s->pal_panel_bg, sizeof(s->pal_panel_bg), false, true, pal->panel_bg},
      {"UI Divider / Frame", s->pal_border_color, sizeof(s->pal_border_color), false, true, pal->border},
      {"Primary Text", s->pal_text_color, sizeof(s->pal_text_color), false, true, pal->text},
      {"Muted Text", s->pal_muted_color, sizeof(s->pal_muted_color), false, true, pal->muted},
    };
    int surf_n = (int)(sizeof(surf_cols) / sizeof(surf_cols[0]));
    for (int i = 0; i < surf_n; i += 2) {
      gw_color_swatch(arr, &cnt, pad, y, col2_w, surf_cols[i].lbl, surf_cols[i].ptr, surf_cols[i].cap,
                      surf_cols[i].opt, surf_cols[i].is_pal, surf_cols[i].fb, pal->panel_bg);
      if (i + 1 < surf_n) {
        gw_color_swatch(arr, &cnt, col2_x1, y, col2_w2, surf_cols[i + 1].lbl, surf_cols[i + 1].ptr, surf_cols[i + 1].cap,
                        surf_cols[i + 1].opt, surf_cols[i + 1].is_pal, surf_cols[i + 1].fb, pal->panel_bg);
      }
      y += 46 + gap;
    }
    y += 10;

    GuiWidget *acc_lbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (acc_lbl) mwm_cfg_safe_copy(acc_lbl->sublabel, sizeof(acc_lbl->sublabel),
                               "Accents, Window Borders & Wallpaper Backdrop");
    y += 22;
    struct { const char *lbl; char *ptr; size_t cap; bool opt; bool is_pal; Rgb fb; } acc_cols[] = {
      {"Primary Accent", s->pal_accent_color, sizeof(s->pal_accent_color), false, true, pal->accent},
      {"Secondary Accent", s->pal_secondary_color, sizeof(s->pal_secondary_color), false, true, pal->sec},
      {"Active Border A", s->border_color_a, sizeof(s->border_color_a), true, false, pal->accent},
      {"Active Border B", s->border_color_b, sizeof(s->border_color_b), true, false, pal->sec},
      {"Inactive Window Border", s->border_inactive_color, sizeof(s->border_inactive_color), true, false, pal->border},
      {"Wallpaper Solid / Letterbox", s->wallpaper_color, sizeof(s->wallpaper_color), true, false, pal->void_bg},
    };
    int acc_n = (int)(sizeof(acc_cols) / sizeof(acc_cols[0]));
    for (int i = 0; i < acc_n; i += 2) {
      gw_color_swatch(arr, &cnt, pad, y, col2_w, acc_cols[i].lbl, acc_cols[i].ptr, acc_cols[i].cap,
                      acc_cols[i].opt, acc_cols[i].is_pal, acc_cols[i].fb, pal->panel_bg);
      if (i + 1 < acc_n) {
        gw_color_swatch(arr, &cnt, col2_x1, y, col2_w2, acc_cols[i + 1].lbl, acc_cols[i + 1].ptr, acc_cols[i + 1].cap,
                        acc_cols[i + 1].opt, acc_cols[i + 1].is_pal, acc_cols[i + 1].fb, pal->panel_bg);
      }
      y += 46 + gap;
    }
    y += 8;
  } else if (strcmp(tab, "decoration") == 0) {
    gw_title(arr, &cnt, &y, pad, cw, "Borders & Window Effects",
             "Tune border style, geometry, frosted blur, opacity, and per-app rules (colors are in Colors).");

    gw_add(arr, &cnt, GW_BORDER_PREVIEW, false, pad, y, cw, 118);
    y += 118 + 14;

    int gd_y = y;
    GuiWidget *gd_frame = gw_add(arr, &cnt, GW_FRAME, false, pad, gd_y, cw, 220);
    if (gd_frame) {
      mwm_cfg_safe_copy(gd_frame->label, sizeof(gd_frame->label), "Border Style, Geometry & Blur");
      mwm_cfg_safe_copy(gd_frame->sublabel, sizeof(gd_frame->sublabel), "Customize border shape, rounding, opacity, and frosted glass blur");
      gd_frame->card_bg = pal->panel_bg;
    }

    int inner_x = pad + 14;
    int inner_w = cw - 28;
    int iw2 = (inner_w - gap) / 2;
    int ix2 = inner_x + iw2 + gap;
    int iw2b = inner_w - (iw2 + gap);

    int iw3 = (inner_w - gap * 2) / 3;
    int ix3_1 = inner_x + iw3 + gap;
    int ix3_2 = ix3_1 + iw3 + gap;
    int iw3c = inner_w - (iw3 * 2 + gap * 2);

    int gy = gd_y + 54;

    GuiWidget *bslbl = gw_add(arr, &cnt, GW_LABEL, false, inner_x, gy, inner_w, 16);
    if (bslbl) mwm_cfg_safe_copy(bslbl->sublabel, sizeof(bslbl->sublabel), "Border Style");
    gy += 20;
    int bcols = inner_w >= 430 ? 4 : 2;
    int bcol_w = (inner_w - gap * (bcols - 1)) / bcols;
    static const struct { const char *lbl; const char *id; } bstyles[8] = {
      {"Dual Diag", "dual-diagonal"},
      {"Dual Split", "dual-split"},
      {"Solid", "solid"},
      {"Bevel", "bevel"},
      {"Chromatic", "chromatic-ring"},
      {"Prism", "chromatic-gradient"},
      {"Neon Glow", "neon-glow"},
      {"Double", "double-frame"},
    };
    for (int i = 0; i < 8; i++) {
      int col = i % bcols;
      int bx = inner_x + col * (bcol_w + gap);
      int cur_bw = (col == bcols - 1) ? (inner_w - col * (bcol_w + gap)) : bcol_w;
      gw_seg_str(arr, &cnt, bx, gy, cur_bw, bstyles[i].lbl,
                 s->border_style, sizeof(s->border_style), bstyles[i].id, pal->surface_bg);
      if (col == bcols - 1) gy += 34 + gap;
    }
    gy += 4;

    gw_slider_i(arr, &cnt, inner_x, gy, iw2, "Border Width (px)", &s->border_size, 1, 0, 10, pal->surface_bg);
    gw_slider_i(arr, &cnt, ix2, gy, iw2b, "Corner Radius (px)", &s->rounding, 1, 0, 28, pal->surface_bg);
    gy += 54 + gap;

    gw_slider_i(arr, &cnt, inner_x, gy, iw2, "Gradient Angle (deg)", &s->border_angle, 15, 0, 360, pal->surface_bg);
    gw_slider_d(arr, &cnt, ix2, gy, iw2b, "Active Opacity", &s->active_opacity, 0.02, 0.30, 1.00, pal->surface_bg);
    gy += 54 + gap;

    gw_slider_i(arr, &cnt, inner_x, gy, iw2, "Blur Radius (px)", &s->blur_size, 1, 1, 24, pal->surface_bg);
    gw_slider_i(arr, &cnt, ix2, gy, iw2b, "Blur Passes", &s->blur_passes, 1, 1, 4, pal->surface_bg);
    gy += 54 + gap;

    if (inner_w >= 470) {
      gw_toggle(arr, &cnt, inner_x, gy, iw3, "Backdrop Blur", &s->blur, pal->surface_bg, true);
      gw_toggle(arr, &cnt, ix3_1, gy, iw3, "Dim Inactive", &s->dim_inactive, pal->surface_bg, true);
      gw_toggle(arr, &cnt, ix3_2, gy, iw3c, "Drop Shadow", &s->shadow, pal->surface_bg, true);
      gy += 36 + 14;
    } else {
      gw_toggle(arr, &cnt, inner_x, gy, iw2, "Backdrop Blur", &s->blur, pal->surface_bg, true);
      gw_toggle(arr, &cnt, ix2, gy, iw2b, "Dim Inactive", &s->dim_inactive, pal->surface_bg, true);
      gy += 36 + gap;
      gw_toggle(arr, &cnt, inner_x, gy, inner_w, "Drop Shadow", &s->shadow, pal->surface_bg, true);
      gy += 36 + 14;
    }

    if (gd_frame) gd_frame->h = gy - gd_y;
    y = gd_y + (gd_frame ? gd_frame->h : 400) + 18;

    int btn_w = 116;
    GuiWidget *whdr = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw - btn_w - 12, 34);
    if (whdr) {
      snprintf(whdr->label, sizeof(whdr->label), "Per-App Window Rules (%d)", s->rule_count);
      mwm_cfg_safe_copy(whdr->sublabel, sizeof(whdr->sublabel), "Override blur, glassmorph, opacity, or rounding per app_id or /^regex$/.");
    }
    GuiWidget *add_btn = gw_add(arr, &cnt, GW_ACCENT_BTN, true, pad + cw - btn_w, y + 2, btn_w, 30);
    if (add_btn) {
      mwm_cfg_safe_copy(add_btn->label, sizeof(add_btn->label), "Add Rule");
      add_btn->is_add_rule = true;
    }
    y += 42;

    if (s->rule_count == 0) {
      GuiWidget *empty = gw_add(arr, &cnt, GW_INFO_BOX, false, pad, y, cw, 64);
      if (empty) {
        mwm_cfg_safe_copy(empty->label, sizeof(empty->label),
                      "No window rule entries configured (all windows inherit defaults above).");
        mwm_cfg_safe_copy(empty->sublabel, sizeof(empty->sublabel),
                      "Click + Add Entry to add a rule for foot, firefox, nvim, or *.");
        empty->card_bg = pal->panel_bg;
      }
      y += 64 + 8;
    } else {
      for (int i = 0; i < s->rule_count; i++) {
        DecoRule *r = &s->rules[i];
        int ry = y;
        int rh = 136;
        GuiWidget *rframe = gw_add(arr, &cnt, GW_FRAME, false, pad, ry, cw, rh);
        if (rframe) {
          rframe->card_bg = pal->panel_bg;
          rframe->rule_idx = i;
        }

        int rx = pad + 12;
        int rw = cw - 24;
        int badge_w = 40;
        int del_w = 34;
        int input_w = rw - badge_w - del_w - 16;

        GuiWidget *badge = gw_add(arr, &cnt, GW_INFO_BOX, false, rx, ry + 12, badge_w, 34);
        if (badge) {
          snprintf(badge->label, sizeof(badge->label), "#%d", i + 1);
          badge->card_bg = pal->surface_bg;
        }
        gw_input(arr, &cnt, rx + badge_w + 8, ry + 12, input_w, "",
                 "App / class / title / cmd (e.g. foot, firefox, *)",
                 r->match, sizeof(r->match), pal->void_bg);

        GuiWidget *delb = gw_add(arr, &cnt, GW_DANGER_ICON_BTN, true,
                                 rx + badge_w + 8 + input_w + 8, ry + 12, del_w, 34);
        if (delb) {
          delb->is_del_rule = true;
          delb->rule_idx = i;
          delb->card_bg = pal->surface_bg;
        }

        int rw3 = (rw - gap * 2) / 3;
        int rx3_1 = rx + rw3 + gap;
        int rx3_2 = rx3_1 + rw3 + gap;
        int rw3c = rw - (rw3 * 2 + gap * 2);

        gw_tristate(arr, &cnt, rx, ry + 54, rw3, "blur", &r->blur, pal->surface_bg);
        gw_tristate(arr, &cnt, rx3_1, ry + 54, rw3, "glassmorph", &r->glassmorph, pal->surface_bg);
        gw_tristate(arr, &cnt, rx3_2, ry + 54, rw3c, "shadow", &r->shadow, pal->surface_bg);

        gw_opt_d(arr, &cnt, rx, ry + 94, rw3, "opacity", &r->has_opacity, &r->opacity, 0.02, 0.30, 1.00, pal->surface_bg);
        gw_opt_i(arr, &cnt, rx3_1, ry + 94, rw3, "round(px)", &r->has_rounding, &r->rounding, 1, 0, 28, pal->surface_bg);
        gw_opt_i(arr, &cnt, rx3_2, ry + 94, rw3c, "border", &r->has_border, &r->border, 1, 0, 10, pal->surface_bg);

        y += rh + 10;
      }
    }
  } else if (strcmp(tab, "tiling") == 0) {
    gw_title(arr, &cnt, &y, pad, cw, "Tiling Layouts & Window Spacing",
             "Choose from 7 workspace layouts — Dwindle, Fibonacci Spiral, Master, Centered, Columns, Monocle, or Float.");

    gw_add(arr, &cnt, GW_LAYOUT_PREVIEW, false, pad, y, cw, 132);
    y += 132 + 12;

    gw_toggle(arr, &cnt, pad, y, col2_w, "Autotiling Enabled", &s->tiling_enabled, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "Smart Gaps (Single Window)", &s->smart_gaps, pal->panel_bg, true);
    y += 36 + 10;

    GuiWidget *llbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (llbl) mwm_cfg_safe_copy(llbl->sublabel, sizeof(llbl->sublabel), "Layout Engine");
    y += 20;

    static const struct { const char *lbl; const char *id; } lrow1[4] = {
      {"Dwindle", "dwindle"},
      {"Fibonacci", "fibonacci"},
      {"Master", "master"},
      {"Centered", "centered-master"},
    };
    for (int i = 0; i < 4; i++) {
      int lx = pad + i * (col4_w + gap);
      int cur_w = (i == 3) ? (cw - i * (col4_w + gap)) : col4_w;
      gw_seg_str(arr, &cnt, lx, y, cur_w, lrow1[i].lbl, s->tiling_layout, sizeof(s->tiling_layout), lrow1[i].id, pal->panel_bg);
    }
    y += 34 + gap;
    gw_seg_str(arr, &cnt, pad, y, col3_w, "Columns", s->tiling_layout, sizeof(s->tiling_layout), "columns", pal->panel_bg);
    gw_seg_str(arr, &cnt, col3_x1, y, col3_w, "Monocle", s->tiling_layout, sizeof(s->tiling_layout), "monocle", pal->panel_bg);
    gw_seg_str(arr, &cnt, col3_x2, y, col3_w3, "Float (Free)", s->tiling_layout, sizeof(s->tiling_layout), "float", pal->panel_bg);
    y += 34 + 12;

    gw_slider_i(arr, &cnt, pad, y, col2_w, "Inner Gaps (px)", &s->gaps_in, 2, 0, 48, pal->panel_bg);
    gw_slider_i(arr, &cnt, col2_x1, y, col2_w2, "Outer Gaps (px)", &s->gaps_out, 2, 0, 64, pal->panel_bg);
    y += 54 + gap;

    gw_slider_d(arr, &cnt, pad, y, col2_w, "Master Ratio", &s->master_ratio, 0.02, 0.25, 0.80, pal->panel_bg);
    gw_slider_d(arr, &cnt, col2_x1, y, col2_w2, "Fibonacci Spiral Ratio", &s->spiral_ratio, 0.01, 0.35, 0.75, pal->panel_bg);
    y += 54 + 10;
  } else if (strcmp(tab, "status_bar") == 0) {
    gw_title(arr, &cnt, &y, pad, cw, "Status Bar & Plugins",
             "Configure built-in bar visibility, floating edge style, live hardware modules, and Start Menu.");
    gw_toggle(arr, &cnt, pad, y, col2_w, "Status Bar Enabled", &s->bar_enabled, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "Floating Bar", &s->bar_floating, pal->panel_bg, true);
    y += 36 + gap;
    gw_seg_str(arr, &cnt, pad, y, col2_w, "Top Edge", s->bar_position, sizeof(s->bar_position), "top", pal->panel_bg);
    gw_seg_str(arr, &cnt, col2_x1, y, col2_w2, "Bottom Edge", s->bar_position, sizeof(s->bar_position), "bottom", pal->panel_bg);
    y += 34 + 10;

    gw_toggle(arr, &cnt, pad, y, col2_w, "Workspaces (1..9)", &s->show_workspaces, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "Clock & Calendar", &s->show_clock, pal->panel_bg, true);
    y += 36 + gap;
    gw_toggle(arr, &cnt, pad, y, col2_w, "Tiling Layout Badge", &s->show_layout, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "Config Shortcut", &s->show_cfg, pal->panel_bg, true);
    y += 36 + gap;
    gw_toggle(arr, &cnt, pad, y, col2_w, "CPU & RAM Usage", &s->show_cpu_mem, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "GPU Utilization", &s->show_gpu, pal->panel_bg, true);
    y += 36 + gap;
    gw_toggle(arr, &cnt, pad, y, col2_w, "WiFi & Network", &s->show_network, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "Bluetooth", &s->show_bluetooth, pal->panel_bg, true);
    y += 36 + gap;
    gw_toggle(arr, &cnt, pad, y, col2_w, "Audio Volume", &s->show_volume, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "Battery & Power", &s->show_battery, pal->panel_bg, true);
    y += 36 + gap;
    gw_toggle(arr, &cnt, pad, y, col2_w, "Media Player", &s->show_media, pal->panel_bg, true);
    y += 36 + 12;

    GuiWidget *mlbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (mlbl) mwm_cfg_safe_copy(mlbl->sublabel, sizeof(mlbl->sublabel), "Start Menu Backend (Alt+M / Bar Start button)");
    y += 22;
    static const char *mopts[4] = {"mmenu", "xp-tray", "launcher", "terminal"};
    for (int i = 0; i < 4; i++) {
      int bx = pad + i * (col4_w + gap);
      int cur_bw = (i == 3) ? (cw - i * (col4_w + gap)) : col4_w;
      gw_seg_str(arr, &cnt, bx, y, cur_bw, mopts[i], s->menu_command, sizeof(s->menu_command), mopts[i], pal->panel_bg);
    }
    y += 34 + 10;
  } else if (strcmp(tab, "keybinds") == 0) {
    gw_title(arr, &cnt, &y, pad, cw, "Shortcuts & Keybinds",
             "Click any box to edit XKB key combos (e.g. Alt+Return, Super+D). Press Enter to apply.");

    struct { const char *lbl; char *ptr; size_t cap; } kbs[] = {
      {"Terminal", s->kb_terminal, sizeof(s->kb_terminal)},
      {"Web Browser", s->kb_browser, sizeof(s->kb_browser)},
      {"File Manager", s->kb_file_manager, sizeof(s->kb_file_manager)},
      {"App Launcher", s->kb_launcher, sizeof(s->kb_launcher)},
      {"System Menu", s->kb_system_menu, sizeof(s->kb_system_menu)},
      {"Config GUI", s->kb_config_tui, sizeof(s->kb_config_tui)},
      {"Kill Window", s->kb_kill_active, sizeof(s->kb_kill_active)},
      {"Cycle Layout", s->kb_cycle_layout, sizeof(s->kb_cycle_layout)},
      {"Toggle Float", s->kb_toggle_floating, sizeof(s->kb_toggle_floating)},
      {"Fullscreen", s->kb_fullscreen, sizeof(s->kb_fullscreen)},
      {"Lock Screen", s->kb_lock_screen, sizeof(s->kb_lock_screen)},
      {"Toggle Sandbox", s->kb_toggle_sandbox, sizeof(s->kb_toggle_sandbox)},
      {"Reload Config", s->kb_reload_config, sizeof(s->kb_reload_config)},
      {"Exit Session", s->kb_exit_compositor, sizeof(s->kb_exit_compositor)},
    };
    int kcount = (int)(sizeof(kbs) / sizeof(kbs[0]));
    if (col2_w >= 210) {
      for (int i = 0; i < kcount; i += 2) {
        gw_input(arr, &cnt, pad, y, col2_w, kbs[i].lbl, "Alt+...", kbs[i].ptr, kbs[i].cap, pal->panel_bg);
        if (i + 1 < kcount) {
          gw_input(arr, &cnt, col2_x1, y, col2_w2, kbs[i + 1].lbl, "Alt+...", kbs[i + 1].ptr, kbs[i + 1].cap, pal->panel_bg);
        }
        y += 34 + gap;
      }
    } else {
      for (int i = 0; i < kcount; i++) {
        gw_input(arr, &cnt, pad, y, cw, kbs[i].lbl, "Alt+...", kbs[i].ptr, kbs[i].cap, pal->panel_bg);
        y += 34 + gap;
      }
    }
    y += 14;

    int kbtn_w = 132;
    GuiWidget *khdr = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw - kbtn_w - 12, 34);
    if (khdr) {
      snprintf(khdr->label, sizeof(khdr->label), "Custom Keybinds (%d)", s->custom_keybind_count);
      mwm_cfg_safe_copy(khdr->sublabel, sizeof(khdr->sublabel),
                    "Add custom shortcuts (e.g. Super+S, Alt+B) to run any shell command.");
    }
    GuiWidget *kadd_btn = gw_add(arr, &cnt, GW_ACCENT_BTN, true, pad + cw - kbtn_w, y + 2, kbtn_w, 30);
    if (kadd_btn) {
      mwm_cfg_safe_copy(kadd_btn->label, sizeof(kadd_btn->label), "Add Keybind");
      kadd_btn->is_add_keybind = true;
    }
    y += 42;

    if (s->custom_keybind_count == 0) {
      GuiWidget *kempty = gw_add(arr, &cnt, GW_INFO_BOX, false, pad, y, cw, 64);
      if (kempty) {
        mwm_cfg_safe_copy(kempty->label, sizeof(kempty->label),
                      "No custom keybinds added yet.");
        mwm_cfg_safe_copy(kempty->sublabel, sizeof(kempty->sublabel),
                      "Click + Add Keybind or press [A] to bind any shortcut (e.g. Super+S -> mshot --region).");
        kempty->card_bg = pal->panel_bg;
      }
      y += 64 + 8;
    } else {
      for (int i = 0; i < s->custom_keybind_count; i++) {
        CustomKeybind *kb = &s->custom_keybinds[i];
        int ky = y;
        int kh = 98;
        GuiWidget *kframe = gw_add(arr, &cnt, GW_FRAME, false, pad, ky, cw, kh);
        if (kframe) {
          kframe->card_bg = pal->panel_bg;
          kframe->keybind_idx = i;
        }

        int kx = pad + 12;
        int kw = cw - 24;
        int badge_w = 40;
        int del_w = 34;
        int combo_w = kw - badge_w - del_w - 16;

        GuiWidget *kbadge = gw_add(arr, &cnt, GW_INFO_BOX, false, kx, ky + 12, badge_w, 34);
        if (kbadge) {
          snprintf(kbadge->label, sizeof(kbadge->label), "#%d", i + 1);
          kbadge->card_bg = pal->surface_bg;
        }
        gw_input(arr, &cnt, kx + badge_w + 8, ky + 12, combo_w, "keys",
                 "Key combo (e.g. Super+S, Alt+B, Ctrl+Shift+P)",
                 kb->combo, sizeof(kb->combo), pal->void_bg);

        GuiWidget *kdel = gw_add(arr, &cnt, GW_DANGER_ICON_BTN, true,
                                 kx + badge_w + 8 + combo_w + 8, ky + 12, del_w, 34);
        if (kdel) {
          kdel->is_del_keybind = true;
          kdel->keybind_idx = i;
          kdel->card_bg = pal->surface_bg;
        }

        gw_input(arr, &cnt, kx, ky + 54, kw, "exec",
                 "Command to launch (e.g. mshot --region or foot -e btop)",
                 kb->command, sizeof(kb->command), pal->void_bg);

        y += kh + 10;
      }
    }

    /* ---- Default Applications ---- */
    gw_title(arr, &cnt, &y, pad, cw, "Default Applications",
             "Preferred app launched by Alt+Return (terminal), Alt+W (browser), Alt+E (file manager). Blank = auto-detect from PATH.");
    gw_input(arr, &cnt, pad, y, col2_w, "Default Terminal", "foot", s->default_terminal, sizeof(s->default_terminal), pal->panel_bg); y += 34 + gap;
    gw_input(arr, &cnt, col2_x1, y, col2_w2, "Default Web Browser", "firefox", s->default_browser, sizeof(s->default_browser), pal->panel_bg); y += 34 + gap;
    gw_input(arr, &cnt, pad, y, col2_w, "Default File Manager", "thunar / yazi", s->default_file_manager, sizeof(s->default_file_manager), pal->panel_bg); y += 34 + gap;

  } else if (strcmp(tab, "session") == 0) {
    /* ---- [session] ---- */
    gw_title(arr, &cnt, &y, pad, cw, "[session]",
             "Polkit agent, secret service, keyring lock.");
    gw_input(arr, &cnt, pad, y, cw, "polkit_agent", "auto", s->polkit_agent, sizeof(s->polkit_agent), pal->panel_bg); y += 34 + gap;
    gw_input(arr, &cnt, pad, y, cw, "secret_service", "auto", s->secret_service, sizeof(s->secret_service), pal->panel_bg); y += 34 + gap;
    gw_toggle(arr, &cnt, pad, y, cw, "keyring_lock_with_mlock", &s->keyring_lock_with_mlock, pal->panel_bg, false); y += 34 + gap;

    /* ---- [sandbox] ---- */
    gw_title(arr, &cnt, &y, pad, cw, "[sandbox]",
             "Per-app sandbox policy + toggle_sandbox key.");
    gw_toggle(arr, &cnt, pad, y, col2_w, "net", &s->sandbox_net, pal->panel_bg, false);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "gpu", &s->sandbox_gpu, pal->panel_bg, false); y += 34 + gap;
    gw_toggle(arr, &cnt, pad, y, cw, "audio", &s->sandbox_audio, pal->panel_bg, false); y += 34 + gap;
    gw_input(arr, &cnt, pad, y, cw, "clipboard", "isolated", s->sandbox_clipboard, sizeof(s->sandbox_clipboard), pal->panel_bg); y += 34 + gap;
    for (int wsi = 0; wsi < 9; wsi++) {
      char wlbl[24]; snprintf(wlbl, sizeof(wlbl), "workspace_%d", wsi + 1);
      gw_input(arr, &cnt, pad, y, cw, wlbl, "off", s->sandbox_ws_modes[wsi], sizeof(s->sandbox_ws_modes[wsi]), pal->panel_bg); y += 34 + gap;
    }
  } else if (strcmp(tab, "renderer") == 0) {
    gw_title(arr, &cnt, &y, pad, cw, "Display & Renderer",
             "GPU backend selection, KMS/libinput options, ICC color profiles, and XCursor theme.");

    GuiWidget *blbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (blbl) mwm_cfg_safe_copy(blbl->sublabel, sizeof(blbl->sublabel), "Renderer Backend (WLR_RENDERER)");
    y += 22;

    static const char *bopts[4] = {"auto", "gles2", "vulkan", "pixman"};
    for (int i = 0; i < 4; i++) {
      int bx = pad + i * (col4_w + gap);
      int cur_bw = (i == 3) ? (cw - i * (col4_w + gap)) : col4_w;
      gw_seg_str(arr, &cnt, bx, y, cur_bw, bopts[i], s->renderer_backend, sizeof(s->renderer_backend), bopts[i], pal->panel_bg);
    }
    y += 34 + 10;

    gw_input(arr, &cnt, pad, y, cw, "icc_profile (lcms2)", "~/.local/share/icc/display.icc", s->icc_profile, sizeof(s->icc_profile), pal->panel_bg);
    y += 34 + gap;
    gw_input(arr, &cnt, pad, y, cw, "drm_devices", "/dev/dri/card1:/dev/dri/card0", s->drm_devices, sizeof(s->drm_devices), pal->panel_bg);
    y += 34 + 10;

    gw_toggle(arr, &cnt, pad, y, col2_w, "drm_no_modifiers", &s->drm_no_modifiers, pal->panel_bg, false);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "drm_no_atomic", &s->drm_no_atomic, pal->panel_bg, false);
    y += 36 + gap;
    gw_toggle(arr, &cnt, pad, y, col2_w, "allow_software (pixman)", &s->allow_software, pal->panel_bg, false);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "allow_no_devices (seatless)", &s->allow_no_devices, pal->panel_bg, false);
    y += 36 + 10;

    gw_input(arr, &cnt, pad, y, col2_w, "cursor_theme", "Adwaita", s->cursor_theme, sizeof(s->cursor_theme), pal->panel_bg);
    gw_slider_i(arr, &cnt, col2_x1, y, col2_w2, "cursor_size (px)", &s->cursor_size, 4, 12, 64, pal->panel_bg);
    y += 54 + 10;
  } else if (strcmp(tab, "lock_idle") == 0) {
    gw_title(arr, &cnt, &y, pad, cw, "Lock Screen & Idle",
             "Configure auto-lock timeout, Wayland idle inhibitors, lid-close locking, and native mlock appearance.");

    GuiWidget *lprev = gw_add(arr, &cnt, GW_LOCK_PREVIEW, false, pad, y, cw, 192);
    if (lprev) lprev->card_bg = pal->void_bg;
    y += 192 + 12;

    GuiWidget *tlbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (tlbl) mwm_cfg_safe_copy(tlbl->sublabel, sizeof(tlbl->sublabel), "Idle Auto-Lock Timeout Presets (0 disables automatic locking)");
    y += 22;

    static const char *tlabels[6] = {"Off", "1m", "5m", "10m", "15m", "30m"};
    static const int tvals[6] = {0, 60, 300, 600, 900, 1800};
    int tw6 = (cw - gap * 5) / 6;
    for (int i = 0; i < 6; i++) {
      int bx = pad + i * (tw6 + gap);
      int cur_bw = (i == 5) ? (cw - i * (tw6 + gap)) : tw6;
      gw_seg_int(arr, &cnt, bx, y, cur_bw, tlabels[i], &s->idle_lock_timeout, tvals[i], pal->panel_bg);
    }
    y += 30 + gap;

    gw_slider_i(arr, &cnt, pad, y, cw, "Auto-Lock Idle Timeout", &s->idle_lock_timeout, 30, 0, 3600, pal->panel_bg);
    if (cnt > 0) arr[cnt - 1].format_duration = true;
    y += 54 + gap;

    gw_toggle(arr, &cnt, pad, y, col2_w, "Respect Idle Inhibitors (Media / Video)", &s->idle_respect_inhibitors, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "Lock on Laptop Lid Close", &s->idle_lock_on_lid_close, pal->panel_bg, true);
    y += 36 + 12;

    GuiWidget *clbl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (clbl) mwm_cfg_safe_copy(clbl->sublabel, sizeof(clbl->sublabel), "Screen Locker Backend & Trigger");
    y += 22;

    gw_seg_str(arr, &cnt, pad, y, col3_w, "mlock (Native)", s->lock_command, sizeof(s->lock_command), "mlock", pal->panel_bg);
    gw_seg_str(arr, &cnt, col3_x1, y, col3_w, "swaylock", s->lock_command, sizeof(s->lock_command), "swaylock", pal->panel_bg);
    gw_action_btn(arr, &cnt, col3_x2, y, col3_w3, "Lock Screen Now", ACT_LOCK_NOW, pal->panel_bg);
    if (cnt > 0) arr[cnt - 1].h = 30;
    y += 30 + gap;

    gw_input(arr, &cnt, pad, y, col2_w, "Lock Command", "mlock", s->lock_command, sizeof(s->lock_command), pal->panel_bg);
    gw_input(arr, &cnt, col2_x1, y, col2_w2, "Lock Shortcut", "Super+L", s->kb_lock_screen, sizeof(s->kb_lock_screen), pal->panel_bg);
    y += 34 + 14;

    GuiWidget *albl = gw_add(arr, &cnt, GW_LABEL, false, pad, y, cw, 16);
    if (albl) mwm_cfg_safe_copy(albl->sublabel, sizeof(albl->sublabel), "Native mlock Appearance ([lock])");
    y += 22;

    int clr_w = 136;
    gw_input(arr, &cnt, pad, y, cw - clr_w - gap, "Lock Wallpaper",
             "Blank inherits desktop wallpaper", s->lock_wallpaper_path, sizeof(s->lock_wallpaper_path), pal->panel_bg);
    gw_action_btn(arr, &cnt, pad + cw - clr_w, y, clr_w, "Inherit Desktop", ACT_LOCK_WP_CLEAR, pal->panel_bg);
    y += 34 + gap;

    gw_slider_i(arr, &cnt, pad, y, col2_w, "Backdrop Blur Radius", &s->lock_blur_radius, 1, 0, 20, pal->panel_bg);
    gw_slider_d(arr, &cnt, col2_x1, y, col2_w2, "Backdrop Dim Opacity", &s->lock_dim_opacity, 0.04, 0.00, 0.90, pal->panel_bg);
    y += 54 + gap;

    gw_toggle(arr, &cnt, pad, y, col2_w, "Show Clock", &s->lock_show_clock, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "24-Hour Clock Format", &s->lock_clock_24h, pal->panel_bg, true);
    y += 36 + gap;
    gw_toggle(arr, &cnt, pad, y, col2_w, "Show Date Line", &s->lock_show_date, pal->panel_bg, true);
    gw_toggle(arr, &cnt, col2_x1, y, col2_w2, "Show Username in Card", &s->lock_show_user, pal->panel_bg, true);
    y += 36 + 10;
  }

  *out_canvas_h = y + 12;
  return cnt;
}

/* ---------- Full Cairo Frame Renderer ---------- */

static void render_gui_frame(WaylandGui *app) {
  if (!app->configured || !app->shm) return;
  int w = app->win_w > 0 ? app->win_w : 1040;
  int h = app->win_h > 0 ? app->win_h : 720;
  int scale = mwm_cfg_clamp_i(app->output_scale, 1, 4);

  ShmBuf *buf = acquire_free_buf(app, w * scale, h * scale);
  if (!buf) return;

  MwmPalette eff_pal;
  mwm_cfg_resolve_active_palette(app->state, &eff_pal);
  const MwmPalette *pal = &eff_pal;
  Rgb bdr_a, bdr_b, ibdr_a, ibdr_b;
  mwm_cfg_resolve_border_rgbs(app->state, pal, true, &bdr_a, &bdr_b);
  mwm_cfg_resolve_border_rgbs(app->state, pal, false, &ibdr_a, &ibdr_b);
  const char *bstyle = app->state->border_style;
  GuiGeom g;
  compute_geom(app, &g);

  app->wcount = build_gui_layout(app->state, app->tab_idx, g.right_w, pal,
                                 app->widgets, &app->canvas_h);

  int focusables[MAX_WIDGETS];
  int fcount = 0;
  for (int i = 0; i < app->wcount; i++) {
    if (app->widgets[i].focusable) focusables[fcount++] = i;
  }
  if (app->focus_idx >= fcount) app->focus_idx = fcount > 0 ? fcount - 1 : 0;
  if (app->focus_idx < 0) app->focus_idx = 0;
  int active_wid = fcount > 0 ? focusables[app->focus_idx] : -1;

  int max_scroll = app->canvas_h - g.body_h;
  if (max_scroll < 0) max_scroll = 0;
  if (app->scroll_to_bottom_pending) {
    app->scroll_y = max_scroll;
    app->scroll_to_bottom_pending = 0;
  }
  app->scroll_y = mwm_cfg_clamp_i(app->scroll_y, 0, max_scroll);

  cairo_surface_t *cs = cairo_image_surface_create_for_data(
      (unsigned char *)buf->data, CAIRO_FORMAT_ARGB32, w * scale, h * scale, w * scale * 4);
  if (!cs || cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {   /* check Cairo surface */
    if (cs) cairo_surface_destroy(cs);
    return;
  }
  cairo_t *cr = cairo_create(cs);                                  /* check Cairo context */
  if (!cr) { cairo_surface_destroy(cs); return; }
  if (scale > 1) cairo_scale(cr, (double)scale, (double)scale);

  /* Clear entire canvas with void_bg */
  fill_rect(cr, 0, 0, w, h, pal->void_bg);

  /* ---------------- 1. TOP HEADER BAR ---------------- */
  fill_rect(cr, 0, 0, w, g.header_h, pal->panel_bg);
  cairo_save(cr);
  cairo_set_line_width(cr, 1.0);
  set_rgb(cr, pal->border);
  cairo_move_to(cr, 0.0, (double)g.header_h - 0.5);
  cairo_line_to(cr, (double)w, (double)g.header_h - 0.5);
  cairo_stroke(cr);
  cairo_restore(cr);

  draw_modern_emblem(cr, 14.0, (g.header_h - 28.0) * 0.5, 28.0, pal);

  int badge_reserve = (app->reloaded_flash && !app->dirty) ? 104 : (app->dirty ? 92 : 14);
  int title_max_w = g.save_x - 54 - badge_reserve;
  if (title_max_w > 60) {
    draw_text_line(cr, 52, 8, title_max_w, 19, "ModernWM Settings", 10.4, true, pal->text, 0);
    draw_text_mono(cr, 52, 27, title_max_w, 15, app->display_path, 7.6, false, pal->muted, 0);
  }

  if (app->reloaded_flash && !app->dirty) {
    int bx = g.save_x - 98;
    int by = (g.header_h - 24) / 2;
    fill_rounded_rect(cr, bx, by, 88, 24, 12.0, mwm_cfg_mix_rgb(pal->panel_bg, pal->ok, 0.16));
    draw_icon_check(cr, bx + 9, by + 6, pal->ok);
    draw_text_line(cr, bx + 24, by, 58, 24, "Reloaded", 8.0, true, pal->ok, 0);
  } else if (app->dirty) {
    int bx = g.save_x - 86;
    int by = (g.header_h - 24) / 2;
    fill_rounded_rect(cr, bx, by, 76, 24, 12.0, mwm_cfg_mix_rgb(pal->panel_bg, pal->accent, 0.16));
    draw_text_line(cr, bx + 8, by, 60, 24, "Unsaved", 8.0, true, pal->accent, 1);
  }

  Rgb save_bg = app->hover_save ? mwm_cfg_mix_rgb(pal->accent, pal->text, 0.16) : pal->accent;
  fill_rounded_rect(cr, g.save_x, g.save_y, g.save_w, g.save_h, 7.0, save_bg);
  draw_icon_refresh(cr, g.save_x + 17.0, g.save_y + g.save_h * 0.5, pal->void_bg);
  draw_text_line(cr, g.save_x + 28, g.save_y, g.save_w - 36, g.save_h,
                 "Save & Reload", 8.8, true, pal->void_bg, 0);

  /* ---------------- 2. LEFT NAVIGATION SIDEBAR ---------------- */
  fill_rect(cr, 0, g.body_y, g.side_w, g.body_h, pal->panel_bg);
  cairo_save(cr);
  cairo_set_line_width(cr, 1.0);
  set_rgb(cr, pal->border);
  cairo_move_to(cr, (double)g.side_w - 0.5, (double)g.body_y);
  cairo_line_to(cr, (double)g.side_w - 0.5, (double)(g.body_y + g.body_h));
  cairo_stroke(cr);
  cairo_restore(cr);

  draw_text_line(cr, 16, g.body_y + 12, g.side_w - 28, 14,
                 "SETTINGS", 7.4, true, pal->muted, 0);

  int total_tabs_h = TAB_COUNT * (g.side_tab_h + g.side_tab_gap);
  int max_side_scroll = total_tabs_h - g.side_tabs_h;
  if (max_side_scroll < 0) max_side_scroll = 0;
  app->side_scroll = mwm_cfg_clamp_i(app->side_scroll, 0, max_side_scroll);

  cairo_save(cr);
  cairo_rectangle(cr, 0, g.side_tabs_y, g.side_w - 1, g.side_tabs_h);
  cairo_clip(cr);

  for (int i = 0; i < TAB_COUNT; i++) {
    int tx = 10;
    int tw = g.side_w - 20;
    int ty = g.side_tabs_y + i * (g.side_tab_h + g.side_tab_gap) - app->side_scroll;
    bool active = (i == app->tab_idx);
    bool hov = (i == app->hover_tab);

    if (active) {
      Rgb tbg = mwm_cfg_mix_rgb(pal->surface_bg, pal->accent, 0.13);
      draw_styled_box_card(cr, tx, ty, tw, g.side_tab_h, tbg, bstyle, bdr_a, bdr_b);
      fill_rounded_rect(cr, tx + 4, ty + 7, 3, g.side_tab_h - 14, 1.5, pal->accent);
    } else if (hov) {
      Rgb tbg = mwm_cfg_mix_rgb(pal->panel_bg, pal->surface_bg, 0.85);
      draw_rounded_card(cr, tx, ty, tw, g.side_tab_h, 7.0, tbg, pal->border);
    }

    char tlbl[64];
    if (strcmp(TABS[i], "decoration") == 0 && app->state->rule_count > 0) {
      snprintf(tlbl, sizeof(tlbl), "%s (%d)", TAB_LABELS[i], app->state->rule_count);
    } else if (strcmp(TABS[i], "keybinds") == 0 && app->state->custom_keybind_count > 0) {
      snprintf(tlbl, sizeof(tlbl), "%s (%d)", TAB_LABELS[i], app->state->custom_keybind_count);
    } else {
      snprintf(tlbl, sizeof(tlbl), "%s", TAB_LABELS[i]);
    }
    Rgb tfg = active ? pal->text : (hov ? pal->text : pal->muted);
    draw_text_line(cr, tx + 14, ty, tw - 22, g.side_tab_h, tlbl, 8.9, active, tfg, 0);
  }
  cairo_restore(cr);

  if (g.body_h >= 120) {
    int hint_y = g.body_y + g.body_h - 28;
    draw_text_mono(cr, 16, hint_y, g.side_w - 28, 18, "ModernWM v" MODERNWM_VERSION, 7.6, false, pal->muted, 0);
  }

  /* ---------------- 3. RIGHT SCROLLABLE EDITOR PANE ---------------- */
  cairo_save(cr);
  cairo_rectangle(cr, g.right_x, g.body_y, g.right_w, g.body_h);
  cairo_clip(cr);

  for (int i = 0; i < app->wcount; i++) {
    const GuiWidget *wg = &app->widgets[i];
    int sx = g.right_x + wg->x;
    int sy = g.body_y + wg->y - app->scroll_y;

    if (sy + wg->h < g.body_y || sy > g.body_y + g.body_h) continue;

    bool is_foc = (wg->id == active_wid) && (app->kbd_focus_visible || app->editing_str);
    bool is_hov = (wg->id == app->hover_widget_id);
    Rgb bg = wg->card_bg;
    if (wg->focusable && wg->kind != GW_ACCENT_BTN) {
      if (is_foc) bg = mwm_cfg_mix_rgb(bg, pal->accent, 0.11);
      else if (is_hov) bg = mwm_cfg_mix_rgb(bg, pal->sec, 0.08);
    }
    Rgb bdr = pal->border;
    if (is_foc) bdr = pal->accent;
    else if (is_hov && wg->focusable) bdr = mwm_cfg_mix_rgb(pal->border, pal->accent, 0.55);

    switch (wg->kind) {
      case GW_LABEL: {
        if (wg->label[0]) {
          draw_text_line(cr, sx, sy, wg->w, wg->sublabel[0] ? 22 : wg->h,
                         wg->label, 11.4, true, pal->text, 0);
        }
        if (wg->sublabel[0]) {
          int sub_y = wg->label[0] ? sy + 22 : sy;
          draw_text_line(cr, sx, sub_y, wg->w, 16,
                         wg->sublabel, 8.2, false, pal->muted, 0);
        }
        break;
      }

      case GW_FRAME: {
        bool rule_active = false;
        if (wg->rule_idx >= 0) {
          char mtmp[128];
          mwm_cfg_safe_copy(mtmp, sizeof(mtmp), app->state->rules[wg->rule_idx].match);
          if (mwm_cfg_trim_inplace(mtmp)[0] != '\0') rule_active = true;
        } else if (wg->keybind_idx >= 0) {
          char ctmp[64], xtmp[256];
          mwm_cfg_safe_copy(ctmp, sizeof(ctmp), app->state->custom_keybinds[wg->keybind_idx].combo);
          mwm_cfg_safe_copy(xtmp, sizeof(xtmp), app->state->custom_keybinds[wg->keybind_idx].command);
          if (mwm_cfg_trim_inplace(ctmp)[0] != '\0' && mwm_cfg_trim_inplace(xtmp)[0] != '\0') rule_active = true;
        }
        Rgb fbdr = rule_active ? mwm_cfg_mix_rgb(pal->border, pal->accent, 0.55) : pal->border;
        draw_rounded_card(cr, sx, sy, wg->w, wg->h, 10.0, bg, fbdr);
        if (wg->label[0]) {
          draw_text_line(cr, sx + 14, sy + 10, wg->w - 28, 19,
                         wg->label, 9.4, true, pal->text, 0);
        }
        if (wg->sublabel[0]) {
          int sub_y = wg->label[0] ? (sy + 29) : (sy + 10);
          draw_text_line(cr, sx + 14, sub_y, wg->w - 28, 16,
                         wg->sublabel, 7.9, false, pal->muted, 0);
        }
        break;
      }

      case GW_INFO_BOX: {
        draw_rounded_card(cr, sx, sy, wg->w, wg->h, 8.0, bg, pal->border);
        if (wg->sublabel[0]) {
          draw_text_line(cr, sx + 14, sy + 11, wg->w - 28, 20,
                         wg->label, 8.8, false, pal->text, 1);
          draw_text_line(cr, sx + 14, sy + 33, wg->w - 28, 18,
                         wg->sublabel, 8.0, false, pal->muted, 1);
        } else {
          draw_text_mono(cr, sx + 4, sy, wg->w - 8, wg->h,
                         wg->label, 8.4, true, pal->accent, 1);
        }
        break;
      }

      case GW_PALETTE_CARD: {
        bool is_custom = (wg->palette_idx >= PALETTE_COUNT);
        const MwmPalette *pp = is_custom ? pal : &PALETTES[wg->palette_idx];
        bool selected = is_custom
            ? (strcmp(app->state->palette_preset, "custom") == 0)
            : (strcmp(app->state->palette_preset, pp->id) == 0);
        Rgb pbg = selected ? mwm_cfg_mix_rgb(pal->surface_bg, pp->accent, 0.12) : bg;
        if (selected || is_foc) {
          draw_styled_box_card(cr, sx, sy, wg->w, wg->h, pbg, bstyle, pp->accent, pp->sec);
        } else {
          Rgb pbdr = is_hov ? pal->sec : pal->border;
          draw_box_card(cr, sx, sy, wg->w, wg->h, pbg, pbdr);
        }

        int sw_area_w = 56;
        const char *card_name = is_custom ? "Custom" : pp->name;
        draw_text_line(cr, sx + 12, sy, wg->w - sw_area_w - 14, wg->h,
                       card_name, 8.8, selected, pal->text, 0);

        Rgb sw[4] = {pp->void_bg, pp->accent, pp->sec, pp->star_core};
        int sw_x = sx + wg->w - 52;
        int sw_y = sy + (wg->h - 10) / 2;
        for (int k = 0; k < 4; k++) {
          fill_rounded_rect(cr, sw_x + k * 11, sw_y, 9, 9, 3.0, sw[k]);
          stroke_rounded_box(cr, sw_x + k * 11, sw_y, 9, 9, 3.0, pal->border, 0.8);
        }
        break;
      }

      case GW_TOGGLE_CARD: {
        bool on = wg->bptr ? *wg->bptr : false;
        Rgb tbg = on ? mwm_cfg_mix_rgb(bg, pal->accent, 0.06) : bg;
        Rgb tbdr = is_foc ? pal->accent : (is_hov ? pal->sec : (on ? mwm_cfg_mix_rgb(pal->border, pal->accent, 0.38) : pal->border));
        draw_box_card(cr, sx, sy, wg->w, wg->h, tbg, tbdr);

        int pill_x = sx + wg->w - 44;
        int pill_y = sy + (wg->h - 18) / 2;
        draw_text_line(cr, sx + 12, sy, wg->w - 60, wg->h,
                       wg->label, 8.6, is_foc || on, pal->text, 0);
        draw_toggle_pill(cr, (double)pill_x, (double)pill_y, on, pal);
        break;
      }

      case GW_SEGMENT_BTN: {
        bool selected = false;
        if (wg->sptr && wg->seg_val) selected = (strcmp(wg->sptr, wg->seg_val) == 0);
        else if (wg->iptr) selected = (*wg->iptr == wg->int_choice);

        Rgb sbg = selected ? mwm_cfg_mix_rgb(pal->surface_bg, pal->accent, 0.16) : bg;
        if (selected && (is_foc || is_hov)) sbg = mwm_cfg_mix_rgb(pal->surface_bg, pal->accent, 0.22);
        if (selected) {
          draw_styled_box_card(cr, sx, sy, wg->w, wg->h, sbg, bstyle, bdr_a, bdr_b);
        } else {
          Rgb sbdr = is_foc ? pal->accent : (is_hov ? pal->sec : pal->border);
          draw_box_card(cr, sx, sy, wg->w, wg->h, sbg, sbdr);
        }
        draw_text_line(cr, sx + 6, sy, wg->w - 12, wg->h,
                       wg->label, 8.6, selected || is_foc, selected ? pal->text : pal->muted, 1);
        break;
      }

      case GW_SLIDER_CARD: {
        draw_box_card(cr, sx, sy, wg->w, wg->h, bg, bdr);
        char val_s[48];
        double cur = wg->is_int ? (double)(*wg->iptr) : *wg->dptr;
        if (wg->show_passes_suffix && wg->passes_ptr) {
          snprintf(val_s, sizeof(val_s), "%d px · %dp", *wg->iptr, *wg->passes_ptr);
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
        int vw = measure_text_w_ex(cr, val_s, 8.4, true, true) + 10;
        draw_text_line(cr, sx + 12, sy + 7, wg->w - vw - 24, 19,
                       wg->label, 8.5, is_foc, pal->text, 0);
        draw_text_mono(cr, sx + wg->w - vw - 10, sy + 7, vw, 19,
                       val_s, 8.4, true, pal->accent, 2);

        int tx = sx + 12;
        int tw = wg->w - 24;
        int ty = sy + 37;
        if (tw >= 20) {
          double ratio = mwm_cfg_clamp_d((cur - wg->minv) / fmax(1e-6, wg->maxv - wg->minv), 0.0, 1.0);
          double fill_w = ratio * (double)tw;
          double thumb_x = (double)tx + fill_w;

          fill_rounded_rect(cr, tx, ty - 2.5, tw, 5.0, 2.5, pal->border);
          if (fill_w > 1.0) {
            fill_rounded_rect(cr, tx, ty - 2.5, fill_w, 5.0, 2.5, pal->accent);
          }

          bool dragging_me = (app->drag_slider_idx == wg->id);
          cairo_save(cr);
          cairo_arc(cr, thumb_x, ty, (is_hov || dragging_me) ? 7.0 : 6.0, 0, 2.0 * M_PI);
          set_rgb(cr, pal->text);
          cairo_fill_preserve(cr);
          set_rgb(cr, pal->accent);
          cairo_set_line_width(cr, 2.0);
          cairo_stroke(cr);
          cairo_restore(cr);
        }
        break;
      }

      case GW_INPUT_BOX: {
        bool is_editing = (app->editing_str && is_foc);
        Rgb ibdr = is_editing ? pal->accent : bdr;
        Rgb ibg = is_editing ? mwm_cfg_mix_rgb(pal->void_bg, pal->accent, 0.08) : bg;
        draw_box_card(cr, sx, sy, wg->w, wg->h, ibg, ibdr);

        int val_x = sx + 10;
        if (wg->label[0]) {
          int max_lw = (wg->w / 2) - 8;
          if (max_lw < 64) max_lw = 64;
          int real_lw = measure_text_w(cr, wg->label, 8.6, false);
          if (real_lw > max_lw) real_lw = max_lw;
          draw_text_line(cr, sx + 10, sy, real_lw + 4, wg->h,
                         wg->label, 8.6, is_foc || is_editing, (is_foc || is_editing) ? pal->text : pal->muted, 0);
          val_x = sx + 10 + real_lw + 10;
        }
        int val_w = (sx + wg->w - 10) - val_x;
        if (val_w > 12) {
          if (is_editing) {
            PangoLayout *layout = make_pango_layout(cr, app->edit_buf, 8.8, false, 0, PANGO_ELLIPSIZE_NONE);
            int cur_b = mwm_cfg_clamp_i(app->edit_cursor, 0, (int)strlen(app->edit_buf));
            PangoRectangle strong_pos = {0};
            pango_layout_get_cursor_pos(layout, cur_b, &strong_pos, NULL);
            int caret_px = strong_pos.x / PANGO_SCALE;
            int scroll_px = 0;
            if (caret_px > val_w - 4) scroll_px = caret_px - (val_w - 4);

            int tw = 0, th = 0;
            pango_layout_get_pixel_size(layout, &tw, &th);
            double dy = sy + ((double)wg->h - (double)th) * 0.5;

            cairo_save(cr);
            cairo_rectangle(cr, val_x, sy + 2, val_w, wg->h - 4);
            cairo_clip(cr);

            set_rgb(cr, pal->text);
            cairo_move_to(cr, val_x - scroll_px, dy);
            pango_cairo_show_layout(cr, layout);

            double cx = (double)val_x + (double)(caret_px - scroll_px);
            set_rgb(cr, pal->accent);
            cairo_set_line_width(cr, 1.5);
            cairo_move_to(cr, cx + 0.5, sy + 6.0);
            cairo_line_to(cr, cx + 0.5, sy + wg->h - 6.0);
            cairo_stroke(cr);

            cairo_restore(cr);
            g_object_unref(layout);
          } else if (wg->sptr && wg->sptr[0]) {
            draw_text_mono(cr, val_x, sy, val_w, wg->h, wg->sptr, 8.4, false,
                           wg->label[0] ? pal->accent : pal->text, wg->label[0] ? 2 : 0);
          } else {
            draw_text_line(cr, val_x, sy, val_w, wg->h, wg->placeholder, 8.2, false,
                           pal->muted, 0);
          }
        }
        break;
      }

      case GW_TRISTATE_BTN: {
        TriState tv = wg->tptr ? *wg->tptr : TRI_INHERIT;
        const char *tstr = mwm_cfg_tristate_str(tv);
        Rgb tbdr = is_foc ? pal->accent : (tv != TRI_INHERIT ? mwm_cfg_mix_rgb(pal->border, pal->accent, 0.55) : pal->border);
        if (is_hov && !is_foc) tbdr = pal->sec;
        draw_box_card(cr, sx, sy, wg->w, wg->h, bg, tbdr);

        int tw = measure_text_w_ex(cr, tstr, 8.0, true, true) + 14;
        draw_text_line(cr, sx + 10, sy, wg->w - tw - 20, wg->h, wg->label, 8.4, is_foc, pal->text, 0);
        Rgb pbg = tv == TRI_ON ? mwm_cfg_mix_rgb(bg, pal->ok, 0.18)
                : (tv == TRI_OFF ? mwm_cfg_mix_rgb(bg, pal->danger, 0.18)
                : mwm_cfg_mix_rgb(bg, pal->border, 0.35));
        Rgb vfg = tv == TRI_ON ? pal->ok : (tv == TRI_OFF ? pal->danger : pal->muted);
        fill_rounded_rect(cr, sx + wg->w - tw - 8, sy + 6, tw, wg->h - 12, 5.0, pbg);
        draw_text_mono(cr, sx + wg->w - tw - 8, sy, tw, wg->h, tstr, 7.8, tv != TRI_INHERIT, vfg, 1);
        break;
      }

      case GW_OPTNUM_BOX: {
        bool hasv = wg->has_ptr ? *wg->has_ptr : false;
        bool is_editing = (app->editing_str && is_foc);
        Rgb obdr = is_editing ? pal->accent : (is_foc ? pal->accent : (hasv ? mwm_cfg_mix_rgb(pal->border, pal->accent, 0.55) : pal->border));
        if (is_hov && !is_foc) obdr = pal->sec;
        draw_box_card(cr, sx, sy, wg->w, wg->h, bg, obdr);

        int lw = measure_text_w(cr, wg->label, 8.2, is_foc);
        if (lw > wg->w / 2) lw = wg->w / 2;
        draw_text_line(cr, sx + 10, sy, lw + 4, wg->h, wg->label, 8.2, is_foc, pal->muted, 0);

        int vx = sx + 10 + lw + 6;
        int vw = (sx + wg->w - 10) - vx;
        if (vw > 10) {
          if (is_editing) {
            char disp[520];
            snprintf(disp, sizeof(disp), "%s|", app->edit_buf);
            draw_text_mono(cr, vx, sy, vw, wg->h, disp, 8.4, true, pal->text, 2);
          } else if (!hasv) {
            draw_text_mono(cr, vx, sy, vw, wg->h, "inherit", 8.0, false, pal->muted, 2);
          } else {
            char vbuf[24];
            if (wg->is_int) snprintf(vbuf, sizeof(vbuf), "%d", *wg->iptr);
            else snprintf(vbuf, sizeof(vbuf), "%.2f", *wg->dptr);
            draw_text_mono(cr, vx, sy, vw, wg->h, vbuf, 8.4, true, pal->accent, 2);
          }
        }
        break;
      }

      case GW_ACCENT_BTN: {
        Rgb abg = is_hov ? mwm_cfg_mix_rgb(pal->accent, pal->text, 0.16) : pal->accent;
        fill_rounded_rect(cr, sx, sy, wg->w, wg->h, 7.0, abg);
        if (is_foc) stroke_rounded_box(cr, sx, sy, wg->w, wg->h, 7.0, pal->text, 1.2);
        draw_icon_plus(cr, sx + 16.0, sy + wg->h * 0.5, pal->void_bg);
        draw_text_line(cr, sx + 28, sy, wg->w - 34, wg->h, wg->label, 8.8, true, pal->void_bg, 0);
        break;
      }

      case GW_DANGER_ICON_BTN: {
        Rgb dbg = is_hov ? mwm_cfg_mix_rgb(bg, pal->danger, 0.22) : bg;
        Rgb dbdr = is_foc ? pal->accent : (is_hov ? pal->danger : pal->border);
        draw_box_card(cr, sx, sy, wg->w, wg->h, dbg, dbdr);
        draw_icon_trash(cr, sx + wg->w * 0.5, sy + wg->h * 0.5,
                        (is_hov || is_foc) ? pal->danger : pal->muted);
        break;
      }

      case GW_ACTION_BTN: {
        Rgb abg = is_hov ? mwm_cfg_mix_rgb(bg, pal->accent, 0.14) : bg;
        Rgb abdr = is_foc ? pal->accent : (is_hov ? pal->accent : pal->border);
        draw_box_card(cr, sx, sy, wg->w, wg->h, abg, abdr);
        draw_text_line(cr, sx + 8, sy, wg->w - 16, wg->h, wg->label, 8.6, true,
                       is_hov ? pal->accent : pal->text, 1);
        break;
      }

      case GW_COLOR_SWATCH: {
        draw_box_card(cr, sx, sy, wg->w, wg->h, bg, bdr);
        Rgb sw_col = wg->swatch_fallback;
        bool has_val = (wg->sptr && wg->sptr[0] != '\0');
        if (has_val) mwm_cfg_parse_hex_rgb(wg->sptr, &sw_col);

        /* Rounded color swatch chip on the left */
        int chip_sz = 26;
        int chip_x = sx + 10;
        int chip_y = sy + (wg->h - chip_sz) / 2;
        fill_rounded_rect(cr, chip_x, chip_y, chip_sz, chip_sz, 6.0, sw_col);
        stroke_rounded_box(cr, chip_x, chip_y, chip_sz, chip_sz, 6.0, pal->text, 1.0);

        /* Two-line layout so label and hex code NEVER collide or truncate */
        int tx = chip_x + chip_sz + 10;
        int tw = wg->w - (chip_sz + 28);
        const char *code = has_val ? wg->sptr : "Auto";
        draw_text_line(cr, tx, sy + 6, tw, 17, wg->label, 8.4, true, pal->text, 0);
        draw_text_mono(cr, tx, sy + 24, tw, 15, code, 7.6, false,
                       has_val ? pal->accent : pal->muted, 0);
        break;
      }

      case GW_WALLPAPER_CARD: {
        bool selected = (wg->sptr && wg->seg_val && strcmp(wg->sptr, wg->seg_val) == 0);
        Rgb cbg = selected ? mwm_cfg_mix_rgb(pal->surface_bg, pal->accent, 0.10) : bg;
        if (selected) {
          draw_styled_box_card(cr, sx, sy, wg->w, wg->h, cbg, bstyle, bdr_a, bdr_b);
        } else {
          draw_box_card(cr, sx, sy, wg->w, wg->h, cbg, is_hov ? pal->sec : pal->border);
        }

        int tx = sx + 6;
        int ty = sy + 6;
        int tw = wg->w - 12;
        int th = wg->h - 30;
        cairo_save(cr);
        cairo_rounded_rect_path(cr, tx, ty, tw, th, 6.0);
        cairo_clip(cr);
        cairo_surface_t *thumb = get_wp_thumb(app, wg->wp_idx, wg->seg_val);
        if (thumb) {
          int iw = cairo_image_surface_get_width(thumb);
          int ih = cairo_image_surface_get_height(thumb);
          if (iw > 0 && ih > 0) {
            double sc = fmax((double)tw / (double)iw, (double)th / (double)ih);
            cairo_translate(cr, tx + (tw - iw * sc) * 0.5, ty + (th - ih * sc) * 0.5);
            cairo_scale(cr, sc, sc);
            cairo_set_source_surface(cr, thumb, 0, 0);
            cairo_paint(cr);
          }
        } else {
          cairo_pattern_t *gp = cairo_pattern_create_linear(tx, ty, tx + tw, ty + th);
          Rgb g1 = mwm_cfg_mix_rgb(pal->surface_bg, pal->accent, 0.25);
          Rgb g2 = mwm_cfg_mix_rgb(pal->void_bg, pal->sec, 0.22);
          cairo_pattern_add_color_stop_rgb(gp, 0.0, g1.r / 255.0, g1.g / 255.0, g1.b / 255.0);
          cairo_pattern_add_color_stop_rgb(gp, 1.0, g2.r / 255.0, g2.g / 255.0, g2.b / 255.0);
          cairo_set_source(cr, gp);
          cairo_rectangle(cr, tx, ty, tw, th);
          cairo_fill(cr);
          cairo_pattern_destroy(gp);
          draw_text_line(cr, tx + 4, ty, tw - 8, th, "Preview", 8.0, true, pal->muted, 1);
        }
        cairo_restore(cr);
        stroke_rounded_box(cr, tx, ty, tw, th, 6.0, selected ? pal->accent : pal->border, 1.0);
        if (selected) {
          fill_rounded_rect(cr, tx + tw - 22, ty + 6, 16, 16, 8.0, pal->accent);
          draw_icon_check(cr, tx + tw - 20, ty + 8, pal->void_bg);
        }
        draw_text_line(cr, sx + 8, sy + wg->h - 23, wg->w - 16, 20, wg->label, 8.0,
                       selected, selected ? pal->text : pal->muted, 0);
        break;
      }

      case GW_BORDER_PREVIEW: {
        /* Twilight backdrop inside rounded preview card so frosted blur & opacity are visible */
        cairo_save(cr);
        cairo_rounded_rect_path(cr, sx, sy, wg->w, wg->h, 10.0);
        cairo_clip(cr);
        cairo_pattern_t *bgpat = cairo_pattern_create_linear(sx, sy, sx + wg->w, sy + wg->h);
        Rgb b0 = mwm_cfg_mix_rgb(pal->void_bg, pal->accent, 0.16);
        Rgb b1 = mwm_cfg_mix_rgb(pal->void_bg, pal->sec, 0.18);
        cairo_pattern_add_color_stop_rgb(bgpat, 0.0, b0.r / 255.0, b0.g / 255.0, b0.b / 255.0);
        cairo_pattern_add_color_stop_rgb(bgpat, 0.55, pal->void_bg.r / 255.0, pal->void_bg.g / 255.0, pal->void_bg.b / 255.0);
        cairo_pattern_add_color_stop_rgb(bgpat, 1.0, b1.r / 255.0, b1.g / 255.0, b1.b / 255.0);
        cairo_set_source(cr, bgpat);
        cairo_rectangle(cr, sx, sy, wg->w, wg->h);
        cairo_fill(cr);
        cairo_pattern_destroy(bgpat);
        cairo_restore(cr);
        stroke_rounded_box(cr, sx, sy, wg->w, wg->h, 10.0, pal->border, 1.0);

        int pad_x = 16;
        int win_h = wg->h - 26;
        int win_w = (wg->w - pad_x * 2 - 16) / 2;
        int wy = sy + 13;
        double rad = (double)mwm_cfg_clamp_i(app->state->rounding, 0, 22);
        double bw = (double)mwm_cfg_clamp_i(app->state->border_size, 0, 8);
        double ang = (double)app->state->border_angle * (M_PI / 180.0);

        for (int wi = 0; wi < 2; wi++) {
          int wx = sx + pad_x + wi * (win_w + 16);
          bool is_act = (wi == 0);
          Rgb ca = is_act ? bdr_a : ibdr_a;
          Rgb cb = is_act ? bdr_b : ibdr_b;

          cairo_save(cr);
          if (app->state->shadow) {
            cairo_rounded_rect_path(cr, wx + 3, wy + 5, win_w, win_h, rad);
            cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, is_act ? 0.45 : 0.25);
            cairo_fill(cr);
          }
          if (is_act && strcmp(bstyle, "neon-glow") == 0 && bw > 0.5) {
            for (int gl = 3; gl >= 1; gl--) {
              cairo_rounded_rect_path(cr, wx, wy, win_w, win_h, rad);
              set_rgba(cr, ca, 0.14 * (4 - gl));
              cairo_set_line_width(cr, bw + gl * 3.0);
              cairo_stroke(cr);
            }
          }
          cairo_rounded_rect_path(cr, wx, wy, win_w, win_h, rad);
          Rgb fill_c = is_act ? pal->surface_bg : mwm_cfg_mix_rgb(pal->surface_bg, pal->void_bg, app->state->dim_inactive ? 0.45 : 0.15);
          double fill_alpha = is_act ? (app->state->blur ? fmin(app->state->active_opacity, 0.80) : app->state->active_opacity) : 0.88;
          set_rgba(cr, fill_c, fill_alpha);
          cairo_fill(cr);

          if (bw > 0.5) {
            cairo_rounded_rect_path(cr, wx + bw * 0.5, wy + bw * 0.5, win_w - bw, win_h - bw, fmax(0.0, rad - bw * 0.5));
            cairo_set_line_width(cr, bw);
            if (!is_act || strcmp(bstyle, "solid") == 0) {
              set_rgb(cr, ca);
              cairo_stroke(cr);
            } else if (strcmp(bstyle, "chromatic-ring") == 0) {
              cairo_pattern_t *pat = cairo_pattern_create_linear(
                  wx + win_w * 0.5 - cos(ang) * win_w * 0.5,
                  wy + win_h * 0.5 - sin(ang) * win_h * 0.5,
                  wx + win_w * 0.5 + cos(ang) * win_w * 0.5,
                  wy + win_h * 0.5 + sin(ang) * win_h * 0.5);
              for (int st = 0; st <= 6; st++) {
                Rgb hc = hsv_to_rgb((double)app->state->border_angle + st * 60.0, 0.92, 1.0);
                cairo_pattern_add_color_stop_rgb(pat, st / 6.0, hc.r / 255.0, hc.g / 255.0, hc.b / 255.0);
              }
              cairo_set_source(cr, pat);
              cairo_stroke(cr);
              cairo_pattern_destroy(pat);
            } else if (strcmp(bstyle, "chromatic-gradient") == 0) {
              double dx = cos(ang) * win_w * 0.5, dy = sin(ang) * win_h * 0.5;
              cairo_pattern_t *pat = cairo_pattern_create_linear(
                  wx + win_w * 0.5 - dx, wy + win_h * 0.5 - dy,
                  wx + win_w * 0.5 + dx, wy + win_h * 0.5 + dy);
              Rgb mid = hsv_to_rgb(fmod((double)app->state->border_angle + 180.0, 360.0), 0.85, 0.98);
              cairo_pattern_add_color_stop_rgb(pat, 0.0, ca.r / 255.0, ca.g / 255.0, ca.b / 255.0);
              cairo_pattern_add_color_stop_rgb(pat, 0.5, mid.r / 255.0, mid.g / 255.0, mid.b / 255.0);
              cairo_pattern_add_color_stop_rgb(pat, 1.0, cb.r / 255.0, cb.g / 255.0, cb.b / 255.0);
              cairo_set_source(cr, pat);
              cairo_stroke(cr);
              cairo_pattern_destroy(pat);
            } else if (strcmp(bstyle, "double-frame") == 0) {
              set_rgb(cr, ca);
              cairo_stroke(cr);
              double inset = bw + 2.5;
              if (win_w > inset * 2 + 4 && win_h > inset * 2 + 4) {
                cairo_rounded_rect_path(cr, wx + inset, wy + inset, win_w - inset * 2, win_h - inset * 2, fmax(0.0, rad - inset));
                set_rgb(cr, cb);
                cairo_set_line_width(cr, fmax(1.0, bw * 0.5));
                cairo_stroke(cr);
              }
            } else {
              double dx = cos(ang) * win_w * 0.5, dy = sin(ang) * win_h * 0.5;
              cairo_pattern_t *pat = cairo_pattern_create_linear(
                  wx + win_w * 0.5 - dx, wy + win_h * 0.5 - dy,
                  wx + win_w * 0.5 + dx, wy + win_h * 0.5 + dy);
              cairo_pattern_add_color_stop_rgb(pat, 0.0, ca.r / 255.0, ca.g / 255.0, ca.b / 255.0);
              cairo_pattern_add_color_stop_rgb(pat, 1.0, cb.r / 255.0, cb.g / 255.0, cb.b / 255.0);
              cairo_set_source(cr, pat);
              cairo_stroke(cr);
              cairo_pattern_destroy(pat);
            }
          }
          cairo_restore(cr);

          if (is_act) {
            char sub[96];
            snprintf(sub, sizeof(sub), "%s · %dpx · r%d%s", bstyle,
                     app->state->border_size, app->state->rounding,
                     app->state->blur ? " · blur" : "");
            draw_text_line(cr, wx + 10, wy + win_h / 2 - 17, win_w - 20, 18,
                           "Active Window", 8.6, true, pal->text, 1);
            draw_text_mono(cr, wx + 10, wy + win_h / 2 + 1, win_w - 20, 16,
                           sub, 7.4, false, pal->accent, 1);
          } else {
            draw_text_line(cr, wx + 10, wy, win_w - 20, win_h,
                           "Inactive Window", 8.4, false, pal->muted, 1);
          }
        }
        break;
      }

      case GW_LAYOUT_PREVIEW: {
        draw_box_card(cr, sx, sy, wg->w, wg->h, pal->void_bg, pal->border);
        int go = mwm_cfg_clamp_i(app->state->gaps_out / 3, 2, 16);
        int gi = mwm_cfg_clamp_i(app->state->gaps_in / 3, 1, 12);
        int ax = sx + go, ay = sy + go;
        int aw = wg->w - go * 2, ah = wg->h - go * 2;
        if (aw < 40) aw = 40;
        if (ah < 30) ah = 30;

        typedef struct { int x, y, w, h; } Rect4;
        Rect4 rs[4];
        int rn = 4;
        const char *ly = app->state->tiling_layout;

        if (strcmp(ly, "monocle") == 0) {
          rn = 1;
          rs[0] = (Rect4){ax, ay, aw, ah};
        } else if (strcmp(ly, "columns") == 0) {
          int cw4 = (aw - gi * 3) / 4;
          for (int k = 0; k < 4; k++) {
            rs[k] = (Rect4){ax + k * (cw4 + gi), ay, (k == 3) ? (ax + aw - (ax + k * (cw4 + gi))) : cw4, ah};
          }
        } else if (strcmp(ly, "master") == 0) {
          int mw = (int)(aw * mwm_cfg_clamp_d(app->state->master_ratio, 0.25, 0.80)) - gi / 2;
          int sw = aw - mw - gi;
          int sh = (ah - gi * 2) / 3;
          rs[0] = (Rect4){ax, ay, mw, ah};
          for (int k = 0; k < 3; k++) {
            rs[k + 1] = (Rect4){ax + mw + gi, ay + k * (sh + gi), sw, (k == 2) ? (ay + ah - (ay + k * (sh + gi))) : sh};
          }
        } else if (strcmp(ly, "centered-master") == 0) {
          int mw = (int)(aw * mwm_cfg_clamp_d(app->state->master_ratio, 0.35, 0.70));
          int side_w = (aw - mw - gi * 2) / 2;
          int sh2 = (ah - gi) / 2;
          rs[0] = (Rect4){ax + side_w + gi, ay, mw, ah};
          rs[1] = (Rect4){ax, ay, side_w, ah};
          rs[2] = (Rect4){ax + side_w + gi + mw + gi, ay, aw - side_w - mw - gi * 2, sh2};
          rs[3] = (Rect4){ax + side_w + gi + mw + gi, ay + sh2 + gi, aw - side_w - mw - gi * 2, ah - sh2 - gi};
        } else if (strcmp(ly, "fibonacci") == 0) {
          double sr = mwm_cfg_clamp_d(app->state->spiral_ratio, 0.35, 0.75);
          int rx = ax, ry = ay, rw = aw, rh = ah;
          for (int k = 0; k < 4; k++) {
            if (k == 3) { rs[k] = (Rect4){rx, ry, rw, rh}; break; }
            int dir = k % 4;
            if (dir == 0) {
              int w1 = (int)(rw * sr) - gi / 2;
              rs[k] = (Rect4){rx, ry, w1, rh};
              rx += w1 + gi; rw -= w1 + gi;
            } else if (dir == 1) {
              int h1 = (int)(rh * sr) - gi / 2;
              rs[k] = (Rect4){rx, ry, rw, h1};
              ry += h1 + gi; rh -= h1 + gi;
            } else {
              int w1 = (int)(rw * sr) - gi / 2;
              rs[k] = (Rect4){rx + rw - w1, ry, w1, rh};
              rw -= w1 + gi;
            }
          }
        } else if (strcmp(ly, "float") == 0) {
          rn = 3;
          rs[0] = (Rect4){ax + 12, ay + 8, aw / 2, ah - 24};
          rs[1] = (Rect4){ax + aw / 3, ay + 18, aw / 2, ah - 26};
          rs[2] = (Rect4){ax + aw / 2 - 10, ay + 6, aw / 2, ah - 22};
        } else {
          /* Dwindle */
          int rx = ax, ry = ay, rw = aw, rh = ah;
          for (int k = 0; k < 4; k++) {
            if (k == 3) { rs[k] = (Rect4){rx, ry, rw, rh}; break; }
            if (rw >= rh) {
              int w1 = (rw - gi) / 2;
              rs[k] = (Rect4){rx, ry, w1, rh};
              rx += w1 + gi; rw -= w1 + gi;
            } else {
              int h1 = (rh - gi) / 2;
              rs[k] = (Rect4){rx, ry, rw, h1};
              ry += h1 + gi; rh -= h1 + gi;
            }
          }
        }

        for (int k = 0; k < rn; k++) {
          bool is_act = (k == 0);
          Rgb wbg = is_act ? pal->surface_bg : pal->panel_bg;
          if (is_act) {
            draw_styled_box_card(cr, rs[k].x, rs[k].y, rs[k].w, rs[k].h, wbg, bstyle, bdr_a, bdr_b);
          } else {
            Rgb rest_a = mwm_cfg_mix_rgb(bdr_a, pal->border, 0.55);
            Rgb rest_b = mwm_cfg_mix_rgb(bdr_b, pal->border, 0.55);
            draw_styled_box_card(cr, rs[k].x, rs[k].y, rs[k].w, rs[k].h, wbg, bstyle, rest_a, rest_b);
          }
          char nbuf[8];
          snprintf(nbuf, sizeof(nbuf), "%d", k + 1);
          draw_text_line(cr, rs[k].x, rs[k].y, rs[k].w, rs[k].h, nbuf, 8.6, is_act,
                         is_act ? pal->accent : pal->muted, 1);
        }
        break;
      }

      case GW_LOCK_PREVIEW: {
        cairo_save(cr);
        cairo_rounded_rect_path(cr, sx, sy, wg->w, wg->h, 10.0);
        cairo_clip(cr);

        /* Miniature backdrop simulating blurred wallpaper + dim scrim */
        cairo_pattern_t *bgpat = cairo_pattern_create_linear(sx, sy, sx + wg->w, sy + wg->h);
        Rgb b0 = mwm_cfg_mix_rgb(pal->void_bg, pal->accent, 0.24);
        Rgb b1 = mwm_cfg_mix_rgb(pal->void_bg, pal->sec, 0.26);
        cairo_pattern_add_color_stop_rgb(bgpat, 0.0, b0.r / 255.0, b0.g / 255.0, b0.b / 255.0);
        cairo_pattern_add_color_stop_rgb(bgpat, 0.52, pal->surface_bg.r / 255.0, pal->surface_bg.g / 255.0, pal->surface_bg.b / 255.0);
        cairo_pattern_add_color_stop_rgb(bgpat, 1.0, b1.r / 255.0, b1.g / 255.0, b1.b / 255.0);
        cairo_set_source(cr, bgpat);
        cairo_rectangle(cr, sx, sy, wg->w, wg->h);
        cairo_fill(cr);
        cairo_pattern_destroy(bgpat);

        /* Ambient backdrop horizon accents that soften with blur_radius */
        double blur_t = mwm_cfg_clamp_d((double)app->state->lock_blur_radius / 20.0, 0.0, 1.0);
        double orb_r = 46.0 + blur_t * 64.0;
        cairo_pattern_t *orb1 = cairo_pattern_create_radial(
            sx + wg->w * 0.22, sy + wg->h * 0.34, 4.0,
            sx + wg->w * 0.22, sy + wg->h * 0.34, orb_r);
        cairo_pattern_add_color_stop_rgba(orb1, 0.0, pal->accent.r / 255.0, pal->accent.g / 255.0, pal->accent.b / 255.0, 0.36 - blur_t * 0.14);
        cairo_pattern_add_color_stop_rgba(orb1, 1.0, pal->accent.r / 255.0, pal->accent.g / 255.0, pal->accent.b / 255.0, 0.0);
        cairo_set_source(cr, orb1);
        cairo_rectangle(cr, sx, sy, wg->w, wg->h);
        cairo_fill(cr);
        cairo_pattern_destroy(orb1);

        cairo_pattern_t *orb2 = cairo_pattern_create_radial(
            sx + wg->w * 0.78, sy + wg->h * 0.68, 4.0,
            sx + wg->w * 0.78, sy + wg->h * 0.68, orb_r);
        cairo_pattern_add_color_stop_rgba(orb2, 0.0, pal->sec.r / 255.0, pal->sec.g / 255.0, pal->sec.b / 255.0, 0.34 - blur_t * 0.14);
        cairo_pattern_add_color_stop_rgba(orb2, 1.0, pal->sec.r / 255.0, pal->sec.g / 255.0, pal->sec.b / 255.0, 0.0);
        cairo_set_source(cr, orb2);
        cairo_rectangle(cr, sx, sy, wg->w, wg->h);
        cairo_fill(cr);
        cairo_pattern_destroy(orb2);

        /* Apply configured dim scrim opacity */
        double dim_a = mwm_cfg_clamp_d(app->state->lock_dim_opacity, 0.0, 0.90);
        if (dim_a > 0.001) {
          cairo_set_source_rgba(cr, (pal->void_bg.r / 255.0) * 0.6,
                                (pal->void_bg.g / 255.0) * 0.6,
                                (pal->void_bg.b / 255.0) * 0.6, dim_a);
          cairo_rectangle(cr, sx, sy, wg->w, wg->h);
          cairo_fill(cr);
        }

        /* Live clock & date above unlock card */
        time_t now_t = time(NULL);
        struct tm tm_now;
        localtime_r(&now_t, &tm_now);
        char tbuf[32], dbuf[64];
        strftime(tbuf, sizeof(tbuf), app->state->lock_clock_24h ? "%H:%M" : "%I:%M %p", &tm_now);
        strftime(dbuf, sizeof(dbuf), "%A, %B %d", &tm_now);

        if (app->state->lock_show_clock) {
          draw_text_line(cr, sx + 12, sy + 12, wg->w - 24, 30, tbuf, 19.0, true, pal->text, 1);
        }
        if (app->state->lock_show_date) {
          int dy = app->state->lock_show_clock ? (sy + 44) : (sy + 26);
          draw_text_line(cr, sx + 12, dy, wg->w - 24, 16, dbuf, 8.2, false, pal->muted, 1);
        }

        /* Miniature mlock unlock card */
        int card_w = wg->w < 260 ? (wg->w - 32) : 224;
        int card_h = 98;
        int card_x = sx + (wg->w - card_w) / 2;
        int card_y = sy + 68;
        double crad = (double)mwm_cfg_clamp_i(app->state->rounding > 0 ? app->state->rounding : 10, 0, 16);

        cairo_rounded_rect_path(cr, card_x - 1, card_y + 4, card_w + 2, card_h + 2, crad + 1.0);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.38);
        cairo_fill(cr);

        cairo_rounded_rect_path(cr, card_x, card_y, card_w, card_h, crad);
        set_rgba(cr, pal->surface_bg, 0.92);
        cairo_fill(cr);

        cairo_pattern_t *cgrad = cairo_pattern_create_linear(card_x, card_y, card_x + card_w, card_y + card_h);
        cairo_pattern_add_color_stop_rgba(cgrad, 0.0, pal->accent.r / 255.0, pal->accent.g / 255.0, pal->accent.b / 255.0, 0.92);
        cairo_pattern_add_color_stop_rgba(cgrad, 1.0, pal->sec.r / 255.0, pal->sec.g / 255.0, pal->sec.b / 255.0, 0.92);
        cairo_rounded_rect_path(cr, card_x + 0.75, card_y + 0.75, card_w - 1.5, card_h - 1.5, crad);
        cairo_set_source(cr, cgrad);
        cairo_set_line_width(cr, (double)mwm_cfg_clamp_i(app->state->border_size > 0 ? app->state->border_size : 2, 1, 4));
        cairo_stroke(cr);
        cairo_pattern_destroy(cgrad);

        draw_text_mono(cr, card_x + 8, card_y + 9, card_w - 16, 13, "MODERNWM SESSION LOCK", 6.6, true, pal->accent, 1);
        if (app->state->lock_show_user) {
          const char *uname = getenv("USER");
          if (!uname || !uname[0]) uname = "user";
          draw_text_line(cr, card_x + 8, card_y + 24, card_w - 16, 18, uname, 9.6, true, pal->text, 1);
        }

        int px = card_x + 18, py = card_y + 49, pw = card_w - 36, ph = 24;
        fill_rounded_rect(cr, px, py, pw, ph, 6.0, pal->void_bg);
        stroke_rounded_box(cr, px, py, pw, ph, 6.0, pal->accent, 1.0);
        draw_text_mono(cr, px + 8, py, pw - 16, ph, "••••••••", 8.5, true, pal->text, 1);

        draw_text_line(cr, card_x + 8, card_y + 77, card_w - 16, 14, "Press Enter to unlock", 7.0, false, pal->muted, 1);

        /* Status meta strip along bottom of preview */
        char idle_s[32];
        int sec = app->state->idle_lock_timeout;
        if (sec <= 0) snprintf(idle_s, sizeof(idle_s), "Off");
        else if (sec < 60) snprintf(idle_s, sizeof(idle_s), "%ds", sec);
        else if (sec % 60 == 0) snprintf(idle_s, sizeof(idle_s), "%dm", sec / 60);
        else snprintf(idle_s, sizeof(idle_s), "%dm %ds", sec / 60, sec % 60);

        char meta[128];
        snprintf(meta, sizeof(meta), "Auto-lock: %s  ·  Blur %d  ·  Dim %d%%",
                 idle_s, app->state->lock_blur_radius, (int)lround(dim_a * 100.0));
        draw_text_mono(cr, sx + 12, sy + wg->h - 20, wg->w - 24, 15, meta, 7.2, false, pal->muted, 2);

        cairo_restore(cr);
        stroke_rounded_box(cr, sx, sy, wg->w, wg->h, 10.0, pal->border, 1.0);
        break;
      }
    }
  }

  /* Scrollbar when content exceeds viewport */
  if (max_scroll > 0 && g.sb_h > 20) {
    fill_rect(cr, g.sb_x, g.sb_y, g.sb_w, g.sb_h, mwm_cfg_mix_rgb(pal->void_bg, pal->panel_bg, 0.45));
    double thumb_h = ((double)g.body_h / (double)app->canvas_h) * (double)g.sb_h;
    if (thumb_h < 28.0) thumb_h = 28.0;
    if (thumb_h > (double)g.sb_h) thumb_h = (double)g.sb_h;
    double thumb_y = (double)g.sb_y + ((double)app->scroll_y / (double)max_scroll) * ((double)g.sb_h - thumb_h);
    cairo_rounded_rect_path(cr, g.sb_x + 1.5, thumb_y + 3.0, g.sb_w - 3.0, thumb_h - 6.0, 2.5);
    set_rgba(cr, app->drag_scrollbar ? pal->text : pal->accent, app->drag_scrollbar ? 0.90 : 0.62);
    cairo_fill(cr);
  }

  cairo_restore(cr);

  /* ---------------- 4. BOTTOM LEGEND BAR ---------------- */
  int fy = h - g.footer_h;
  fill_rect(cr, 0, fy, w, g.footer_h, pal->panel_bg);
  cairo_save(cr);
  cairo_set_line_width(cr, 1.0);
  set_rgb(cr, pal->border);
  cairo_move_to(cr, 0.0, (double)fy + 0.5);
  cairo_line_to(cr, (double)w, (double)fy + 0.5);
  cairo_stroke(cr);
  cairo_restore(cr);

  char pal_lbl[128];
  const char *sel_lbl = NULL;
  if (app->hover_widget_id >= 0) {
    for (int i = 0; i < app->wcount; i++) {
      if (app->widgets[i].id == app->hover_widget_id && app->widgets[i].label[0]) {
        sel_lbl = app->widgets[i].label;
        break;
      }
    }
  } else if (active_wid >= 0 && active_wid < app->wcount && app->widgets[active_wid].label[0]) {
    sel_lbl = app->widgets[active_wid].label;
  }
  if (sel_lbl) {
    snprintf(pal_lbl, sizeof(pal_lbl), "%s  ·  Tab Section  ·  S Save", sel_lbl);
  } else {
    snprintf(pal_lbl, sizeof(pal_lbl), "Theme: %s  ·  Tab Section  ·  S Save", pal->name);
  }
  int left_w = (w * 3) / 5;
  if (left_w > 60) {
    draw_text_line(cr, 14, fy, left_w, g.footer_h, pal_lbl, 8.0, false, pal->muted, 0);
  }
  if (w - left_w - 28 > 60) {
    draw_text_line(cr, left_w + 16, fy, w - left_w - 28, g.footer_h,
                   app->status_msg, 8.0, false, pal->accent, 2);
  }

  /* ---------------- 5. CHROMATIC COLOR WHEEL MODAL OVERLAY ---------------- */
  if (app->picker_open) {
    ensure_wheel_surface(app);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.62);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_fill(cr);

    int mw = 436, mh = 342;
    int mx = (w - mw) / 2;
    int my = (h - mh) / 2;
    draw_rounded_card(cr, mx, my, mw, mh, 12.0, pal->panel_bg, pal->border);

    /* Header */
    cairo_save(cr);
    cairo_rounded_rect_path(cr, mx + 1, my + 1, mw - 2, mh - 2, 11.0);
    cairo_clip(cr);
    fill_rect(cr, mx + 1, my + 1, mw - 2, 38, pal->surface_bg);
    cairo_restore(cr);
    draw_text_line(cr, mx + 16, my + 2, mw - 64, 36, app->picker_title, 9.6, true, pal->text, 0);
    draw_rounded_card(cr, mx + mw - 34, my + 7, 24, 24, 6.0, pal->panel_bg, pal->border);
    draw_text_line(cr, mx + mw - 34, my + 7, 24, 24, "×", 10.0, true, pal->text, 1);

    /* Wheel (184x184) */
    int wx = mx + 20, wy = my + 52, wsz = 184;
    if (app->wheel_surf) {
      cairo_set_source_surface(cr, app->wheel_surf, wx, wy);
      cairo_paint(cr);
      if (app->picker_v < 0.995) {
        cairo_arc(cr, wx + wsz * 0.5, wy + wsz * 0.5, wsz * 0.5 - 2.0, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0 - app->picker_v);
        cairo_fill(cr);
      }
    }
    double rad = wsz * 0.5 - 2.0;
    double hr = app->picker_h * (M_PI / 180.0);
    double px = wx + wsz * 0.5 + cos(hr) * app->picker_s * rad;
    double py = wy + wsz * 0.5 + sin(hr) * app->picker_s * rad;
    cairo_save(cr);
    cairo_arc(cr, px, py, 6.5, 0, 2.0 * M_PI);
    cairo_set_source_rgb(cr, 1.0, 1.0, 1.0);
    cairo_set_line_width(cr, 2.2);
    cairo_stroke(cr);
    cairo_arc(cr, px, py, 4.2, 0, 2.0 * M_PI);
    cairo_set_source_rgb(cr, 0.0, 0.0, 0.0);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);
    cairo_restore(cr);

    /* Vertical Brightness (V) bar */
    int vx = wx + wsz + 16, vy = wy, vw = 24, vh = wsz;
    Rgb full_col = hsv_to_rgb(app->picker_h, app->picker_s, 1.0);
    cairo_save(cr);
    cairo_rounded_rect_path(cr, vx, vy, vw, vh, 6.0);
    cairo_clip(cr);
    cairo_pattern_t *vp = cairo_pattern_create_linear(vx, vy, vx, vy + vh);
    cairo_pattern_add_color_stop_rgb(vp, 0.0, full_col.r / 255.0, full_col.g / 255.0, full_col.b / 255.0);
    cairo_pattern_add_color_stop_rgb(vp, 1.0, 0.0, 0.0, 0.0);
    cairo_set_source(cr, vp);
    cairo_rectangle(cr, vx, vy, vw, vh);
    cairo_fill(cr);
    cairo_pattern_destroy(vp);
    cairo_restore(cr);
    stroke_rounded_box(cr, vx, vy, vw, vh, 6.0, pal->border, 1.0);

    double vty = vy + (1.0 - app->picker_v) * vh;
    fill_rounded_rect(cr, vx - 2, vty - 3, vw + 4, 6, 3.0, (Rgb){255, 255, 255});
    stroke_rounded_box(cr, vx - 2, vty - 3, vw + 4, 6, 3.0, (Rgb){15, 18, 28}, 1.2);

    /* Right panel: Live preview + readout + buttons */
    int rx = vx + vw + 18;
    int rw = mx + mw - rx - 18;
    Rgb cur_rgb = hsv_to_rgb(app->picker_h, app->picker_s, app->picker_v);
    fill_rounded_rect(cr, rx, wy, rw, 58, 8.0, cur_rgb);
    stroke_rounded_box(cr, rx, wy, rw, 58, 8.0, pal->text, 1.0);

    char hex_out[16];
    snprintf(hex_out, sizeof(hex_out), "#%02X%02X%02X", cur_rgb.r, cur_rgb.g, cur_rgb.b);
    draw_text_mono(cr, rx, wy + 66, rw, 20, hex_out, 10.0, true, pal->text, 1);
    char rgb_out[48];
    snprintf(rgb_out, sizeof(rgb_out), "RGB %d, %d, %d", cur_rgb.r, cur_rgb.g, cur_rgb.b);
    draw_text_mono(cr, rx, wy + 88, rw, 18, rgb_out, 7.8, false, pal->muted, 1);

    if (app->picker_allow_empty) {
      draw_rounded_card(cr, rx, wy + 114, rw, 30, 7.0, pal->surface_bg, pal->border);
      draw_text_line(cr, rx, wy + 114, rw, 30, "Reset to Auto", 8.2, false, pal->text, 1);
    }
    fill_rounded_rect(cr, rx, wy + 150, rw, 34, 7.0, pal->accent);
    draw_text_line(cr, rx, wy + 150, rw, 34, "Done", 8.8, true, pal->void_bg, 1);

    /* Quick Chromatic Swatches row */
    static const Rgb quick_sw[12] = {
      {229, 154, 36}, {56, 189, 248}, {34, 211, 238}, {52, 211, 153},
      {167, 139, 250}, {244, 114, 182}, {251, 113, 133}, {250, 204, 21},
      {248, 250, 252}, {148, 163, 184}, {44, 50, 62}, {28, 32, 39},
    };
    draw_text_line(cr, mx + 20, my + 252, mw - 40, 16, "Quick Swatches", 7.8, true, pal->muted, 0);
    int sw_step = (mw - 40) / 12;
    for (int k = 0; k < 12; k++) {
      int qx = mx + 20 + k * sw_step;
      int qy = my + 274;
      fill_rounded_rect(cr, qx, qy, sw_step - 5, 28, 5.0, quick_sw[k]);
      stroke_rounded_box(cr, qx, qy, sw_step - 5, 28, 5.0, pal->border, 1.0);
    }
    draw_text_line(cr, mx + 20, my + 310, mw - 40, 18,
                   "Drag wheel for hue & saturation · Drag bar for brightness", 7.6, false, pal->muted, 1);
  }

  cairo_surface_flush(cs);
  cairo_destroy(cr);
  cairo_surface_destroy(cs);

  buf->busy = true;
  if (app->compositor_ver >= 3) {
    wl_surface_set_buffer_scale(app->surface, scale);
  }
  wl_surface_attach(app->surface, buf->wl_buf, 0, 0);
  wl_surface_damage(app->surface, 0, 0, w, h);
  wl_surface_commit(app->surface);
  app->need_redraw = false;
}

/* ---------- Editing & Widget Value Manipulation ---------- */

static void set_slider_ratio(WaylandGui *app, GuiWidget *wg, double ratio) {
  ratio = mwm_cfg_clamp_d(ratio, 0.0, 1.0);
  if (wg->step <= 0.0) return;                 /* guard divide-by-zero on step */
  double raw = wg->minv + ratio * (wg->maxv - wg->minv);
  double snapped = round(raw / wg->step) * wg->step;
  snapped = mwm_cfg_clamp_d(snapped, wg->minv, wg->maxv);
  snapped = round(snapped * 100.0) / 100.0;
  if (wg->is_int && wg->iptr) {
    *wg->iptr = (int)lround(snapped);
    snprintf(app->status_msg, sizeof(app->status_msg), "%s = %d", wg->label, *wg->iptr);
  } else if (wg->dptr) {
    *wg->dptr = snapped;
    snprintf(app->status_msg, sizeof(app->status_msg), "%s = %.2f", wg->label, *wg->dptr);
  }
  app->dirty = true;
  app->reloaded_flash = false;
}

static void step_numeric_widget(WaylandGui *app, GuiWidget *wg, int dir) {
  if (!wg) return;
  if (wg->kind == GW_SLIDER_CARD) {
    /* NULL-check iptr/dptr before dereferencing */
    if (wg->is_int ? !wg->iptr : !wg->dptr) return;
    double cur = wg->is_int ? (double)(*wg->iptr) : *wg->dptr;
    double nxt = round(mwm_cfg_clamp_d(cur + dir * wg->step, wg->minv, wg->maxv) * 100.0) / 100.0;
    if (wg->is_int && wg->iptr) {
      *wg->iptr = (int)lround(nxt);
      snprintf(app->status_msg, sizeof(app->status_msg), "%s = %d", wg->label, *wg->iptr);
    } else if (wg->dptr) {
      *wg->dptr = nxt;
      snprintf(app->status_msg, sizeof(app->status_msg), "%s = %.2f", wg->label, *wg->dptr);
    }
    app->dirty = true;
    app->reloaded_flash = false;
  } else if (wg->kind == GW_OPTNUM_BOX && wg->has_ptr) {
    if (!(*wg->has_ptr)) {
      *wg->has_ptr = true;
      double initial = dir < 0 ? wg->minv : wg->maxv;
      if (wg->is_int && wg->iptr) *wg->iptr = (int)lround(initial);
      else if (wg->dptr) *wg->dptr = initial;
    } else {
      if (wg->is_int ? !wg->iptr : !wg->dptr) return;   /* NULL-check before deref */
      double cur = wg->is_int ? (double)(*wg->iptr) : *wg->dptr;
      double raw_next = cur + dir * wg->step;
      if (raw_next < wg->minv - 1e-6 || raw_next > wg->maxv + 1e-6) {
        *wg->has_ptr = false;
      } else {
        double nxt = round(mwm_cfg_clamp_d(raw_next, wg->minv, wg->maxv) * 100.0) / 100.0;
        if (wg->is_int && wg->iptr) *wg->iptr = (int)lround(nxt);
        else if (wg->dptr) *wg->dptr = nxt;
      }
    }
    app->dirty = true;
    app->reloaded_flash = false;
  }
}

static GuiWidget *get_focused_widget(WaylandGui *app) {
  int focusables[MAX_WIDGETS];
  int fcount = 0;
  for (int i = 0; i < app->wcount; i++) {
    if (app->widgets[i].focusable) focusables[fcount++] = i;
  }
  if (fcount == 0) return NULL;
  int fi = mwm_cfg_clamp_i(app->focus_idx, 0, fcount - 1);
  return &app->widgets[focusables[fi]];
}

static void commit_inline_edit(WaylandGui *app) {
  if (!app->editing_str) return;
  GuiWidget *wg = get_focused_widget(app);
  app->editing_str = false;
  if (!wg) return;

  if (wg->kind == GW_INPUT_BOX && wg->sptr) {
    if (wg->is_palette_hex) {
      mwm_cfg_normalize_hex_opt(app->edit_buf, wg->sptr, wg->scap, false);
      const MwmPalette *cur_p = mwm_cfg_find_palette(app->state->palette_preset);
      if (strcmp(app->state->palette_preset, "custom") != 0 &&
          !mwm_cfg_palette_matches_preset(app->state, cur_p)) {
        mwm_cfg_safe_copy(app->state->palette_preset, sizeof(app->state->palette_preset), "custom");
      }
    } else if (wg->is_hex_opt) {
      mwm_cfg_normalize_hex_opt(app->edit_buf, wg->sptr, wg->scap, true);
    } else {
      mwm_cfg_safe_copy(wg->sptr, wg->scap, app->edit_buf);
    }
    app->dirty = true;
    app->reloaded_flash = false;
    snprintf(app->status_msg, sizeof(app->status_msg), "Updated %s",
             wg->label[0] ? wg->label : "match pattern");
  } else if (wg->kind == GW_OPTNUM_BOX && wg->has_ptr) {
    char tmp[64];
    mwm_cfg_safe_copy(tmp, sizeof(tmp), app->edit_buf);
    char *t = mwm_cfg_trim_inplace(tmp);
    if (!t[0] || mwm_cfg_ci_eq(t, "inherit")) {
      *wg->has_ptr = false;
      snprintf(app->status_msg, sizeof(app->status_msg), "%s = inherit", wg->label);
    } else {
      char *end = NULL;
      double n = strtod(t, &end);
      if (end != t) {
        *wg->has_ptr = true;
        n = mwm_cfg_clamp_d(n, wg->minv, wg->maxv);
        if (wg->is_int && wg->iptr) *wg->iptr = (int)lround(n);
        else if (wg->dptr) *wg->dptr = round(n * 100.0) / 100.0;
        snprintf(app->status_msg, sizeof(app->status_msg), "%s updated", wg->label);
      }
    }
    app->dirty = true;
    app->reloaded_flash = false;
  }
}

static void start_inline_edit(WaylandGui *app, GuiWidget *wg) {
  if (!wg) return;
  if (wg->kind == GW_INPUT_BOX && wg->sptr) {
    mwm_cfg_safe_copy(app->edit_buf, sizeof(app->edit_buf), wg->sptr);
    app->edit_cursor = (int)strlen(app->edit_buf);
    app->editing_str = true;
    snprintf(app->status_msg, sizeof(app->status_msg),
             "Editing %s (Enter to apply, Esc to cancel)",
             wg->label[0] ? wg->label : "rule match");
  } else if (wg->kind == GW_OPTNUM_BOX && wg->has_ptr) {
    if (*wg->has_ptr) {
      if (wg->is_int) snprintf(app->edit_buf, sizeof(app->edit_buf), "%d", *wg->iptr);
      else snprintf(app->edit_buf, sizeof(app->edit_buf), "%.2f", *wg->dptr);
    } else {
      app->edit_buf[0] = '\0';
    }
    app->edit_cursor = (int)strlen(app->edit_buf);
    app->editing_str = true;
    snprintf(app->status_msg, sizeof(app->status_msg),
             "Type %s value or clear for inherit", wg->label);
  }
}

static void trigger_save_reload(WaylandGui *app) {
  commit_inline_edit(app);
  bool saved = mwm_cfg_save_and_reload(app->state, app->config_dir, app->config_path,
                      &app->reloaded_flash, app->status_msg, sizeof(app->status_msg));
  if (saved) app->dirty = false;   /* clear dirty only on successful save */
  app->flash_expire_ms = now_ms() + 2000;
  app->need_redraw = true;
}

static void ensure_widget_visible(WaylandGui *app, const GuiWidget *wg, int body_h) {
  if (!wg) return;
  if (wg->y - 8 < app->scroll_y) app->scroll_y = wg->y - 8;
  if (wg->y + wg->h + 8 > app->scroll_y + body_h) {
    app->scroll_y = wg->y + wg->h + 8 - body_h;
  }
  if (app->scroll_y < 0) app->scroll_y = 0;
}

static void picker_commit_hsv(WaylandGui *app) {
  if (!app->picker_target || app->picker_cap < 8) return;
  Rgb c = hsv_to_rgb(app->picker_h, app->picker_s, app->picker_v);
  snprintf(app->picker_target, app->picker_cap, "#%02x%02x%02x", c.r, c.g, c.b);
  if (app->picker_is_palette) {
    const MwmPalette *cur_p = mwm_cfg_find_palette(app->state->palette_preset);
    if (strcmp(app->state->palette_preset, "custom") != 0 &&
        !mwm_cfg_palette_matches_preset(app->state, cur_p)) {
      mwm_cfg_safe_copy(app->state->palette_preset, sizeof(app->state->palette_preset), "custom");
    }
  }
  app->dirty = true;
  app->reloaded_flash = false;
  snprintf(app->status_msg, sizeof(app->status_msg), "%s = %s", app->picker_title, app->picker_target);
}

static void open_color_picker(WaylandGui *app, const GuiWidget *wg) {
  if (!wg || !wg->sptr) return;
  app->picker_open = true;
  app->picker_target = wg->sptr;
  app->picker_cap = wg->scap;
  app->picker_allow_empty = wg->swatch_allow_empty;
  app->picker_is_palette = wg->is_palette_hex;
  app->picker_drag_mode = 0;
  mwm_cfg_safe_copy(app->picker_title, sizeof(app->picker_title), wg->label);

  Rgb init_c = wg->swatch_fallback;
  if (wg->sptr[0]) mwm_cfg_parse_hex_rgb(wg->sptr, &init_c);
  rgb_to_hsv(init_c, &app->picker_h, &app->picker_s, &app->picker_v);
  app->need_redraw = true;
}

static void picker_handle_drag(WaylandGui *app, double px, double py) {
  int w = app->win_w > 0 ? app->win_w : 1040;
  int h = app->win_h > 0 ? app->win_h : 720;
  int mw = 436, mh = 342;
  int mx = (w - mw) / 2;
  int my = (h - mh) / 2;
  int wx = mx + 20, wy = my + 52, wsz = 184;
  int vy = wy, vh = wsz;

  if (app->picker_drag_mode == 1) {
    double cx = wx + wsz * 0.5, cy = wy + wsz * 0.5, rad = wsz * 0.5 - 2.0;
    double dx = px - cx, dy = py - cy;
    double dist = hypot(dx, dy);
    double sat = mwm_cfg_clamp_d(dist / rad, 0.0, 1.0);
    double hue = atan2(dy, dx) * (180.0 / M_PI);
    if (hue < 0.0) hue += 360.0;
    app->picker_h = hue;
    app->picker_s = sat;
    if (app->picker_v < 0.05) app->picker_v = 0.85;
    picker_commit_hsv(app);
    app->need_redraw = true;
  } else if (app->picker_drag_mode == 2) {
    double r = mwm_cfg_clamp_d((py - (double)vy) / (double)vh, 0.0, 1.0);
    app->picker_v = 1.0 - r;
    picker_commit_hsv(app);
    app->need_redraw = true;
  }
}

static void apply_wallpaper_live(WaylandGui *app) {
  char cmd[700];
  bool path_ipc_ok = true;
  if (app->state->wallpaper_path[0]) {
    /* Paths with controls (incl. CR/LF) or '"' cannot be represented in
     * the quoted IPC form: skip the live send (Save & Reload still
     * applies the saved config) instead of corrupting the request. */
    path_ipc_ok = mwm_cfg_wallpaper_path_ipc_safe(app->state->wallpaper_path);
    if (path_ipc_ok) {
      /* match compositor order: set_wallpaper "<path>" <mode> */
      snprintf(cmd, sizeof(cmd), "set_wallpaper \"%s\" %s",
               app->state->wallpaper_path,
               modernwm_wallpaper_mode_str(
                   modernwm_parse_wallpaper_mode(app->state->wallpaper_mode)));
    } else {
      cmd[0] = '\0';
    }
  } else {
    /* clearing: set_wallpaper none solid */
    snprintf(cmd, sizeof(cmd), "set_wallpaper none solid");
  }
  bool live = path_ipc_ok && mwm_cfg_send_ipc_command(cmd);
  if (app->state->wallpaper_color[0]) {
    char ccmd[64];
    snprintf(ccmd, sizeof(ccmd), "set_wallpaper_color %s", app->state->wallpaper_color);
    mwm_cfg_send_ipc_command(ccmd);
  }
  if (live) {
    snprintf(app->status_msg, sizeof(app->status_msg), "Applied wallpaper live via IPC");
  } else if (!path_ipc_ok) {
    snprintf(app->status_msg, sizeof(app->status_msg),
             "Wallpaper path cannot be sent over IPC — press Save & Reload [S]");
  } else {
    snprintf(app->status_msg, sizeof(app->status_msg), "Wallpaper selected — press Save & Reload [S]");
  }
}

/* ---------- Pointer Events ---------- */

static void refresh_hover_state(WaylandGui *app) {
  GuiGeom g;
  compute_geom(app, &g);

  int mx = (int)lround(app->ptr_x);
  int my = (int)lround(app->ptr_y);

  int old_tab = app->hover_tab;
  int old_wid = app->hover_widget_id;
  bool old_save = app->hover_save;

  app->hover_save = (mx >= g.save_x && mx < g.save_x + g.save_w &&
                     my >= g.save_y && my < g.save_y + g.save_h);

  app->hover_tab = -1;
  if (mx >= 8 && mx < g.side_w - 8 &&
      my >= g.side_tabs_y && my < g.side_tabs_y + g.side_tabs_h) {
    int rel = my - g.side_tabs_y + app->side_scroll;
    int step = g.side_tab_h + g.side_tab_gap;
    int ti = rel / step;
    if (ti >= 0 && ti < TAB_COUNT && (rel % step) < g.side_tab_h) {
      app->hover_tab = ti;
    }
  }

  app->hover_widget_id = -1;
  CursorShape desired_cur = CUR_ARROW;
  if (app->hover_save || app->hover_tab >= 0) desired_cur = CUR_HAND;

  if (mx >= g.right_x && mx < g.sb_x &&
      my >= g.body_y && my < g.body_y + g.body_h) {
    int vx = mx - g.right_x;
    int vy = my - g.body_y + app->scroll_y;
    for (int i = app->wcount - 1; i >= 0; i--) {
      const GuiWidget *wg = &app->widgets[i];
      if (!wg->focusable) continue;
      if (vx >= wg->x && vx < wg->x + wg->w && vy >= wg->y && vy < wg->y + wg->h) {
        app->hover_widget_id = wg->id;
        if (wg->kind == GW_INPUT_BOX || wg->kind == GW_OPTNUM_BOX) desired_cur = CUR_IBEAM;
        else desired_cur = CUR_HAND;
        break;
      }
    }
  }

  update_pointer_cursor(app, desired_cur);
  if (old_tab != app->hover_tab || old_wid != app->hover_widget_id || old_save != app->hover_save) {
    app->need_redraw = true;
  }
}

static void ptr_enter(void *data, struct wl_pointer *pointer, uint32_t serial,
                      struct wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy) {
  (void)pointer;
  (void)surface;
  WaylandGui *app = (WaylandGui *)data;
  app->pointer_inside = true;
  app->pointer_enter_serial = serial;
  app->current_cursor = CUR_ARROW;
  app->ptr_x = wl_fixed_to_double(sx);
  app->ptr_y = wl_fixed_to_double(sy);
  update_pointer_cursor(app, CUR_ARROW);
  refresh_hover_state(app);
}

static void ptr_leave(void *data, struct wl_pointer *pointer, uint32_t serial,
                      struct wl_surface *surface) {
  (void)pointer;
  (void)serial;
  (void)surface;
  WaylandGui *app = (WaylandGui *)data;
  app->pointer_inside = false;
  app->hover_tab = -1;
  app->hover_widget_id = -1;
  app->hover_save = false;
  app->need_redraw = true;
}

static void ptr_motion(void *data, struct wl_pointer *pointer, uint32_t time,
                       wl_fixed_t sx, wl_fixed_t sy) {
  (void)pointer;
  (void)time;
  WaylandGui *app = (WaylandGui *)data;
  app->ptr_x = wl_fixed_to_double(sx);
  app->ptr_y = wl_fixed_to_double(sy);

  if (app->picker_open) {
    if (app->picker_drag_mode != 0) {
      picker_handle_drag(app, app->ptr_x, app->ptr_y);
    }
    return;
  }

  GuiGeom g;
  compute_geom(app, &g);

  if (app->drag_scrollbar) {
    int max_sc = app->canvas_h - g.body_h;
    if (max_sc > 0 && g.sb_h > 24) {
      double thumb_h = ((double)g.body_h / (double)app->canvas_h) * (double)g.sb_h;
      if (thumb_h < 24.0) thumb_h = 24.0;
      double span = (double)g.sb_h - thumb_h;
      if (span > 1.0) {
        double r = (app->ptr_y - (double)g.sb_y - (double)app->drag_sb_offset) / span;
        app->scroll_y = (int)lround(mwm_cfg_clamp_d(r, 0.0, 1.0) * (double)max_sc);
        app->need_redraw = true;
      }
    }
    return;
  }

  if (app->drag_slider_idx >= 0 && app->drag_slider_idx < app->wcount) {
    GuiWidget *sw = &app->widgets[app->drag_slider_idx];
    double track_x = (double)(g.right_x + sw->x + 12);
    double track_w = (double)(sw->w - 24);
    if (track_w > 4.0) {
      double r = (app->ptr_x - track_x) / track_w;
      set_slider_ratio(app, sw, r);
      app->need_redraw = true;
    }
    return;
  }

  refresh_hover_state(app);
}

static void ptr_button(void *data, struct wl_pointer *pointer, uint32_t serial,
                       uint32_t time, uint32_t button, uint32_t state) {
  (void)pointer;
  (void)serial;
  (void)time;
  WaylandGui *app = (WaylandGui *)data;

  if (button == BTN_LEFT && state == WL_POINTER_BUTTON_STATE_RELEASED) {
    app->btn_left_down = false;
    app->drag_slider_idx = -1;
    app->drag_scrollbar = false;
    app->picker_drag_mode = 0;
    return;
  }
  if (state != WL_POINTER_BUTTON_STATE_PRESSED) return;
  if (button != BTN_LEFT && button != BTN_RIGHT) return;
  if (button == BTN_LEFT) app->btn_left_down = true;

  int mx = (int)lround(app->ptr_x);
  int my = (int)lround(app->ptr_y);

  if (app->picker_open) {
    int w = app->win_w > 0 ? app->win_w : 1040;
    int h = app->win_h > 0 ? app->win_h : 720;
    int mw = 436, mh = 342;
    int bx = (w - mw) / 2;
    int by = (h - mh) / 2;
    int wx = bx + 20, wy = by + 52, wsz = 184;
    int vx = wx + wsz + 16, vy = wy, vw = 24, vh = wsz;
    int rx = vx + vw + 18, rw = bx + mw - rx - 18;

    /* Outside modal or Close [X] or Done button */
    if (mx < bx || mx >= bx + mw || my < by || my >= by + mh ||
        (mx >= bx + mw - 36 && mx <= bx + mw - 8 && my >= by + 4 && my <= by + 34) ||
        (mx >= rx && mx < rx + rw && my >= wy + 150 && my < wy + 184)) {
      app->picker_open = false;
      app->picker_drag_mode = 0;
      app->need_redraw = true;
      return;
    }

    /* Reset to Auto button */
    if (app->picker_allow_empty && mx >= rx && mx < rx + rw && my >= wy + 114 && my < wy + 144) {
      if (app->picker_target && app->picker_cap > 0) app->picker_target[0] = '\0';
      app->dirty = true;
      app->reloaded_flash = false;
      app->picker_open = false;
      snprintf(app->status_msg, sizeof(app->status_msg), "%s = Auto (inherit)", app->picker_title);
      app->need_redraw = true;
      return;
    }

    /* Chromatic wheel click/drag */
    double cx = wx + wsz * 0.5, cy = wy + wsz * 0.5, rad = wsz * 0.5;
    if (hypot(app->ptr_x - cx, app->ptr_y - cy) <= rad + 4.0) {
      app->picker_drag_mode = 1;
      picker_handle_drag(app, app->ptr_x, app->ptr_y);
      return;
    }

    /* Brightness bar click/drag */
    if (mx >= vx - 4 && mx <= vx + vw + 4 && my >= vy - 4 && my <= vy + vh + 4) {
      app->picker_drag_mode = 2;
      picker_handle_drag(app, app->ptr_x, app->ptr_y);
      return;
    }

    /* Quick swatches */
    static const Rgb quick_sw[12] = {
      {229, 154, 36}, {56, 189, 248}, {34, 211, 238}, {52, 211, 153},
      {167, 139, 250}, {244, 114, 182}, {251, 113, 133}, {250, 204, 21},
      {248, 250, 252}, {148, 163, 184}, {44, 50, 62}, {28, 32, 39},
    };
    int sw_step = (mw - 40) / 12;
    if (my >= by + 272 && my <= by + 304 && mx >= bx + 20 && mx < bx + 20 + sw_step * 12) {
      int k = (mx - (bx + 20)) / sw_step;
      if (k >= 0 && k < 12) {
        rgb_to_hsv(quick_sw[k], &app->picker_h, &app->picker_s, &app->picker_v);
        picker_commit_hsv(app);
        app->need_redraw = true;
      }
    }
    return;
  }

  GuiGeom g;
  compute_geom(app, &g);

  if (button == BTN_LEFT && mx >= g.save_x && mx < g.save_x + g.save_w &&
      my >= g.save_y && my < g.save_y + g.save_h) {
    trigger_save_reload(app);
    return;
  }

  GuiWidget *cur_foc = get_focused_widget(app);
  int vx = mx - g.right_x;
  int vy = my - g.body_y + app->scroll_y;
  GuiWidget *hit = NULL;
  if (mx >= g.right_x && mx < g.sb_x && my >= g.body_y && my < g.body_y + g.body_h) {
    for (int i = app->wcount - 1; i >= 0; i--) {
      if (!app->widgets[i].focusable) continue;
      GuiWidget *wg = &app->widgets[i];
      if (vx >= wg->x && vx < wg->x + wg->w && vy >= wg->y && vy < wg->y + wg->h) {
        hit = wg;
        break;
      }
    }
  }
  if (app->editing_str && hit != cur_foc) {
    commit_inline_edit(app);
    app->need_redraw = true;
  }

  int max_sc = app->canvas_h - g.body_h;
  if (button == BTN_LEFT && max_sc > 0 && mx >= g.sb_x && mx < g.sb_x + g.sb_w &&
      my >= g.sb_y && my < g.sb_y + g.sb_h) {
    double thumb_h = ((double)g.body_h / (double)app->canvas_h) * (double)g.sb_h;
    if (thumb_h < 24.0) thumb_h = 24.0;
    double thumb_y = (double)g.sb_y + ((double)app->scroll_y / (double)max_sc) * ((double)g.sb_h - thumb_h);
    app->drag_scrollbar = true;
    if (my >= (int)thumb_y && my <= (int)(thumb_y + thumb_h)) {
      app->drag_sb_offset = my - (int)thumb_y;
    } else {
      app->drag_sb_offset = (int)(thumb_h * 0.5);
      double span = (double)g.sb_h - thumb_h;
      if (span > 1.0) {
        double r = (app->ptr_y - (double)g.sb_y - (double)app->drag_sb_offset) / span;
        app->scroll_y = (int)lround(mwm_cfg_clamp_d(r, 0.0, 1.0) * (double)max_sc);
      }
    }
    app->need_redraw = true;
    return;
  }

  if (button == BTN_LEFT && mx >= 8 && mx < g.side_w - 8 &&
      my >= g.side_tabs_y && my < g.side_tabs_y + g.side_tabs_h) {
    int rel = my - g.side_tabs_y + app->side_scroll;
    int step = g.side_tab_h + g.side_tab_gap;
    int ti = rel / step;
    if (ti >= 0 && ti < TAB_COUNT && (rel % step) < g.side_tab_h && ti != app->tab_idx) {
      app->tab_idx = ti;
      app->focus_idx = 0;
      app->kbd_focus_visible = false;
      app->scroll_y = 0;
      app->hover_widget_id = -1;
      snprintf(app->status_msg, sizeof(app->status_msg), "Section: [%s]", TABS[app->tab_idx]);
      app->need_redraw = true;
    }
    return;
  }

  if (hit) {
    app->kbd_focus_visible = false;
    int fi = 0;
    for (int i = 0; i < app->wcount; i++) {
      if (app->widgets[i].focusable) {
        if (app->widgets[i].id == hit->id) {
          app->focus_idx = fi;
          break;
        }
        fi++;
      }
    }

    if (hit->kind == GW_PALETTE_CARD && hit->palette_idx >= 0) {
      if (hit->palette_idx >= PALETTE_COUNT) {
        mwm_cfg_safe_copy(app->state->palette_preset, sizeof(app->state->palette_preset), "custom");
        snprintf(app->status_msg, sizeof(app->status_msg), "Palette: Custom");
      } else {
        mwm_cfg_safe_copy(app->state->palette_preset, sizeof(app->state->palette_preset),
                      PALETTES[hit->palette_idx].id);
        mwm_cfg_sync_palette_hex_from_preset(app->state, PALETTES[hit->palette_idx].id);
        snprintf(app->status_msg, sizeof(app->status_msg), "Palette: %s", PALETTES[hit->palette_idx].name);
      }
      app->dirty = true;
      app->reloaded_flash = false;
    } else if (hit->kind == GW_TOGGLE_CARD && hit->bptr) {
      *hit->bptr = !(*hit->bptr);
      app->dirty = true;
      app->reloaded_flash = false;
      snprintf(app->status_msg, sizeof(app->status_msg), "%s = %s",
               hit->label, *hit->bptr ? "true" : "false");
    } else if (hit->kind == GW_SEGMENT_BTN) {
      if (hit->sptr && hit->seg_val) {
        mwm_cfg_safe_copy(hit->sptr, hit->scap, hit->seg_val);
        /* unify with keyboard; only enable tiling for non-"float" layouts */
        if (strcmp(TABS[app->tab_idx], "tiling") == 0 && hit->sptr == app->state->tiling_layout) {
          app->state->tiling_enabled = (strcmp(hit->seg_val, "float") != 0);
        }
        snprintf(app->status_msg, sizeof(app->status_msg), "Selected %s", hit->seg_val);
      } else if (hit->iptr) {
        *hit->iptr = hit->int_choice;
        snprintf(app->status_msg, sizeof(app->status_msg), "Selected %s (%d)", hit->label, hit->int_choice);
      }
      app->dirty = true;
      app->reloaded_flash = false;
    } else if (hit->kind == GW_SLIDER_CARD) {
      app->drag_slider_idx = hit->id;
      double track_x = (double)(g.right_x + hit->x + 12);
      double track_w = (double)(hit->w - 24);
      if (track_w > 4.0) {
        double r = (app->ptr_x - track_x) / track_w;
        set_slider_ratio(app, hit, r);
      }
    } else if (hit->kind == GW_TRISTATE_BTN && hit->tptr) {
      int dir = (button == BTN_RIGHT) ? -1 : 1;
      *hit->tptr = (TriState)(((int)(*hit->tptr) + dir + 3) % 3);
      app->dirty = true;
      app->reloaded_flash = false;
      snprintf(app->status_msg, sizeof(app->status_msg), "%s = %s",
               hit->label, mwm_cfg_tristate_str(*hit->tptr));
    } else if (hit->kind == GW_INPUT_BOX) {
      if (!app->editing_str) {
        start_inline_edit(app, hit);
      }
    } else if (hit->kind == GW_OPTNUM_BOX) {
      if (button == BTN_RIGHT && hit->has_ptr) {
        *hit->has_ptr = false;
        app->dirty = true;
        app->reloaded_flash = false;
        snprintf(app->status_msg, sizeof(app->status_msg), "%s = inherit", hit->label);
      } else if (!app->editing_str) {
        start_inline_edit(app, hit);
      }
    } else if (hit->kind == GW_ACCENT_BTN && hit->is_add_rule) {
      if (app->state->rule_count < MAX_RULES) {
        mwm_cfg_rule_init_empty(&app->state->rules[app->state->rule_count++]);
        app->dirty = true;
        app->reloaded_flash = false;
        app->scroll_to_bottom_pending = 1;
        snprintf(app->status_msg, sizeof(app->status_msg),
                 "Added Rule #%d — click match box to target an app", app->state->rule_count);
      } else {
        snprintf(app->status_msg, sizeof(app->status_msg),
                 "Maximum rule limit (%d) reached", MAX_RULES);
      }
    } else if (hit->kind == GW_DANGER_ICON_BTN && hit->is_del_rule) {
      int ri = hit->rule_idx;
      if (ri >= 0 && ri < app->state->rule_count) {
        for (int j = ri; j + 1 < app->state->rule_count; j++) {
          app->state->rules[j] = app->state->rules[j + 1];
        }
        app->state->rule_count--;
        app->dirty = true;
        app->reloaded_flash = false;
        snprintf(app->status_msg, sizeof(app->status_msg), "Removed Window Rule #%d", ri + 1);
      }
    } else if (hit->kind == GW_ACCENT_BTN && hit->is_add_keybind) {
      if (app->state->custom_keybind_count < MAX_CUSTOM_KEYBINDS) {
        mwm_cfg_keybind_init_empty(&app->state->custom_keybinds[app->state->custom_keybind_count++]);
        app->dirty = true;
        app->reloaded_flash = false;
        app->scroll_to_bottom_pending = 1;
        snprintf(app->status_msg, sizeof(app->status_msg),
                 "Added Keybind #%d — enter key combo and command", app->state->custom_keybind_count);
      } else {
        snprintf(app->status_msg, sizeof(app->status_msg),
                 "Maximum custom keybind limit (%d) reached", MAX_CUSTOM_KEYBINDS);
      }
    } else if (hit->kind == GW_DANGER_ICON_BTN && hit->is_del_keybind) {
      int ki = hit->keybind_idx;
      if (ki >= 0 && ki < app->state->custom_keybind_count) {
        for (int j = ki; j + 1 < app->state->custom_keybind_count; j++) {
          app->state->custom_keybinds[j] = app->state->custom_keybinds[j + 1];
        }
        app->state->custom_keybind_count--;
        app->dirty = true;
        app->reloaded_flash = false;
        snprintf(app->status_msg, sizeof(app->status_msg), "Removed Custom Keybind #%d", ki + 1);
      }
    } else if (hit->kind == GW_COLOR_SWATCH) {
      open_color_picker(app, hit);
    } else if (hit->kind == GW_WALLPAPER_CARD && hit->sptr && hit->seg_val) {
      mwm_cfg_safe_copy(hit->sptr, hit->scap, hit->seg_val);
      app->dirty = true;
      app->reloaded_flash = false;
      apply_wallpaper_live(app);
    } else if (hit->kind == GW_ACTION_BTN) {
      if (hit->action_id == ACT_WP_RESCAN) {
        clear_wp_thumbs(app);
        mwm_cfg_rescan_wallpapers();
        snprintf(app->status_msg, sizeof(app->status_msg),
                 "Rescanned folders: %d wallpapers found", mwm_cfg_scanned_wallpaper_count());
      } else if (hit->action_id == ACT_WP_APPLY) {
        apply_wallpaper_live(app);
      } else if (hit->action_id == ACT_WP_CLEAR) {
        app->state->wallpaper_path[0] = '\0';
        mwm_cfg_safe_copy(app->state->wallpaper_mode, sizeof(app->state->wallpaper_mode), "solid");
        app->dirty = true;
        app->reloaded_flash = false;
        apply_wallpaper_live(app);
      } else if (hit->action_id == ACT_LOCK_NOW) {
        if (mwm_cfg_send_ipc_command("lock_session")) {
          snprintf(app->status_msg, sizeof(app->status_msg), "Triggered ModernWM session lock");
        } else {
          snprintf(app->status_msg, sizeof(app->status_msg), "ModernWM IPC socket not active (start session to test lock)");
        }
      } else if (hit->action_id == ACT_LOCK_WP_CLEAR) {
        app->state->lock_wallpaper_path[0] = '\0';
        app->dirty = true;
        app->reloaded_flash = false;
        snprintf(app->status_msg, sizeof(app->status_msg), "Lock screen wallpaper set to inherit desktop wallpaper");
      }
    }
    app->need_redraw = true;
  }
}

static void ptr_axis(void *data, struct wl_pointer *pointer, uint32_t time,
                     uint32_t axis, wl_fixed_t value) {
  (void)pointer;
  (void)time;
  WaylandGui *app = (WaylandGui *)data;
  if (axis != WL_POINTER_AXIS_VERTICAL_SCROLL) return;
  double dv = wl_fixed_to_double(value);
  int px = (int)lround(dv * 3.0);
  if (px == 0 && dv != 0.0) px = (dv > 0.0) ? 24 : -24;

  GuiGeom g;
  compute_geom(app, &g);
  if (app->ptr_x < (double)g.side_w) {
    app->side_scroll += px;
  } else {
    app->scroll_y += px;
  }
  app->need_redraw = true;
}

static void ptr_frame(void *data, struct wl_pointer *pointer) {
  (void)data; (void)pointer;
}

static void ptr_axis_source(void *data, struct wl_pointer *pointer, uint32_t source) {
  (void)data; (void)pointer; (void)source;
}

static void ptr_axis_stop(void *data, struct wl_pointer *pointer, uint32_t time, uint32_t axis) {
  (void)data; (void)pointer; (void)time; (void)axis;
}

static void ptr_axis_discrete(void *data, struct wl_pointer *pointer, uint32_t axis, int32_t discrete) {
  (void)data; (void)pointer; (void)axis; (void)discrete;
}

static const struct wl_pointer_listener pointer_listener = {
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

/* ---------- Keyboard Events (XKB) ---------- */

static void process_key_press(WaylandGui *app, uint32_t keycode) {
  if (!app->xkb_state) return;
  xkb_keysym_t sym = xkb_state_key_get_one_sym(app->xkb_state, keycode);
  bool ctrl = xkb_state_mod_name_is_active(app->xkb_state, XKB_MOD_NAME_CTRL,
                                           XKB_STATE_MODS_EFFECTIVE) > 0;
  bool shift = xkb_state_mod_name_is_active(app->xkb_state, XKB_MOD_NAME_SHIFT,
                                            XKB_STATE_MODS_EFFECTIVE) > 0;

  if (ctrl && (sym == XKB_KEY_s || sym == XKB_KEY_S)) {
    trigger_save_reload(app);
    return;
  }
  if (ctrl && (sym == XKB_KEY_c || sym == XKB_KEY_C)) {
    app->running = false;
    return;
  }

  GuiWidget *f = get_focused_widget(app);

  if (app->editing_str && f) {
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
      commit_inline_edit(app);
    } else if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) {
      commit_inline_edit(app);
      int fcs[MAX_WIDGETS], fc = 0;
      for (int i = 0; i < app->wcount; i++) {
        if (app->widgets[i].focusable) fcs[fc++] = i;
      }
      if (fc > 0) {
        int dir = (sym == XKB_KEY_ISO_Left_Tab || shift) ? -1 : 1;
        app->focus_idx = (app->focus_idx + dir + fc) % fc;
        GuiGeom gg;
        compute_geom(app, &gg);
        ensure_widget_visible(app, &app->widgets[fcs[app->focus_idx]], gg.body_h);
      }
    } else if (sym == XKB_KEY_Escape) {
      app->editing_str = false;
      snprintf(app->status_msg, sizeof(app->status_msg), "Edit cancelled");
    } else if (sym == XKB_KEY_Left) {
      while (app->edit_cursor > 0) {
        app->edit_cursor--;
        if (((unsigned char)app->edit_buf[app->edit_cursor] & 0xC0u) != 0x80u) break;
      }
    } else if (sym == XKB_KEY_Right) {
      int len = (int)strlen(app->edit_buf);
      if (app->edit_cursor < len) {
        app->edit_cursor++;
        while (app->edit_cursor < len &&
               ((unsigned char)app->edit_buf[app->edit_cursor] & 0xC0u) == 0x80u) {
          app->edit_cursor++;
        }
      }
    } else if (sym == XKB_KEY_Home) {
      app->edit_cursor = 0;
    } else if (sym == XKB_KEY_End) {
      app->edit_cursor = (int)strlen(app->edit_buf);
    } else if (sym == XKB_KEY_BackSpace) {
      if (app->edit_cursor > 0) {
        int prev = app->edit_cursor - 1;
        while (prev > 0 && ((unsigned char)app->edit_buf[prev] & 0xC0u) == 0x80u) prev--;
        size_t len = strlen(app->edit_buf);
        memmove(app->edit_buf + prev, app->edit_buf + app->edit_cursor,
                len - (size_t)app->edit_cursor + 1);
        app->edit_cursor = prev;
      }
    } else if (sym == XKB_KEY_Delete) {
      int len = (int)strlen(app->edit_buf);
      if (app->edit_cursor < len) {
        int nxt = app->edit_cursor + 1;
        while (nxt < len && ((unsigned char)app->edit_buf[nxt] & 0xC0u) == 0x80u) nxt++;
        memmove(app->edit_buf + app->edit_cursor, app->edit_buf + nxt,
                (size_t)(len - nxt + 1));
      }
    } else if (!ctrl) {
      char utf8[32] = "";
      int ulen = xkb_state_key_get_utf8(app->xkb_state, keycode, utf8, sizeof(utf8));
      if (ulen > 0 && ulen < (int)sizeof(utf8) &&
          (unsigned char)utf8[0] >= 0x20 && (unsigned char)utf8[0] != 0x7f) {
        size_t len = strlen(app->edit_buf);
        if (app->edit_cursor < 0) app->edit_cursor = 0;
        if ((size_t)app->edit_cursor > len) app->edit_cursor = (int)len;
        size_t maxc = (f->kind == GW_INPUT_BOX && f->scap > 0) ? f->scap : sizeof(app->edit_buf);
        if (len + (size_t)ulen < maxc && len + (size_t)ulen < sizeof(app->edit_buf)) {
          memmove(app->edit_buf + app->edit_cursor + ulen,
                  app->edit_buf + app->edit_cursor,
                  len - (size_t)app->edit_cursor + 1);
          memcpy(app->edit_buf + app->edit_cursor, utf8, (size_t)ulen);
          app->edit_cursor += ulen;
        }
      }
    }
    app->need_redraw = true;
    return;
  }

  if (app->picker_open) {
    if (sym == XKB_KEY_Escape || sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
      app->picker_open = false;
      app->picker_drag_mode = 0;
      app->need_redraw = true;
    }
    return;
  }

  if (sym == XKB_KEY_q || sym == XKB_KEY_Q || sym == XKB_KEY_Escape) {
    app->running = false;
    return;
  }
  if (sym == XKB_KEY_s || sym == XKB_KEY_S) {
    trigger_save_reload(app);
    return;
  }
  if ((sym == XKB_KEY_a || sym == XKB_KEY_A) && strcmp(TABS[app->tab_idx], "decoration") == 0) {
    if (app->state->rule_count < MAX_RULES) {
      mwm_cfg_rule_init_empty(&app->state->rules[app->state->rule_count++]);
      app->dirty = true;
      app->reloaded_flash = false;
      app->scroll_to_bottom_pending = 1;
      snprintf(app->status_msg, sizeof(app->status_msg), "Added Rule #%d", app->state->rule_count);
      app->need_redraw = true;
    }
    return;
  }
  if ((sym == XKB_KEY_a || sym == XKB_KEY_A) && strcmp(TABS[app->tab_idx], "keybinds") == 0) {
    if (app->state->custom_keybind_count < MAX_CUSTOM_KEYBINDS) {
      mwm_cfg_keybind_init_empty(&app->state->custom_keybinds[app->state->custom_keybind_count++]);
      app->dirty = true;
      app->reloaded_flash = false;
      app->scroll_to_bottom_pending = 1;
      snprintf(app->status_msg, sizeof(app->status_msg), "Added Keybind #%d", app->state->custom_keybind_count);
      app->need_redraw = true;
    }
    return;
  }

  GuiGeom g;
  compute_geom(app, &g);

  if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab) {
    int dir = (sym == XKB_KEY_ISO_Left_Tab || shift) ? -1 : 1;
    app->tab_idx = (app->tab_idx + dir + TAB_COUNT) % TAB_COUNT;
    app->focus_idx = 0;
    app->kbd_focus_visible = false;
    app->scroll_y = 0;
    snprintf(app->status_msg, sizeof(app->status_msg), "Section: [%s]", TABS[app->tab_idx]);
    app->need_redraw = true;
    return;
  }

  int focusables[MAX_WIDGETS];
  int fcount = 0;
  for (int i = 0; i < app->wcount; i++) {
    if (app->widgets[i].focusable) focusables[fcount++] = i;
  }

  if (sym == XKB_KEY_Up || sym == XKB_KEY_Down) {
    if (fcount > 0) {
      app->kbd_focus_visible = true;
      app->focus_idx = (app->focus_idx + (sym == XKB_KEY_Down ? 1 : -1) + fcount) % fcount;
      ensure_widget_visible(app, &app->widgets[focusables[app->focus_idx]], g.body_h);
      app->need_redraw = true;
    }
  } else if (sym == XKB_KEY_Page_Up) {
    app->scroll_y -= g.body_h / 2;
    if (app->scroll_y < 0) app->scroll_y = 0;
    app->need_redraw = true;
  } else if (sym == XKB_KEY_Page_Down) {
    app->scroll_y += g.body_h / 2;
    app->need_redraw = true;
  } else if (sym == XKB_KEY_Home) {
    app->scroll_y = 0;
    app->focus_idx = 0;
    app->kbd_focus_visible = true;
    app->need_redraw = true;
  } else if (sym == XKB_KEY_End) {
    app->scroll_y = app->canvas_h;
    app->focus_idx = fcount > 0 ? fcount - 1 : 0;
    app->need_redraw = true;
  } else if (sym == XKB_KEY_Left || sym == XKB_KEY_Right) {
    if (f && (f->kind == GW_SLIDER_CARD || f->kind == GW_OPTNUM_BOX)) {
      step_numeric_widget(app, f, sym == XKB_KEY_Right ? 1 : -1);
      app->need_redraw = true;
    } else if (f && f->kind == GW_TRISTATE_BTN && f->tptr) {
      int dir = (sym == XKB_KEY_Right) ? 1 : -1;
      *f->tptr = (TriState)(((int)(*f->tptr) + dir + 3) % 3);
      app->dirty = true;
      app->reloaded_flash = false;
      app->need_redraw = true;
    }
  } else if (f && (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || sym == XKB_KEY_space)) {
    if (f->kind == GW_PALETTE_CARD && f->palette_idx >= 0) {
      if (f->palette_idx >= PALETTE_COUNT) {
        mwm_cfg_safe_copy(app->state->palette_preset, sizeof(app->state->palette_preset), "custom");
        snprintf(app->status_msg, sizeof(app->status_msg), "Palette: Custom");
      } else {
        mwm_cfg_safe_copy(app->state->palette_preset, sizeof(app->state->palette_preset),
                      PALETTES[f->palette_idx].id);
        mwm_cfg_sync_palette_hex_from_preset(app->state, PALETTES[f->palette_idx].id);
        snprintf(app->status_msg, sizeof(app->status_msg), "Palette: %s", PALETTES[f->palette_idx].name);
      }
      app->dirty = true;
      app->reloaded_flash = false;
    } else if (f->kind == GW_TOGGLE_CARD && f->bptr) {
      *f->bptr = !(*f->bptr);
      app->dirty = true;
      app->reloaded_flash = false;
    } else if (f->kind == GW_SEGMENT_BTN) {
      if (f->sptr && f->seg_val) {
        mwm_cfg_safe_copy(f->sptr, f->scap, f->seg_val);
        if (strcmp(TABS[app->tab_idx], "tiling") == 0 && f->sptr == app->state->tiling_layout) {
          app->state->tiling_enabled = (strcmp(f->seg_val, "float") != 0);
        }
      } else if (f->iptr) *f->iptr = f->int_choice;
      app->dirty = true;
      app->reloaded_flash = false;
    } else if (f->kind == GW_TRISTATE_BTN && f->tptr) {
      *f->tptr = (TriState)(((int)(*f->tptr) + 1) % 3);
      app->dirty = true;
      app->reloaded_flash = false;
    } else if (f->kind == GW_INPUT_BOX || f->kind == GW_OPTNUM_BOX) {
      start_inline_edit(app, f);
    } else if (f->kind == GW_ACCENT_BTN && f->is_add_rule) {
      if (app->state->rule_count < MAX_RULES) {
        mwm_cfg_rule_init_empty(&app->state->rules[app->state->rule_count++]);
        app->dirty = true;
        app->reloaded_flash = false;
        app->scroll_to_bottom_pending = 1;
      }
    } else if (f->kind == GW_DANGER_ICON_BTN && f->is_del_rule) {
      int ri = f->rule_idx;
      if (ri >= 0 && ri < app->state->rule_count) {
        for (int j = ri; j + 1 < app->state->rule_count; j++) {
          app->state->rules[j] = app->state->rules[j + 1];
        }
        app->state->rule_count--;
        app->dirty = true;
        app->reloaded_flash = false;
      }
    } else if (f->kind == GW_ACCENT_BTN && f->is_add_keybind) {
      if (app->state->custom_keybind_count < MAX_CUSTOM_KEYBINDS) {
        mwm_cfg_keybind_init_empty(&app->state->custom_keybinds[app->state->custom_keybind_count++]);
        app->dirty = true;
        app->reloaded_flash = false;
        app->scroll_to_bottom_pending = 1;
      }
    } else if (f->kind == GW_DANGER_ICON_BTN && f->is_del_keybind) {
      int ki = f->keybind_idx;
      if (ki >= 0 && ki < app->state->custom_keybind_count) {
        for (int j = ki; j + 1 < app->state->custom_keybind_count; j++) {
          app->state->custom_keybinds[j] = app->state->custom_keybinds[j + 1];
        }
        app->state->custom_keybind_count--;
        app->dirty = true;
        app->reloaded_flash = false;
      }
    } else if (f->kind == GW_SLIDER_CARD) {
      step_numeric_widget(app, f, 1);
    } else if (f->kind == GW_COLOR_SWATCH) {
      open_color_picker(app, f);
    } else if (f->kind == GW_WALLPAPER_CARD && f->sptr && f->seg_val) {
      mwm_cfg_safe_copy(f->sptr, f->scap, f->seg_val);
      app->dirty = true;
      app->reloaded_flash = false;
      apply_wallpaper_live(app);
    } else if (f->kind == GW_ACTION_BTN) {
      if (f->action_id == ACT_WP_RESCAN) {
        clear_wp_thumbs(app);
        mwm_cfg_rescan_wallpapers();
        snprintf(app->status_msg, sizeof(app->status_msg),
                 "Rescanned folders: %d wallpapers found", mwm_cfg_scanned_wallpaper_count());
      } else if (f->action_id == ACT_WP_APPLY) {
        apply_wallpaper_live(app);
      } else if (f->action_id == ACT_WP_CLEAR) {
        app->state->wallpaper_path[0] = '\0';
        mwm_cfg_safe_copy(app->state->wallpaper_mode, sizeof(app->state->wallpaper_mode), "solid");
        app->dirty = true;
        app->reloaded_flash = false;
        apply_wallpaper_live(app);
      } else if (f->action_id == ACT_LOCK_NOW) {
        if (mwm_cfg_send_ipc_command("lock_session")) {
          snprintf(app->status_msg, sizeof(app->status_msg), "Triggered ModernWM session lock");
        } else {
          snprintf(app->status_msg, sizeof(app->status_msg), "ModernWM IPC socket not active (start session to test lock)");
        }
      } else if (f->action_id == ACT_LOCK_WP_CLEAR) {
        app->state->lock_wallpaper_path[0] = '\0';
        app->dirty = true;
        app->reloaded_flash = false;
        snprintf(app->status_msg, sizeof(app->status_msg), "Lock screen wallpaper set to inherit desktop wallpaper");
      }
    }
    app->need_redraw = true;
  }
}

static void kbd_keymap(void *data, struct wl_keyboard *keyboard, uint32_t format,
                       int32_t fd, uint32_t size) {
  (void)keyboard;
  WaylandGui *app = (WaylandGui *)data;
  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
    close(fd);
    return;
  }
  if (size == 0) { close(fd); return; }     /* reject empty keymap */
  char *map_str = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (map_str == MAP_FAILED) return;

  /* xkb_keymap_new_from_buffer with explicit length size-1 (strip trailing NUL) */
  struct xkb_keymap *km = xkb_keymap_new_from_buffer(
      app->xkb_ctx, map_str, size - 1, XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
  munmap(map_str, size);
  if (!km) return;

  struct xkb_state *st = xkb_state_new(km);
  if (!st) {
    xkb_keymap_unref(km);
    return;
  }
  if (app->xkb_state) xkb_state_unref(app->xkb_state);
  if (app->xkb_keymap) xkb_keymap_unref(app->xkb_keymap);
  app->xkb_keymap = km;
  app->xkb_state = st;
}

static void kbd_enter(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                      struct wl_surface *surface, struct wl_array *keys) {
  (void)data; (void)keyboard; (void)serial; (void)surface; (void)keys;
}

static void kbd_leave(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                      struct wl_surface *surface) {
  (void)keyboard; (void)serial; (void)surface;
  WaylandGui *app = (WaylandGui *)data;
  app->repeat_key = 0;
}

static void kbd_key(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                    uint32_t time, uint32_t key, uint32_t state) {
  (void)keyboard; (void)serial; (void)time;
  WaylandGui *app = (WaylandGui *)data;
  uint32_t kc = key + 8;
  if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
    process_key_press(app, kc);
    if (app->xkb_keymap && xkb_keymap_key_repeats(app->xkb_keymap, kc) && app->repeat_rate > 0) {
      app->repeat_key = kc;
      app->next_repeat_ms = now_ms() + app->repeat_delay;
    }
  } else if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
    if (app->repeat_key == kc) app->repeat_key = 0;
  }
}

static void kbd_modifiers(void *data, struct wl_keyboard *keyboard, uint32_t serial,
                          uint32_t mods_depressed, uint32_t mods_latched,
                          uint32_t mods_locked, uint32_t group) {
  (void)keyboard; (void)serial;
  WaylandGui *app = (WaylandGui *)data;
  if (app->xkb_state) {
    xkb_state_update_mask(app->xkb_state, mods_depressed, mods_latched,
                          mods_locked, 0, 0, group);
  }
}

static void kbd_repeat_info(void *data, struct wl_keyboard *keyboard,
                            int32_t rate, int32_t delay) {
  (void)keyboard;
  WaylandGui *app = (WaylandGui *)data;
  app->repeat_rate = rate > 0 ? rate : 0;
  app->repeat_delay = delay > 0 ? delay : 350;
}

static const struct wl_keyboard_listener keyboard_listener = {
  .keymap = kbd_keymap,
  .enter = kbd_enter,
  .leave = kbd_leave,
  .key = kbd_key,
  .modifiers = kbd_modifiers,
  .repeat_info = kbd_repeat_info,
};

/* ---------- Wayland Registry, Seat, Output, XDG Shell Listeners ---------- */

static void seat_capabilities(void *data, struct wl_seat *seat, uint32_t caps) {
  WaylandGui *app = (WaylandGui *)data;
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !app->pointer) {
    app->pointer = wl_seat_get_pointer(seat);   /* NULL check */
    if (app->pointer) wl_pointer_add_listener(app->pointer, &pointer_listener, app);
  } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && app->pointer) {
    wl_pointer_destroy(app->pointer);
    app->pointer = NULL;
  }

  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !app->keyboard) {
    app->keyboard = wl_seat_get_keyboard(seat); /* NULL check */
    if (app->keyboard) wl_keyboard_add_listener(app->keyboard, &keyboard_listener, app);
  } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && app->keyboard) {
    wl_keyboard_destroy(app->keyboard);
    app->keyboard = NULL;
  }
}

static void seat_name(void *data, struct wl_seat *seat, const char *name) {
  (void)data; (void)seat; (void)name;
}

static const struct wl_seat_listener seat_listener = {
  .capabilities = seat_capabilities,
  .name = seat_name,
};

static void output_geometry(void *data, struct wl_output *output, int32_t x, int32_t y,
                            int32_t pw, int32_t ph, int32_t subpixel,
                            const char *make, const char *model, int32_t transform) {
  (void)data; (void)output; (void)x; (void)y; (void)pw; (void)ph;
  (void)subpixel; (void)make; (void)model; (void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t w, int32_t h, int32_t refresh) {
  (void)data; (void)output; (void)flags; (void)w; (void)h; (void)refresh;
}

static void output_done(void *data, struct wl_output *output) {
  (void)data; (void)output;
}

static void recompute_output_scale(WaylandGui *app);
static WOutput *find_output(WaylandGui *app, struct wl_output *o);

static void output_scale(void *data, struct wl_output *output, int32_t factor) {
  WaylandGui *app = (WaylandGui *)data;
  int sc = mwm_cfg_clamp_i(factor, 1, 4);
  WOutput *wo = find_output(app, output);
  if (wo) wo->scale = sc;
  recompute_output_scale(app);   /* derive output_scale from surface's active outputs */
}

static const struct wl_output_listener output_listener = {
  .geometry = output_geometry,
  .mode = output_mode,
  .done = output_done,
  .scale = output_scale,
};

static void wm_base_ping(void *data, struct xdg_wm_base *wm_base, uint32_t serial) {
  (void)data;
  xdg_wm_base_pong(wm_base, serial);
}

static const struct xdg_wm_base_listener wm_base_listener = {
  .ping = wm_base_ping,
};

static void xdg_surface_configure_cb(void *data, struct xdg_surface *xdg_surface, uint32_t serial) {
  WaylandGui *app = (WaylandGui *)data;
  xdg_surface_ack_configure(xdg_surface, serial);
  int nw = app->pending_w > 0 ? app->pending_w : (app->win_w > 0 ? app->win_w : 1040);
  int nh = app->pending_h > 0 ? app->pending_h : (app->win_h > 0 ? app->win_h : 720);
  if (nw < 360) nw = 360;
  if (nh < 260) nh = 260;
  if (!app->configured || nw != app->win_w || nh != app->win_h) {
    app->win_w = nw;
    app->win_h = nh;
    app->configured = true;
    app->need_redraw = true;
  }
}

static const struct xdg_surface_listener xdg_surface_listener = {
  .configure = xdg_surface_configure_cb,
};

static void xdg_toplevel_configure_cb(void *data, struct xdg_toplevel *toplevel,
                                      int32_t width, int32_t height, struct wl_array *states) {
  (void)toplevel; (void)states;
  WaylandGui *app = (WaylandGui *)data;
  if (width > 0) app->pending_w = width;
  if (height > 0) app->pending_h = height;
}

static void xdg_toplevel_close_cb(void *data, struct xdg_toplevel *toplevel) {
  (void)toplevel;
  WaylandGui *app = (WaylandGui *)data;
  app->running = false;
}

static const struct xdg_toplevel_listener xdg_toplevel_listener = {
  .configure = xdg_toplevel_configure_cb,
  .close = xdg_toplevel_close_cb,
};

/* recompute output_scale = max scale over outputs entered by app->surface */
static void recompute_output_scale(WaylandGui *app) {
  int sc = 1;
  for (int i = 0; i < app->surf_output_count; i++) {
    for (int j = 0; j < app->output_count; j++) {
      if (app->outputs[j].out == app->surf_outputs[i]) {
        if (app->outputs[j].scale > sc) sc = app->outputs[j].scale;
      }
    }
  }
  /* if surface has no active outputs, fall back to max over all outputs */
  if (app->surf_output_count == 0) {
    for (int j = 0; j < app->output_count; j++)
      if (app->outputs[j].scale > sc) sc = app->outputs[j].scale;
  }
  sc = mwm_cfg_clamp_i(sc, 1, 4);
  if (sc != app->output_scale) { app->output_scale = sc; app->need_redraw = true; }
}

static WOutput *find_output(WaylandGui *app, struct wl_output *o) {
  for (int i = 0; i < app->output_count; i++) if (app->outputs[i].out == o) return &app->outputs[i];
  return NULL;
}

static void surf_enter(void *data, struct wl_surface *surf, struct wl_output *output) {
  (void)surf;
  WaylandGui *app = (WaylandGui *)data;
  for (int i = 0; i < app->surf_output_count; i++) if (app->surf_outputs[i] == output) return;
  if (app->surf_output_count == app->surf_output_cap) {
    int nc = app->surf_output_cap ? app->surf_output_cap * 2 : 8;
    struct wl_output **nl = realloc(app->surf_outputs, (size_t)nc * sizeof(*nl));
    if (nl) { app->surf_outputs = nl; app->surf_output_cap = nc; }
  }
  if (app->surf_output_count < app->surf_output_cap) app->surf_outputs[app->surf_output_count++] = output;
  recompute_output_scale(app);
}

static void surf_leave(void *data, struct wl_surface *surf, struct wl_output *output) {
  (void)surf;
  WaylandGui *app = (WaylandGui *)data;
  for (int i = 0; i < app->surf_output_count; i++) {
    if (app->surf_outputs[i] == output) {
      app->surf_outputs[i] = app->surf_outputs[--app->surf_output_count];
      break;
    }
  }
  recompute_output_scale(app);
}

static const struct wl_surface_listener surface_listener = {
  .enter = surf_enter,
  .leave = surf_leave,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version) {
  WaylandGui *app = (WaylandGui *)data;
  if (strcmp(interface, wl_compositor_interface.name) == 0) {
    if (app->compositor) return;                 /* ignore duplicate singleton */
    uint32_t v = version < 4 ? version : 4;
    app->compositor = wl_registry_bind(registry, name, &wl_compositor_interface, v);
    if (!app->compositor) return;                /* NULL check */
    app->compositor_ver = v;
  } else if (strcmp(interface, wl_shm_interface.name) == 0) {
    if (app->shm) return;
    app->shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
  } else if (strcmp(interface, xdg_wm_base_interface.name) == 0) {
    if (app->wm_base) return;
    app->wm_base = wl_registry_bind(registry, name, &xdg_wm_base_interface, 1);
    if (!app->wm_base) return;
    xdg_wm_base_add_listener(app->wm_base, &wm_base_listener, app);
  } else if (strcmp(interface, wl_seat_interface.name) == 0) {
    if (app->seat) return;
    uint32_t v = version < 5 ? version : 5;
    app->seat = wl_registry_bind(registry, name, &wl_seat_interface, v);
    if (!app->seat) return;
    wl_seat_add_listener(app->seat, &seat_listener, app);
  } else if (strcmp(interface, wl_output_interface.name) == 0) {
    uint32_t v = version < 2 ? version : 2;
    struct wl_output *out = wl_registry_bind(registry, name, &wl_output_interface, v);  /* NULL check */
    if (!out) return;
    /* track bound output by registry name */
    if (app->output_count == app->output_cap) {
      int nc = app->output_cap ? app->output_cap * 2 : 8;
      WOutput *nl = realloc(app->outputs, (size_t)nc * sizeof(*nl));
      if (nl) { app->outputs = nl; app->output_cap = nc; }
    }
    if (app->output_count < app->output_cap) {
      app->outputs[app->output_count].out = out;
      app->outputs[app->output_count].name = name;
      app->outputs[app->output_count].scale = 1;
      app->output_count++;
    }
    if (v >= 2) wl_output_add_listener(out, &output_listener, app);
    recompute_output_scale(app);
  }
}

static void registry_global_remove(void *data, struct wl_registry *registry, uint32_t name) {
  (void)registry;
  WaylandGui *app = (WaylandGui *)data;
  for (int i = 0; i < app->output_count; i++) {
    if (app->outputs[i].name == name) {              /* output hot-unplug */
      struct wl_output *o = app->outputs[i].out;
      /* drop from surface active list */
      for (int k = 0; k < app->surf_output_count; k++) {
        if (app->surf_outputs[k] == o) { app->surf_outputs[k] = app->surf_outputs[--app->surf_output_count]; break; }
      }
      if (o) wl_output_destroy(o);                   /* destroy on removal */
      app->outputs[i] = app->outputs[--app->output_count];
      break;
    }
  }
  recompute_output_scale(app);
}

static const struct wl_registry_listener registry_listener = {
  .global = registry_global,
  .global_remove = registry_global_remove,
};

/* ---------- Entry Point ---------- */

int mwm_cfg_run_wayland_gui(ModernwmConfigState *state, bool existed,
                        const char *config_dir, const char *config_path,
                        int initial_tab) {
  WaylandGui app;
  memset(&app, 0, sizeof(app));
  app.state = state;
  app.config_dir = config_dir;
  app.config_path = config_path;
  build_display_path(config_path, app.display_path, sizeof(app.display_path));
  app.tab_idx = mwm_cfg_clamp_i(initial_tab, 0, TAB_COUNT - 1);
  app.output_scale = 1;
  app.win_w = 1040;
  app.win_h = 720;
  app.hover_tab = -1;
  app.hover_widget_id = -1;
  app.drag_slider_idx = -1;
  app.repeat_rate = 25;
  app.repeat_delay = 380;
  app.running = true;
  int rc = 0;

  if (existed) {
    mwm_cfg_safe_copy(app.status_msg, sizeof(app.status_msg),
                  "Saves directly to modernwm.config & live-reloads ModernWM");
  } else {
    mwm_cfg_safe_copy(app.status_msg, sizeof(app.status_msg),
                  "Using defaults — click Save & Reload [S] to write");
  }

  app.display = wl_display_connect(NULL);
  if (!app.display) {
    return -1;
  }

  app.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!app.xkb_ctx) {
    wl_display_disconnect(app.display);
    return -1;
  }

  app.registry = wl_display_get_registry(app.display);   /* NULL check */
  if (!app.registry) { rc = -1; goto cleanup; }
  wl_registry_add_listener(app.registry, &registry_listener, &app);
  wl_display_roundtrip(app.display);

  if (!app.compositor || !app.shm || !app.wm_base) {      /* route through full cleanup */
    rc = -1; goto cleanup;
  }

  app.surface = wl_compositor_create_surface(app.compositor);      /* NULL check */
  app.cursor_surface = wl_compositor_create_surface(app.compositor);
  if (!app.surface || !app.cursor_surface) { rc = -1; goto cleanup; }
  /* track outputs on app->surface for output_scale */
  wl_surface_add_listener(app.surface, &surface_listener, &app);
  app.xdg_surface = xdg_wm_base_get_xdg_surface(app.wm_base, app.surface);  /* NULL check */
  if (!app.xdg_surface) { rc = -1; goto cleanup; }
  xdg_surface_add_listener(app.xdg_surface, &xdg_surface_listener, &app);
  app.xdg_toplevel = xdg_surface_get_toplevel(app.xdg_surface);     /* NULL check */
  if (!app.xdg_toplevel) { rc = -1; goto cleanup; }
  xdg_toplevel_add_listener(app.xdg_toplevel, &xdg_toplevel_listener, &app);

  xdg_toplevel_set_app_id(app.xdg_toplevel, "mwm-config-cli");
  xdg_toplevel_set_title(app.xdg_toplevel, "ModernWM Configuration — mwm-config-cli");
  xdg_toplevel_set_min_size(app.xdg_toplevel, 480, 320);

  wl_surface_commit(app.surface);
  wl_display_roundtrip(app.display);

  if (app.need_redraw) {
    render_gui_frame(&app);
  }

  int wl_fd = wl_display_get_fd(app.display);
  while (app.running) {
    if (app.reloaded_flash && now_ms() >= app.flash_expire_ms) {
      app.reloaded_flash = false;
      app.need_redraw = true;
    }

    if (app.need_redraw && app.configured) {
      render_gui_frame(&app);
    }

    while (wl_display_prepare_read(app.display) != 0) {
      wl_display_dispatch_pending(app.display);
    }
    if (!app.running) {
      wl_display_cancel_read(app.display);
      break;
    }
    if (wl_display_flush(app.display) < 0 && errno != EAGAIN) {
      wl_display_cancel_read(app.display);
      break;
    }

    int timeout_ms = 200;
    if (app.repeat_key != 0 && app.repeat_rate > 0) {
      int64_t rem = app.next_repeat_ms - now_ms();
      if (rem < 0) rem = 0;
      if ((int)rem < timeout_ms) timeout_ms = (int)rem;
    }
    if (app.reloaded_flash) {
      int64_t rem = app.flash_expire_ms - now_ms();
      if (rem < 0) rem = 0;
      if ((int)rem < timeout_ms) timeout_ms = (int)rem;
    }

    struct pollfd pfd = {wl_fd, POLLIN, 0};
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr < 0) {
      wl_display_cancel_read(app.display);
      if (errno == EINTR) continue;
      break;
    }
    if (pr > 0 && (pfd.revents & POLLIN)) {
      if (wl_display_read_events(app.display) < 0) break;
      wl_display_dispatch_pending(app.display);
    } else {
      wl_display_cancel_read(app.display);
    }

    if (app.repeat_key != 0 && app.repeat_rate > 0 && now_ms() >= app.next_repeat_ms) {
      process_key_press(&app, app.repeat_key);
      app.next_repeat_ms = now_ms() + (1000 / app.repeat_rate);
    }
  }

cleanup:
  clear_wp_thumbs(&app);
  if (app.wheel_surf) cairo_surface_destroy(app.wheel_surf);
  for (int i = 0; i < 2; i++) shm_buf_destroy(&app.bufs[i]);
  for (int i = 0; i < 3; i++) shm_buf_destroy(&app.cursor_bufs[i]);
  if (app.cursor_surface) wl_surface_destroy(app.cursor_surface);
  if (app.xdg_toplevel) xdg_toplevel_destroy(app.xdg_toplevel);
  if (app.xdg_surface) xdg_surface_destroy(app.xdg_surface);
  if (app.surface) wl_surface_destroy(app.surface);
  if (app.pointer) wl_pointer_destroy(app.pointer);
  if (app.keyboard) wl_keyboard_destroy(app.keyboard);
  if (app.seat) wl_seat_destroy(app.seat);
  if (app.wm_base) xdg_wm_base_destroy(app.wm_base);
  if (app.shm) wl_shm_destroy(app.shm);
  if (app.compositor) wl_compositor_destroy(app.compositor);
  if (app.registry) wl_registry_destroy(app.registry);
  /* destroy any tracked outputs + free arrays */
  for (int i = 0; i < app.output_count; i++) if (app.outputs[i].out) wl_output_destroy(app.outputs[i].out);
  free(app.outputs); app.outputs = NULL; app.output_count = app.output_cap = 0;
  free(app.surf_outputs); app.surf_outputs = NULL; app.surf_output_count = app.surf_output_cap = 0;
  if (app.xkb_state) xkb_state_unref(app.xkb_state);
  if (app.xkb_keymap) xkb_keymap_unref(app.xkb_keymap);
  if (app.xkb_ctx) xkb_context_unref(app.xkb_ctx);
  if (app.display) wl_display_disconnect(app.display);

  return rc;
}

/* ---------- Primary GUI entry point ---------- */

int main(int argc, char **argv) {
  modernwm_migrate_legacy_config_if_needed();

  int initial_tab = 0;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--cli") == 0 || strcmp(argv[i], "--terminal") == 0 ||
        strcmp(argv[i], "-t") == 0) {
      fprintf(stderr,
              "mwm-config-cli: terminal TUI has been removed; use the Wayland GUI.\n");
      return 2;
    } else if (strcmp(argv[i], "--tab") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "mwm-config-cli: --tab requires a tab name\n");
        return 2;
      }
      const char *tabname = argv[++i];
      if (!mwm_cfg_tab_name_valid(tabname)) {
        fprintf(stderr, "mwm-config-cli: unknown tab '%s'\n", tabname);
        return 2;
      }
      initial_tab = mwm_cfg_find_tab_index(tabname);
    } else if (strcmp(argv[i], "--wallpaper-picker") == 0 ||
               strcmp(argv[i], "--wallpaper") == 0) {
      initial_tab = mwm_cfg_find_tab_index("wallpaper");
    } else if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
      printf("mwm-config-cli %s (ModernWM Configuration)\n", MODERNWM_VERSION);
      return 0;
    } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      printf("Usage: mwm-config-cli [OPTIONS]\n"
             "  (default)                             Opens native Wayland ModernWM Configuration GUI\n"
             "  --tab <name>                          Open directly on tab (wallpaper|decoration|tiling|colors|status_bar|keybinds|session|renderer|lock_idle)\n"
             "  --wallpaper-picker                    Open directly on the built-in Wallpaper Picker tab\n"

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
      return mwm_cfg_handle_wallpaper_cli(argc - i, argv + i);
    } else {
      fprintf(stderr, "mwm-config-cli: unknown argument '%s'\n", argv[i]);
      return 2;
    }
  }

  char config_dir[PATH_MAX] = "";
  char config_path[PATH_MAX] = "";
  modernwm_get_config_dir(config_dir, sizeof(config_dir));
  modernwm_get_config_path(config_path, sizeof(config_path));

  ModernwmConfigState state;
  bool existed = mwm_cfg_load_config(&state, config_path);

  const char *wdisp = getenv("WAYLAND_DISPLAY");
  if (!wdisp || !wdisp[0]) {
    fprintf(stderr,
            "mwm-config-cli: no Wayland display (WAYLAND_DISPLAY unset).\n"
            "  Start ModernWM/Wayland, then try again.\n");
    return 1;
  }

  return mwm_cfg_run_wayland_gui(&state, existed, config_dir, config_path, initial_tab);
}
