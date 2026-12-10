#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE
#endif

#include "modernwm-render.h"
#include "modernwm-icons.h"

#include <ctype.h>
#include <drm_fourcc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pixman.h>
#include <wlr/interfaces/wlr_buffer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_scene.h>

#ifdef MODERNWM_HAS_CAIRO_PANGO
#if defined(__has_include) && __has_include(<cairo/cairo.h>)
#include <cairo/cairo.h>
#else
#include <cairo.h>
#endif
#include <pango/pangocairo.h>
#endif

#include "modernwm-img.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ModernWM Dark Ash palette (ARGB8888) */
#define PAL_VOID         0xFF1C2027u
#define PAL_HUD_BG       0xF22C323Eu
#define PAL_HUD_BORDER   0xFF414A5Cu
#define PAL_BORDER       0xFF414A5Cu
#define PAL_TEXT         0xFFE8EDF5u
#define PAL_WHITE        0xFFF8FAFCu
#define PAL_MUTED        0xFF96A3B8u
#define PAL_ACCENT       0xFF22D3EEu
#define PAL_SECONDARY    0xFFA78BFAu
#define PAL_STAR_CORE    0xFFE0F2FEu

static inline uint32_t make_argb(uint8_t a, uint8_t r, uint8_t g, uint8_t b) {
  return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
}

static inline uint32_t pal_col(uint32_t val, uint32_t fallback) {
  return val ? (val | 0xFF000000u) : fallback;
}

static uint32_t mix_argb(uint32_t c1, uint32_t c2, double t) {
  if (t <= 0.0) return c1;
  if (t >= 1.0) return c2;
  int r1 = (c1 >> 16) & 0xFF, g1 = (c1 >> 8) & 0xFF, b1 = c1 & 0xFF;
  int r2 = (c2 >> 16) & 0xFF, g2 = (c2 >> 8) & 0xFF, b2 = c2 & 0xFF;
  uint8_t r = (uint8_t)llround(r1 + (r2 - r1) * t);
  uint8_t g = (uint8_t)llround(g1 + (g2 - g1) * t);
  uint8_t b = (uint8_t)llround(b1 + (b2 - b1) * t);
  return make_argb(0xFF, r, g, b);
}

static void argb_to_hsl(uint32_t argb, double *out_h, double *out_s, double *out_l) {
  double r = ((argb >> 16) & 0xFFu) / 255.0;
  double g = ((argb >> 8) & 0xFFu) / 255.0;
  double b = (argb & 0xFFu) / 255.0;
  double mx = fmax(r, fmax(g, b));
  double mn = fmin(r, fmin(g, b));
  double l = (mx + mn) * 0.5;
  double d = mx - mn;
  if (d < 1e-6) {
    *out_h = 0.0;
    *out_s = 0.0;
    *out_l = l;
    return;
  }
  double s = l > 0.5 ? d / (2.0 - mx - mn) : d / (mx + mn);
  double h = 0.0;
  if (mx == r) h = (g - b) / d + (g < b ? 6.0 : 0.0);
  else if (mx == g) h = (b - r) / d + 2.0;
  else h = (r - g) / d + 4.0;
  *out_h = h / 6.0;
  *out_s = s;
  *out_l = l;
}

static double hsl_hue2rgb(double p, double q, double t) {
  if (t < 0.0) t += 1.0;
  if (t > 1.0) t -= 1.0;
  if (t < 1.0 / 6.0) return p + (q - p) * 6.0 * t;
  if (t < 0.5) return q;
  if (t < 2.0 / 3.0) return p + (q - p) * (2.0 / 3.0 - t) * 6.0;
  return p;
}

static uint32_t hsl_to_argb_norm(double h, double s, double l) {
  while (h < 0.0) h += 1.0;
  while (h >= 1.0) h -= 1.0;
  if (s <= 0.0001) {
    uint8_t v = (uint8_t)llround(fmax(0.0, fmin(1.0, l)) * 255.0);
    return make_argb(0xFF, v, v, v);
  }
  double q = l < 0.5 ? l * (1.0 + s) : l + s - l * s;
  double p = 2.0 * l - q;
  uint8_t r = (uint8_t)llround(fmax(0.0, fmin(1.0, hsl_hue2rgb(p, q, h + 1.0 / 3.0))) * 255.0);
  uint8_t g = (uint8_t)llround(fmax(0.0, fmin(1.0, hsl_hue2rgb(p, q, h))) * 255.0);
  uint8_t b = (uint8_t)llround(fmax(0.0, fmin(1.0, hsl_hue2rgb(p, q, h - 1.0 / 3.0))) * 255.0);
  return make_argb(0xFF, r, g, b);
}

/* Shortest-arc HSL interpolation matching Studio's mixHexSmooth */
static uint32_t mix_argb_smooth(uint32_t c1, uint32_t c2, double t) {
  if (t <= 0.0) return c1;
  if (t >= 1.0) return c2;
  double h1, s1, l1, h2, s2, l2;
  argb_to_hsl(c1, &h1, &s1, &l1);
  argb_to_hsl(c2, &h2, &s2, &l2);
  double h = h1;
  if (s1 < 0.05) h = h2;
  else if (s2 < 0.05) h = h1;
  else {
    double dh = h2 - h1;
    if (dh > 0.5) dh -= 1.0;
    if (dh < -0.5) dh += 1.0;
    h = h1 + dh * t;
  }
  double s = s1 + (s2 - s1) * t;
  double l = l1 + (l2 - l1) * t;
  return hsl_to_argb_norm(h, s, l);
}

static inline void blend_pixel_opaque(uint32_t *dst, int w, int h, int x, int y,
                                      uint32_t src, double alpha) {
  if ((unsigned)x >= (unsigned)w || (unsigned)y >= (unsigned)h) return;
  if (alpha <= 0.005) return;
  uint32_t *p = &dst[(size_t)y * (size_t)w + (size_t)x];
  if (alpha >= 0.995) {
    *p = src | 0xFF000000u;
    return;
  }
  uint32_t bg = *p;
  uint32_t a = (uint32_t)(alpha * 256.0);
  uint32_t ia = 256u - a;
  uint32_t rb = (((src & 0x00FF00FFu) * a) + ((bg & 0x00FF00FFu) * ia)) >> 8;
  uint32_t gg = (((src & 0x0000FF00u) * a) + ((bg & 0x0000FF00u) * ia)) >> 8;
  *p = 0xFF000000u | (rb & 0x00FF00FFu) | (gg & 0x0000FF00u);
}

static inline void blend_pixel_premul(uint32_t *dst, int w, int h, int x, int y,
                                      uint32_t src, double alpha) {
  if ((unsigned)x >= (unsigned)w || (unsigned)y >= (unsigned)h) return;
  if (alpha <= 0.005) return;
  int sa = (int)llround(alpha * 255.0);
  if (sa > 255) sa = 255;
  uint8_t sr = (uint8_t)(((src >> 16) & 0xFF) * sa / 255);
  uint8_t sg = (uint8_t)(((src >> 8) & 0xFF) * sa / 255);
  uint8_t sb = (uint8_t)((src & 0xFF) * sa / 255);
  if (sa >= 255) {
    dst[(size_t)y * (size_t)w + (size_t)x] = make_argb(255, sr, sg, sb);
    return;
  }
  uint32_t bg = dst[(size_t)y * (size_t)w + (size_t)x];
  int ba = (bg >> 24) & 0xFF;
  int br = (bg >> 16) & 0xFF;
  int bgc = (bg >> 8) & 0xFF;
  int bb = bg & 0xFF;
  int inv = 255 - sa;
  uint8_t oa = (uint8_t)(sa + (ba * inv) / 255);
  uint8_t or_ = (uint8_t)(sr + (br * inv) / 255);
  uint8_t og = (uint8_t)(sg + (bgc * inv) / 255);
  uint8_t ob = (uint8_t)(sb + (bb * inv) / 255);
  dst[(size_t)y * (size_t)w + (size_t)x] = make_argb(oa, or_, og, ob);
}

static void fill_rect(uint32_t *dst, int w, int h, int rx, int ry, int rw, int rh,
                      uint32_t col, double alpha, bool premul) {
  int x0 = rx < 0 ? 0 : rx;
  int y0 = ry < 0 ? 0 : ry;
  int x1 = rx + rw > w ? w : rx + rw;
  int y1 = ry + rh > h ? h : ry + rh;
  if (x0 >= x1 || y0 >= y1) return;
  if (!premul && alpha >= 0.99) {
    uint32_t c = col | 0xFF000000u;
    for (int y = y0; y < y1; y++) {
      uint32_t *row = &dst[(size_t)y * (size_t)w];
      for (int x = x0; x < x1; x++) {
        row[x] = c;
      }
    }
    return;
  }
  for (int y = y0; y < y1; y++) {
    for (int x = x0; x < x1; x++) {
      if (premul) {
        blend_pixel_premul(dst, w, h, x, y, col, alpha);
      } else {
        blend_pixel_opaque(dst, w, h, x, y, col, alpha);
      }
    }
  }
}

#ifdef MODERNWM_HAS_CAIRO_PANGO
static void cairo_set_argb(cairo_t *cr, uint32_t col, double alpha) {
  cairo_set_source_rgba(cr,
                        ((col >> 16) & 0xFFu) / 255.0,
                        ((col >> 8) & 0xFFu) / 255.0,
                        (col & 0xFFu) / 255.0,
                        alpha);
}

static void cairo_rounded_subpath(cairo_t *cr, double x, double y,
                                  double w, double h, double r) {
  double max_r = fmin(w, h) * 0.5;
  if (r > max_r) r = max_r;
  if (r < 0.0) r = 0.0;
  cairo_new_sub_path(cr);
  if (r > 0.5) {
    cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0.0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0, M_PI * 0.5);
    cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
  } else {
    cairo_rectangle(cr, x, y, w, h);
  }
  cairo_close_path(cr);
}

static void cairo_add_hsl_linear_stops(cairo_pattern_t *pat,
                                       uint32_t ca, uint32_t cb,
                                       double alpha) {
  static const double stops[5] = {0.0, 0.25, 0.5, 0.75, 1.0};
  for (int i = 0; i < 5; i++) {
    uint32_t c = mix_argb_smooth(ca, cb, stops[i]);
    cairo_pattern_add_color_stop_rgba(pat, stops[i],
                                      ((c >> 16) & 0xFFu) / 255.0,
                                      ((c >> 8) & 0xFFu) / 255.0,
                                      (c & 0xFFu) / 255.0,
                                      alpha);
  }
}
#endif

static double rounded_rect_sdf(double px, double py, double x, double y,
                               double w, double h, double r) {
  double hw = w * 0.5;
  double hh = h * 0.5;
  double max_r = fmin(hw, hh);
  if (r > max_r) r = max_r;
  if (r < 0.0) r = 0.0;
  double cx = x + hw;
  double cy = y + hh;
  double qx = fabs(px - cx) - (hw - r);
  double qy = fabs(py - cy) - (hh - r);
  double mx = qx > 0.0 ? qx : 0.0;
  double my = qy > 0.0 ? qy : 0.0;
  double inside = fmin(fmax(qx, qy), 0.0);
  return hypot(mx, my) + inside - r;
}

static void mask_rounded_rect_corners(uint32_t *px, int w, int h,
                                      double rx, double ry, double rw, double rh,
                                      double r) {
  if (!px || w <= 0 || h <= 0) return;
  double max_r = fmin(rw, rh) * 0.5;
  if (r > max_r) r = max_r;
  if (r < 0.0) r = 0.0;
  double ix0 = rx + r;
  double ix1 = rx + rw - r;
  double iy0 = ry + r;
  double iy1 = ry + rh - r;
  for (int y = 0; y < h; y++) {
    double py = (double)y + 0.5;
    bool in_y_mid = (py >= iy0 && py <= iy1);
    for (int x = 0; x < w; x++) {
      double pxx = (double)x + 0.5;
      if ((in_y_mid && pxx >= rx && pxx <= rx + rw) ||
          (pxx >= ix0 && pxx <= ix1 && py >= ry && py <= ry + rh)) {
        continue;
      }
      double d = rounded_rect_sdf(pxx, py, rx, ry, rw, rh, r);
      if (d >= 0.5) {
        px[(size_t)y * (size_t)w + (size_t)x] = 0u;
      } else if (d > -0.5) {
        double cov = 0.5 - d;
        if (cov < 0.0) cov = 0.0;
        if (cov > 1.0) cov = 1.0;
        uint32_t c = px[(size_t)y * (size_t)w + (size_t)x];
        uint8_t a = (uint8_t)llround(((c >> 24) & 0xFFu) * cov);
        uint8_t rr = (uint8_t)llround(((c >> 16) & 0xFFu) * cov);
        uint8_t gg = (uint8_t)llround(((c >> 8) & 0xFFu) * cov);
        uint8_t bb = (uint8_t)llround((c & 0xFFu) * cov);
        px[(size_t)y * (size_t)w + (size_t)x] = make_argb(a, rr, gg, bb);
      }
    }
  }
}

static void apply_icc_color_transform(const struct modernwm_server *server,
                                      uint32_t *px, int w, int h, bool premul) {
#ifdef MODERNWM_HAS_LCMS2
  if (!server || !server->lcms_transform || !px || w <= 0 || h <= 0) return;
  size_t count = (size_t)w * (size_t)h;
  if (!premul) {
    cmsDoTransform(server->lcms_transform, px, px, (cmsUInt32Number)count);
    return;
  }
  for (size_t i = 0; i < count; i++) {
    uint32_t p = px[i];
    uint8_t a = (uint8_t)((p >> 24) & 0xFFu);
    if (a == 0) continue;
    uint8_t r = (uint8_t)((p >> 16) & 0xFFu);
    uint8_t g = (uint8_t)((p >> 8) & 0xFFu);
    uint8_t b = (uint8_t)(p & 0xFFu);
    if (a < 255 && a > 0) {
      unsigned ur = ((unsigned)r * 255u) / a;
      unsigned ug = ((unsigned)g * 255u) / a;
      unsigned ub = ((unsigned)b * 255u) / a;
      r = (uint8_t)(ur > 255u ? 255u : ur); /* clamp <=255, premul channel<=alpha */
      g = (uint8_t)(ug > 255u ? 255u : ug);
      b = (uint8_t)(ub > 255u ? 255u : ub);
    }
    uint32_t in_px = make_argb(255, r, g, b);
    uint32_t out_px = in_px;
    cmsDoTransform(server->lcms_transform, &in_px, &out_px, 1);
    r = (uint8_t)((out_px >> 16) & 0xFFu);
    g = (uint8_t)((out_px >> 8) & 0xFFu);
    b = (uint8_t)(out_px & 0xFFu);
    if (a < 255) {
      r = (uint8_t)(((unsigned)r * a) / 255u);
      g = (uint8_t)(((unsigned)g * a) / 255u);
      b = (uint8_t)(((unsigned)b * a) / 255u);
    }
    px[i] = make_argb(a, r, g, b);
  }
#else
  (void)server;
  (void)px;
  (void)w;
  (void)h;
  (void)premul;
#endif
}

static void draw_rounded_rect(uint32_t *dst, int dst_w, int dst_h,
                              int rx, int ry, int rw, int rh, int radius,
                              uint32_t fill_col, double fill_alpha,
                              int border_sz, uint32_t border_col,
                              double border_alpha, bool premul) {
  if (rw <= 0 || rh <= 0 || dst_w <= 0 || dst_h <= 0) return;

#ifdef MODERNWM_HAS_CAIRO_PANGO
  cairo_surface_t *surf = cairo_image_surface_create_for_data(
      (unsigned char *)dst, CAIRO_FORMAT_ARGB32, dst_w, dst_h, dst_w * 4);
  if (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS) {
    cairo_t *cr = cairo_create(surf);
    double b = (double)(border_sz < 0 ? 0 : border_sz);
    double inset = b * 0.5;
    double x = (double)rx + inset;
    double y = (double)ry + inset;
    double w = (double)rw - b;
    double h = (double)rh - b;
    if (w < 1.0) w = 1.0;
    if (h < 1.0) h = 1.0;
    double r = (double)(radius < 0 ? 0 : radius);
    double max_r = fmin(w, h) * 0.5;
    if (r > max_r) r = max_r;

    cairo_new_sub_path(cr);
    if (r > 0.5) {
      cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0.0);
      cairo_arc(cr, x + w - r, y + h - r, r, 0.0, M_PI * 0.5);
      cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
      cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
    } else {
      cairo_rectangle(cr, x, y, w, h);
    }
    cairo_close_path(cr);

    if (fill_alpha > 0.01) {
      cairo_set_source_rgba(cr,
                            ((fill_col >> 16) & 0xFF) / 255.0,
                            ((fill_col >> 8) & 0xFF) / 255.0,
                            (fill_col & 0xFF) / 255.0,
                            fill_alpha);
      if (b > 0.0 && border_alpha > 0.01) {
        cairo_fill_preserve(cr);
      } else {
        cairo_fill(cr);
      }
    }
    if (b > 0.0 && border_alpha > 0.01) {
      cairo_set_source_rgba(cr,
                            ((border_col >> 16) & 0xFF) / 255.0,
                            ((border_col >> 8) & 0xFF) / 255.0,
                            (border_col & 0xFF) / 255.0,
                            border_alpha);
      cairo_set_line_width(cr, b);
      cairo_stroke(cr);
    }
    cairo_destroy(cr);
    cairo_surface_flush(surf);
    cairo_surface_destroy(surf);
    (void)premul;
    return;
  }
  cairo_surface_destroy(surf);
#endif

  int x0 = rx - 1;
  int y0 = ry - 1;
  int x1 = rx + rw + 1;
  int y1 = ry + rh + 1;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > dst_w) x1 = dst_w;
  if (y1 > dst_h) y1 = dst_h;
  double r = (double)(radius < 0 ? 0 : radius);
  double b = (double)(border_sz < 0 ? 0 : border_sz);

  for (int y = y0; y < y1; y++) {
    double py = (double)y + 0.5;
    for (int x = x0; x < x1; x++) {
      double px = (double)x + 0.5;
      double d = rounded_rect_sdf(px, py, (double)rx, (double)ry,
                                  (double)rw, (double)rh, r);
      if (d > 0.75) continue;
      double cov = d <= -0.25 ? 1.0 : (0.75 - d);
      if (cov < 0.0) cov = 0.0;
      if (cov > 1.0) cov = 1.0;

      if (b > 0.0 && d >= -b) {
        double b_cov = cov * border_alpha;
        if (premul) blend_pixel_premul(dst, dst_w, dst_h, x, y, border_col, b_cov);
        else blend_pixel_opaque(dst, dst_w, dst_h, x, y, border_col, b_cov);
      } else if (fill_alpha > 0.01) {
        double f_cov = cov * fill_alpha;
        if (premul) blend_pixel_premul(dst, dst_w, dst_h, x, y, fill_col, f_cov);
        else blend_pixel_opaque(dst, dst_w, dst_h, x, y, fill_col, f_cov);
      }
    }
  }
}

static int g_border_angle_deg = 45;

static void modernwm_resolve_border_colors(const struct modernwm_server *s,
                                         uint32_t c_accent, uint32_t c_sec,
                                         uint32_t c_border, bool highlighted,
                                         uint32_t *out_a, uint32_t *out_b) {
  uint32_t primary = (s && s->deco_border_color_a) ? s->deco_border_color_a : c_accent;
  uint32_t secondary = (s && s->deco_border_color_b) ? s->deco_border_color_b : c_sec;
  uint32_t inactive = (s && s->deco_border_inactive_color) ? s->deco_border_inactive_color : c_border;
  /* All borders keep the same chromatic pair; resting windows dim softly toward inactive,
     while hovering or focusing turns on the full vivid chromatic effect. */
  if (out_a) *out_a = highlighted ? primary : mix_argb(primary, inactive, 0.50);
  if (out_b) *out_b = highlighted ? secondary : mix_argb(secondary, inactive, 0.50);
}

static uint32_t hsv_to_argb_u32(double h_deg, double s, double v) {
  while (h_deg < 0.0) h_deg += 360.0;
  while (h_deg >= 360.0) h_deg -= 360.0;
  if (s < 0.0) s = 0.0;
  if (s > 1.0) s = 1.0;
  if (v < 0.0) v = 0.0;
  if (v > 1.0) v = 1.0;
  double c = v * s;
  double hp = h_deg / 60.0;
  double x = c * (1.0 - fabs(fmod(hp, 2.0) - 1.0));
  double r1 = 0.0, g1 = 0.0, b1 = 0.0;
  if (hp < 1.0) { r1 = c; g1 = x; }
  else if (hp < 2.0) { r1 = x; g1 = c; }
  else if (hp < 3.0) { g1 = c; b1 = x; }
  else if (hp < 4.0) { g1 = x; b1 = c; }
  else if (hp < 5.0) { r1 = x; b1 = c; }
  else { r1 = c; b1 = x; }
  double m = v - c;
  uint8_t r = (uint8_t)llround((r1 + m) * 255.0);
  uint8_t g = (uint8_t)llround((g1 + m) * 255.0);
  uint8_t b = (uint8_t)llround((b1 + m) * 255.0);
  return make_argb(0xFFu, r, g, b);
}

static void draw_styled_rounded_rect_ex(uint32_t *dst, int dst_w, int dst_h,
                                        int rx, int ry, int rw, int rh, int radius,
                                        uint32_t fill_col, double fill_alpha,
                                        int border_sz, enum modernwm_border_style style,
                                        int angle_deg, bool lit_active,
                                        uint32_t border_col_a, uint32_t border_col_b,
                                        double border_alpha, bool premul) {
  if (rw <= 0 || rh <= 0 || dst_w <= 0 || dst_h <= 0) return;
  double ang_rad = (double)angle_deg * (3.14159265358979323846 / 180.0);
  double dx_ang = cos(ang_rad);
  double dy_ang = sin(ang_rad);

#ifdef MODERNWM_HAS_CAIRO_PANGO
  /* Chromatic ring uses exact angular per-pixel HSV sampling for seamless 360° prism borders */
  if (style != MODERNWM_BORDER_CHROMATIC_RING) {
    cairo_surface_t *surf = cairo_image_surface_create_for_data(
        (unsigned char *)dst, CAIRO_FORMAT_ARGB32, dst_w, dst_h, dst_w * 4);
    if (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS) {
      cairo_t *cr = cairo_create(surf);
      double b = (double)(border_sz < 0 ? 0 : border_sz);
      double inset = b * 0.5;
      double x = (double)rx + inset;
      double y = (double)ry + inset;
      double w = (double)rw - b;
      double h = (double)rh - b;
      if (w < 1.0) w = 1.0;
      if (h < 1.0) h = 1.0;
      double r = (double)(radius < 0 ? 0 : radius);
      if (b > 0.0 && r > inset) r -= inset;

      cairo_rounded_subpath(cr, x, y, w, h, r);
      if (fill_alpha > 0.005) {
        cairo_set_argb(cr, fill_col, fill_alpha);
        if (b > 0.0 && border_alpha > 0.005) cairo_fill_preserve(cr);
        else cairo_fill(cr);
      }

      if (b > 0.0 && border_alpha > 0.005) {
        double cx = x + w * 0.5;
        double cy = y + h * 0.5;
        double span = 0.5 * (fabs(dx_ang) * w + fabs(dy_ang) * h);
        if (span < 1.0) span = 1.0;
        double gx0 = cx - dx_ang * span;
        double gy0 = cy - dy_ang * span;
        double gx1 = cx + dx_ang * span;
        double gy1 = cy + dy_ang * span;

        if (style == MODERNWM_BORDER_NEON_GLOW) {
          /* Soft luminous chromatic halo behind core border; subtle at rest, radiant when active/hovered */
          cairo_save(cr);
          double outer_a = lit_active ? 0.30 : 0.11;
          double inner_a = lit_active ? 0.54 : 0.22;
          cairo_pattern_t *gpat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
          cairo_add_hsl_linear_stops(gpat, border_col_a, border_col_b, border_alpha * outer_a);
          cairo_set_source(cr, gpat);
          cairo_set_line_width(cr, b + (lit_active ? 5.5 : 3.0));
          cairo_stroke_preserve(cr);
          cairo_pattern_destroy(gpat);

          cairo_pattern_t *gpat2 = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
          cairo_add_hsl_linear_stops(gpat2, border_col_a, border_col_b, border_alpha * inner_a);
          cairo_set_source(cr, gpat2);
          cairo_set_line_width(cr, b + (lit_active ? 2.4 : 1.4));
          cairo_stroke_preserve(cr);
          cairo_pattern_destroy(gpat2);
          cairo_restore(cr);
        } else if (lit_active && (style == MODERNWM_BORDER_CHROMATIC_GRADIENT ||
                                  style == MODERNWM_BORDER_DUAL_DIAGONAL)) {
          /* Full-effect outer chromatic bloom when window is focused or hovered */
          cairo_save(cr);
          cairo_pattern_t *gpat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
          cairo_add_hsl_linear_stops(gpat, border_col_a, border_col_b, border_alpha * 0.26);
          cairo_set_source(cr, gpat);
          cairo_set_line_width(cr, b + 3.2);
          cairo_stroke_preserve(cr);
          cairo_pattern_destroy(gpat);
          cairo_restore(cr);
        }

        cairo_set_line_width(cr, b);
        if (style == MODERNWM_BORDER_SOLID) {
          cairo_set_argb(cr, border_col_a, border_alpha);
          cairo_stroke(cr);
        } else if (style == MODERNWM_BORDER_DOUBLE_FRAME) {
          cairo_set_argb(cr, border_col_a, border_alpha);
          cairo_stroke(cr);
          double in_off = b + 2.0;
          if (w - in_off * 2.0 > 8.0 && h - in_off * 2.0 > 8.0) {
            double ir = r - in_off;
            if (ir < 0.0) ir = 0.0;
            cairo_rounded_subpath(cr, x + in_off, y + in_off,
                                  w - in_off * 2.0, h - in_off * 2.0, ir);
            cairo_set_line_width(cr, 1.0);
            cairo_set_argb(cr, border_col_b, border_alpha * 0.85);
            cairo_stroke(cr);
          }
        } else {
          cairo_pattern_t *pat = cairo_pattern_create_linear(gx0, gy0, gx1, gy1);
          if (style == MODERNWM_BORDER_DUAL_SPLIT) {
            cairo_pattern_add_color_stop_rgba(pat, 0.0,
                ((border_col_a >> 16) & 0xFFu) / 255.0,
                ((border_col_a >> 8) & 0xFFu) / 255.0,
                (border_col_a & 0xFFu) / 255.0, border_alpha);
            cairo_pattern_add_color_stop_rgba(pat, 0.495,
                ((border_col_a >> 16) & 0xFFu) / 255.0,
                ((border_col_a >> 8) & 0xFFu) / 255.0,
                (border_col_a & 0xFFu) / 255.0, border_alpha);
            cairo_pattern_add_color_stop_rgba(pat, 0.505,
                ((border_col_b >> 16) & 0xFFu) / 255.0,
                ((border_col_b >> 8) & 0xFFu) / 255.0,
                (border_col_b & 0xFFu) / 255.0, border_alpha);
            cairo_pattern_add_color_stop_rgba(pat, 1.0,
                ((border_col_b >> 16) & 0xFFu) / 255.0,
                ((border_col_b >> 8) & 0xFFu) / 255.0,
                (border_col_b & 0xFFu) / 255.0, border_alpha);
          } else if (style == MODERNWM_BORDER_BEVEL) {
            uint32_t bl = mix_argb(border_col_a, 0xFFFFFFFFu, lit_active ? 0.36 : 0.14);
            uint32_t bs = mix_argb(border_col_b, 0xFF05060Au, lit_active ? 0.50 : 0.62);
            cairo_add_hsl_linear_stops(pat, bl, bs, border_alpha);
          } else if (style == MODERNWM_BORDER_CHROMATIC_GRADIENT) {
            uint32_t mid = hsv_to_argb_u32((double)angle_deg + 140.0, lit_active ? 0.92 : 0.52,
                                           lit_active ? 0.98 : 0.62);
            cairo_pattern_add_color_stop_rgba(pat, 0.0,
                ((border_col_a >> 16) & 0xFFu) / 255.0,
                ((border_col_a >> 8) & 0xFFu) / 255.0,
                (border_col_a & 0xFFu) / 255.0, border_alpha);
            cairo_pattern_add_color_stop_rgba(pat, 0.5,
                ((mid >> 16) & 0xFFu) / 255.0,
                ((mid >> 8) & 0xFFu) / 255.0,
                (mid & 0xFFu) / 255.0, border_alpha);
            cairo_pattern_add_color_stop_rgba(pat, 1.0,
                ((border_col_b >> 16) & 0xFFu) / 255.0,
                ((border_col_b >> 8) & 0xFFu) / 255.0,
                (border_col_b & 0xFFu) / 255.0, border_alpha);
          } else if (style == MODERNWM_BORDER_NEON_GLOW) {
            uint32_t hot_a = lit_active ? mix_argb(border_col_a, 0xFFFFFFFFu, 0.25) : border_col_a;
            uint32_t hot_b = lit_active ? mix_argb(border_col_b, 0xFFFFFFFFu, 0.25) : border_col_b;
            cairo_add_hsl_linear_stops(pat, hot_a, hot_b, border_alpha);
          } else {
            cairo_add_hsl_linear_stops(pat, border_col_a, border_col_b, border_alpha);
          }
          cairo_set_source(cr, pat);
          cairo_stroke(cr);
          cairo_pattern_destroy(pat);
        }
      } else {
        cairo_new_path(cr);
      }

      cairo_destroy(cr);
      cairo_surface_flush(surf);
      cairo_surface_destroy(surf);
      (void)premul;
      return;
    }
    cairo_surface_destroy(surf);
  }
#endif

  int x0 = rx - 1;
  int y0 = ry - 1;
  int x1 = rx + rw + 1;
  int y1 = ry + rh + 1;
  if (x0 < 0) x0 = 0;
  if (y0 < 0) y0 = 0;
  if (x1 > dst_w) x1 = dst_w;
  if (y1 > dst_h) y1 = dst_h;
  double r = (double)(radius < 0 ? 0 : radius);
  double max_r = fmin((double)rw, (double)rh) * 0.5;
  if (r > max_r) r = max_r;
  double b = (double)(border_sz < 0 ? 0 : border_sz);
  double inv_w = rw > 1 ? 1.0 / (double)(rw - 1) : 0.0;
  double inv_h = rh > 1 ? 1.0 / (double)(rh - 1) : 0.0;
  double cx = (double)rx + (double)rw * 0.5;
  double cy = (double)ry + (double)rh * 0.5;
  uint32_t bevel_lit = (style == MODERNWM_BORDER_BEVEL)
                           ? mix_argb(border_col_a, 0xFFFFFFFFu, lit_active ? 0.38 : 0.16)
                           : border_col_a;
  uint32_t bevel_shade = (style == MODERNWM_BORDER_BEVEL)
                             ? mix_argb(border_col_b, 0xFF05060Au, lit_active ? 0.52 : 0.65)
                             : border_col_b;

  bool border_only = (fill_alpha <= 0.005 && b > 0.0);
  int skip_x0 = rx + (int)ceil(fmax(r, b)) + 2;
  int skip_x1 = rx + rw - (int)ceil(fmax(r, b)) - 2;
  int skip_y0 = ry + (int)ceil(fmax(r, b)) + 2;
  int skip_y1 = ry + rh - (int)ceil(fmax(r, b)) - 2;
  bool can_skip_inner = border_only && (skip_x1 > skip_x0) && (skip_y1 > skip_y0);

  for (int y = y0; y < y1; y++) {
    double py = (double)y + 0.5;
    double ty = (double)(y - ry) * inv_h;
    if (ty < 0.0) ty = 0.0;
    if (ty > 1.0) ty = 1.0;
    bool in_skip_y = can_skip_inner && (y >= skip_y0 && y < skip_y1);
    for (int x = x0; x < x1; x++) {
      if (in_skip_y && x == skip_x0) {
        x = skip_x1 - 1;
        continue;
      }
      double px = (double)x + 0.5;
      double d = rounded_rect_sdf(px, py, (double)rx, (double)ry,
                                  (double)rw, (double)rh, r);
      if (d >= 0.5) continue;
      double outer_cov = (d <= -0.5) ? 1.0 : (0.5 - d);
      if (outer_cov <= 0.005) continue;

      double inner_cov = 0.0;
      if (b > 0.0 && border_alpha > 0.01 && d > -b - 0.5) {
        inner_cov = (d >= -b + 0.5) ? 1.0 : (d + b + 0.5);
        if (inner_cov < 0.0) inner_cov = 0.0;
        if (inner_cov > 1.0) inner_cov = 1.0;
      }

      if (fill_alpha > 0.01 && inner_cov < 0.995) {
        double f_cov = outer_cov * (1.0 - inner_cov) * fill_alpha;
        if (f_cov > 0.005) {
          if (premul) blend_pixel_premul(dst, dst_w, dst_h, x, y, fill_col, f_cov);
          else blend_pixel_opaque(dst, dst_w, dst_h, x, y, fill_col, f_cov);
        }
      }

      if (inner_cov > 0.005) {
        uint32_t bcol;
        if (style == MODERNWM_BORDER_SOLID) {
          bcol = border_col_a;
        } else if (style == MODERNWM_BORDER_CHROMATIC_RING) {
          double theta = atan2(py - cy, px - cx) * (180.0 / 3.14159265358979323846);
          bcol = hsv_to_argb_u32(theta + (double)angle_deg,
                                 lit_active ? 0.94 : 0.48,
                                 lit_active ? 1.00 : 0.58);
        } else if (style == MODERNWM_BORDER_DOUBLE_FRAME) {
          bcol = (d >= -(b * 0.5)) ? border_col_a : border_col_b;
        } else {
          double tx = (double)(x - rx) * inv_w;
          if (tx < 0.0) tx = 0.0;
          if (tx > 1.0) tx = 1.0;
          double grad_t = 0.5 + (tx - 0.5) * dx_ang + (ty - 0.5) * dy_ang;
          if (grad_t < 0.0) grad_t = 0.0;
          if (grad_t > 1.0) grad_t = 1.0;
          if (style == MODERNWM_BORDER_DUAL_SPLIT) {
            bcol = (grad_t < 0.5) ? border_col_a : border_col_b;
          } else if (style == MODERNWM_BORDER_BEVEL) {
            bcol = (grad_t < 0.5) ? bevel_lit : bevel_shade;
          } else if (style == MODERNWM_BORDER_CHROMATIC_GRADIENT) {
            uint32_t mid = hsv_to_argb_u32((double)angle_deg + 140.0,
                                           lit_active ? 0.92 : 0.52,
                                           lit_active ? 0.98 : 0.62);
            bcol = (grad_t < 0.5)
                       ? mix_argb_smooth(border_col_a, mid, grad_t * 2.0)
                       : mix_argb_smooth(mid, border_col_b, (grad_t - 0.5) * 2.0);
          } else {
            bcol = mix_argb_smooth(border_col_a, border_col_b, grad_t);
          }
        }
        double b_cov = outer_cov * inner_cov * border_alpha;
        if (b_cov > 0.005) {
          if (premul) blend_pixel_premul(dst, dst_w, dst_h, x, y, bcol, b_cov);
          else blend_pixel_opaque(dst, dst_w, dst_h, x, y, bcol, b_cov);
        }
      }
    }
  }
}

static void draw_styled_rounded_rect(uint32_t *dst, int dst_w, int dst_h,
                                     int rx, int ry, int rw, int rh, int radius,
                                     uint32_t fill_col, double fill_alpha,
                                     int border_sz, enum modernwm_border_style style,
                                     bool lit_active, uint32_t border_col_a,
                                     uint32_t border_col_b, double border_alpha,
                                     bool premul) {
  draw_styled_rounded_rect_ex(dst, dst_w, dst_h, rx, ry, rw, rh, radius,
                              fill_col, fill_alpha, border_sz, style, g_border_angle_deg,
                              lit_active, border_col_a, border_col_b,
                              border_alpha, premul);
}

static void box_blur_argb(uint32_t *pix, uint32_t *tmp, int w, int h, int radius) {
  if (radius <= 0 || w <= 1 || h <= 1) return;
  if (radius > 16) radius = 16;
  int win = radius * 2 + 1;

  for (int y = 0; y < h; y++) {
    int sr = 0, sg = 0, sb = 0;
    for (int kx = -radius; kx <= radius; kx++) {
      int sx = kx < 0 ? 0 : (kx >= w ? w - 1 : kx);
      uint32_t c = pix[(size_t)y * (size_t)w + (size_t)sx];
      sr += (c >> 16) & 0xFF;
      sg += (c >> 8) & 0xFF;
      sb += c & 0xFF;
    }
    for (int x = 0; x < w; x++) {
      tmp[(size_t)y * (size_t)w + (size_t)x] =
          make_argb(0xFF, (uint8_t)(sr / win), (uint8_t)(sg / win), (uint8_t)(sb / win));
      int rem = x - radius;
      int add = x + radius + 1;
      if (rem < 0) rem = 0;
      if (add >= w) add = w - 1;
      uint32_t c_rem = pix[(size_t)y * (size_t)w + (size_t)rem];
      uint32_t c_add = pix[(size_t)y * (size_t)w + (size_t)add];
      sr += ((c_add >> 16) & 0xFF) - ((c_rem >> 16) & 0xFF);
      sg += ((c_add >> 8) & 0xFF) - ((c_rem >> 8) & 0xFF);
      sb += (c_add & 0xFF) - (c_rem & 0xFF);
    }
  }

  for (int x = 0; x < w; x++) {
    int sr = 0, sg = 0, sb = 0;
    for (int ky = -radius; ky <= radius; ky++) {
      int sy = ky < 0 ? 0 : (ky >= h ? h - 1 : ky);
      uint32_t c = tmp[(size_t)sy * (size_t)w + (size_t)x];
      sr += (c >> 16) & 0xFF;
      sg += (c >> 8) & 0xFF;
      sb += c & 0xFF;
    }
    for (int y = 0; y < h; y++) {
      pix[(size_t)y * (size_t)w + (size_t)x] =
          make_argb(0xFF, (uint8_t)(sr / win), (uint8_t)(sg / win), (uint8_t)(sb / win));
      int rem = y - radius;
      int add = y + radius + 1;
      if (rem < 0) rem = 0;
      if (add >= h) add = h - 1;
      uint32_t c_rem = tmp[(size_t)rem * (size_t)w + (size_t)x];
      uint32_t c_add = tmp[(size_t)add * (size_t)w + (size_t)x];
      sr += ((c_add >> 16) & 0xFF) - ((c_rem >> 16) & 0xFF);
      sg += ((c_add >> 8) & 0xFF) - ((c_rem >> 8) & 0xFF);
      sb += (c_add & 0xFF) - (c_rem & 0xFF);
    }
  }
}



/* ---------------- Compact 5x7 Pixel Bitmap Font ---------------- */

static const uint8_t *glyph_5x7(char ch) {
  unsigned char uc = (unsigned char)toupper((unsigned char)ch);
  static const uint8_t GL_SPACE[7] = {0,0,0,0,0,0,0};
  static const uint8_t GL_A[7] = {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11};
  static const uint8_t GL_B[7] = {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E};
  static const uint8_t GL_C[7] = {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
  static const uint8_t GL_D[7] = {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C};
  static const uint8_t GL_E[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
  static const uint8_t GL_F[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
  static const uint8_t GL_G[7] = {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F};
  static const uint8_t GL_H[7] = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
  static const uint8_t GL_I[7] = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
  static const uint8_t GL_J[7] = {0x07,0x02,0x02,0x02,0x12,0x12,0x0C};
  static const uint8_t GL_K[7] = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
  static const uint8_t GL_L[7] = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
  static const uint8_t GL_M[7] = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
  static const uint8_t GL_N[7] = {0x11,0x19,0x15,0x13,0x11,0x11,0x11};
  static const uint8_t GL_O[7] = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
  static const uint8_t GL_P[7] = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
  static const uint8_t GL_Q[7] = {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D};
  static const uint8_t GL_R[7] = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
  static const uint8_t GL_S[7] = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
  static const uint8_t GL_T[7] = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
  static const uint8_t GL_U[7] = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
  static const uint8_t GL_V[7] = {0x11,0x11,0x11,0x11,0x11,0x0A,0x04};
  static const uint8_t GL_W[7] = {0x11,0x11,0x11,0x15,0x15,0x1B,0x11};
  static const uint8_t GL_X[7] = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
  static const uint8_t GL_Y[7] = {0x11,0x11,0x0A,0x04,0x04,0x04,0x04};
  static const uint8_t GL_Z[7] = {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F};
  static const uint8_t GL_0[7] = {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E};
  static const uint8_t GL_1[7] = {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E};
  static const uint8_t GL_2[7] = {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F};
  static const uint8_t GL_3[7] = {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E};
  static const uint8_t GL_4[7] = {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02};
  static const uint8_t GL_5[7] = {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E};
  static const uint8_t GL_6[7] = {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E};
  static const uint8_t GL_7[7] = {0x1F,0x01,0x02,0x04,0x08,0x08,0x08};
  static const uint8_t GL_8[7] = {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E};
  static const uint8_t GL_9[7] = {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C};
  static const uint8_t GL_DOT[7]   = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
  static const uint8_t GL_COLON[7] = {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00};
  static const uint8_t GL_DASH[7]  = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
  static const uint8_t GL_PLUS[7]  = {0x00,0x04,0x04,0x1F,0x04,0x04,0x00};
  static const uint8_t GL_SLASH[7] = {0x01,0x02,0x02,0x04,0x08,0x08,0x10};
  static const uint8_t GL_LBR[7]   = {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E};
  static const uint8_t GL_RBR[7]   = {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E};
  static const uint8_t GL_PIPE[7]  = {0x04,0x04,0x04,0x04,0x04,0x04,0x04};
  static const uint8_t GL_MIDOT[7] = {0x00,0x00,0x00,0x04,0x00,0x00,0x00};
  static const uint8_t GL_AMP[7]   = {0x0C,0x12,0x14,0x08,0x15,0x12,0x0D};
  static const uint8_t GL_US[7]    = {0x00,0x00,0x00,0x00,0x00,0x00,0x1F};
  static const uint8_t GL_COMMA[7] = {0x00,0x00,0x00,0x00,0x0C,0x04,0x08};
  static const uint8_t GL_BANG[7]  = {0x04,0x04,0x04,0x04,0x00,0x04,0x04};
  static const uint8_t GL_QMARK[7] = {0x0E,0x11,0x01,0x02,0x04,0x00,0x04};
  static const uint8_t GL_LPAR[7]  = {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
  static const uint8_t GL_RPAR[7]  = {0x08,0x04,0x02,0x02,0x02,0x04,0x08};
  static const uint8_t GL_HASH[7]  = {0x0A,0x1F,0x0A,0x0A,0x1F,0x0A,0x00};
  static const uint8_t GL_EQ[7]    = {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00};
  static const uint8_t GL_APOS[7]  = {0x04,0x04,0x08,0x00,0x00,0x00,0x00};
  static const uint8_t GL_DQUOT[7] = {0x0A,0x0A,0x14,0x00,0x00,0x00,0x00};
  static const uint8_t GL_PCT[7]   = {0x19,0x1A,0x02,0x04,0x08,0x0B,0x13};
  static const uint8_t GL_TILDE[7] = {0x00,0x00,0x08,0x15,0x02,0x00,0x00};
  static const uint8_t GL_AT[7]    = {0x0E,0x11,0x17,0x15,0x17,0x10,0x0E};
  static const uint8_t GL_LT[7]    = {0x02,0x04,0x08,0x10,0x08,0x04,0x02};
  static const uint8_t GL_GT[7]    = {0x08,0x04,0x02,0x01,0x02,0x04,0x08};

  if (uc >= 'A' && uc <= 'Z') {
    static const uint8_t *alpha[26] = {
        GL_A,GL_B,GL_C,GL_D,GL_E,GL_F,GL_G,GL_H,GL_I,GL_J,GL_K,GL_L,GL_M,
        GL_N,GL_O,GL_P,GL_Q,GL_R,GL_S,GL_T,GL_U,GL_V,GL_W,GL_X,GL_Y,GL_Z};
    return alpha[uc - 'A'];
  }
  if (uc >= '0' && uc <= '9') {
    static const uint8_t *digits[10] = {
        GL_0,GL_1,GL_2,GL_3,GL_4,GL_5,GL_6,GL_7,GL_8,GL_9};
    return digits[uc - '0'];
  }
  switch (uc) {
    case '.': return GL_DOT;
    case ',': return GL_COMMA;
    case ':': return GL_COLON;
    case '-': return GL_DASH;
    case '+': return GL_PLUS;
    case '/': return GL_SLASH;
    case '[': return GL_LBR;
    case ']': return GL_RBR;
    case '(': return GL_LPAR;
    case ')': return GL_RPAR;
    case '|': return GL_PIPE;
    case '*': return GL_MIDOT;
    case '&': return GL_AMP;
    case '_': return GL_US;
    case '!': return GL_BANG;
    case '?': return GL_QMARK;
    case '#': return GL_HASH;
    case '=': return GL_EQ;
    case '\'': return GL_APOS;
    case '"': return GL_DQUOT;
    case '%': return GL_PCT;
    case '~': return GL_TILDE;
    case '@': return GL_AT;
    case '<': return GL_LT;
    case '>': return GL_GT;
    default:  return GL_SPACE;
  }
}

static struct modernwm_icon_atlas_masks g_icon_atlas = {0};

static void draw_modernwm_icon(uint32_t *dst, int w, int h, int cx, int cy,
                             enum modernwm_icon_kind kind,
                             uint32_t fg, uint32_t hi,
                             double alpha, bool premul) {
  if (!dst || w <= 0 || h <= 0) return;
  if ((unsigned)kind >= MODERNWM_ICON_COUNT) kind = ICON_ROCKET;
  modernwm_ensure_icon_atlas(&g_icon_atlas);

  int x0 = cx - 8;
  int y0 = cy - 8;
  uint32_t cut_col = mix_argb(PAL_VOID, fg, 0.22);
  for (int r = 0; r < 16; r++) {
    int py = y0 + r;
    if ((unsigned)py >= (unsigned)h) continue;
    uint16_t pm = g_icon_atlas.primary[kind][r];
    uint16_t hm = g_icon_atlas.highlight[kind][r];
    uint16_t cm = g_icon_atlas.cutout[kind][r];
    if ((pm | hm | cm) == 0) continue;
    for (int c = 0; c < 16; c++) {
      int px_x = x0 + c;
      if ((unsigned)px_x >= (unsigned)w) continue;
      uint16_t bit = (uint16_t)(1u << (15 - c));
      uint32_t col = 0;
      double pix_a = alpha;
      if (pm & bit) {
        col = fg;
      } else if (hm & bit) {
        col = hi;
      } else if (cm & bit) {
        col = cut_col;
        pix_a = alpha * 0.22;
      } else {
        continue;
      }
      if (premul) blend_pixel_premul(dst, w, h, px_x, py, col, pix_a);
      else blend_pixel_opaque(dst, w, h, px_x, py, col, pix_a);
    }
  }
}

#ifdef MODERNWM_HAS_CAIRO_PANGO
static PangoFontDescription *get_cached_font_desc(int scale, bool bold) {
  static PangoFontDescription *descs[4][2] = {{NULL, NULL}};
  int slot = scale >= 2 ? 1 : (scale == 0 ? 0 : 2);
  if (scale < 0) slot = 3;
  int b = bold ? 1 : 0;
  if (!descs[slot][b]) {
    const char *spec = "JetBrains Mono, Monospace 8.5";
    if (slot == 1) spec = bold ? "JetBrains Mono, Monospace Bold 12" : "JetBrains Mono, Monospace 12";
    else if (slot == 0) spec = bold ? "JetBrains Mono, Monospace Bold 7.8" : "JetBrains Mono, Monospace 7.8";
    else if (slot == 3) spec = bold ? "JetBrains Mono, Monospace Bold 10" : "JetBrains Mono, Monospace 10";
    else spec = bold ? "JetBrains Mono, Monospace Bold 8.6" : "JetBrains Mono, Monospace 8.6";
    descs[slot][b] = pango_font_description_from_string(spec);
  }
  return descs[slot][b];
}

static int text_width_px(const char *s, int scale);

/* Bitmap glyph fallback used when Cairo/Pango is unavailable or fails at runtime. */
static void bitmap_render_text(uint32_t *dst, int w, int h, int x, int y,
                               const char *s, int scale, uint32_t fg,
                               double alpha, bool outline, bool centered,
                               bool vcenter, bool premul) {
  if (!s || !s[0]) return;
  int eff = scale < 1 ? 1 : scale;
  int total_w = text_width_px(s, eff);
  int start_x = centered ? x - total_w / 2 : x;
  int draw_y = vcenter ? (y - (7 * eff) / 2) : y;
  if (outline) {
    for (int oy = -1; oy <= 1; oy++)
      for (int ox = -1; ox <= 1; ox++) {
        if (ox == 0 && oy == 0) continue;
        int cx = start_x + ox, cy = draw_y + oy;
        for (const char *p = s; *p; p++) {
          const uint8_t *g = glyph_5x7(*p);
          for (int row = 0; row < 7; row++)
            for (int col = 0; col < 5; col++)
              if (g[row] & (1u << (4 - col)))
                fill_rect(dst, w, h, cx + col * eff, cy + row * eff, eff, eff, PAL_VOID, alpha * 0.9, premul);
          cx += 6 * eff;
        }
      }
  }
  int cx = start_x;
  for (const char *p = s; *p; p++) {
    const uint8_t *g = glyph_5x7(*p);
    for (int row = 0; row < 7; row++)
      for (int col = 0; col < 5; col++)
        if (g[row] & (1u << (4 - col)))
          fill_rect(dst, w, h, cx + col * eff, draw_y + row * eff, eff, eff, fg, alpha, premul);
    cx += 6 * eff;
  }
}

static void pango_render_text(uint32_t *dst, int w, int h, int x, int y,
                              const char *s, int scale, uint32_t fg,
                              double alpha, bool outline, bool centered,
                              bool vcenter, bool bold) {
  cairo_surface_t *surf = cairo_image_surface_create_for_data(
      (unsigned char *)dst, CAIRO_FORMAT_ARGB32, w, h, w * 4);
  if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(surf);
    return;
  }
  cairo_t *cr = cairo_create(surf);
  if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
    /* runtime fallback to bitmap font */
    if (cr) cairo_destroy(cr);
    cairo_surface_destroy(surf);
    bitmap_render_text(dst, w, h, x, y, s, scale, fg, alpha, outline, centered, vcenter, false);
    return;
  }
  PangoLayout *layout = pango_cairo_create_layout(cr);
  if (!layout) {
    cairo_destroy(cr);
    cairo_surface_destroy(surf);
    bitmap_render_text(dst, w, h, x, y, s, scale, fg, alpha, outline, centered, vcenter, false);
    return;
  }
  pango_layout_set_font_description(layout, get_cached_font_desc(scale, bold));
  pango_layout_set_text(layout, s, -1);

  int pw = 0, ph = 0;
  pango_layout_get_pixel_size(layout, &pw, &ph);
  double start_x = centered ? (double)x - pw * 0.5 : (double)x;
  double start_y = vcenter ? ((double)y - ph * 0.5) : (double)y;

  if (outline) {
    cairo_save(cr);
    cairo_move_to(cr, start_x, start_y);
    pango_cairo_layout_path(cr, layout);
    cairo_set_argb(cr, PAL_VOID, alpha * 0.88);
    cairo_set_line_width(cr, scale >= 2 ? 3.2 : 2.5);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_stroke(cr);
    cairo_restore(cr);
  }

  cairo_set_argb(cr, fg, alpha);
  cairo_move_to(cr, start_x, start_y);
  pango_cairo_show_layout(cr, layout);

  g_object_unref(layout);
  cairo_destroy(cr);
  cairo_surface_flush(surf);
  cairo_surface_destroy(surf);
}

static int pango_measure_text(const char *s, int scale, bool bold) {
  static cairo_surface_t *m_surf = NULL;
  static cairo_t *m_cr = NULL;
  static PangoLayout *m_layout = NULL;
  if (!m_layout) {
    /* (Re)build measurement context; only publish after full success. */
    if (m_cr) { cairo_destroy(m_cr); m_cr = NULL; }
    if (m_surf) { cairo_surface_destroy(m_surf); m_surf = NULL; }
    m_surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 4, 4);
    cairo_t *tcr = NULL;
    PangoLayout *tlayout = NULL;
    if (cairo_surface_status(m_surf) != CAIRO_STATUS_SUCCESS ||
        (tcr = cairo_create(m_surf)) == NULL ||
        cairo_status(tcr) != CAIRO_STATUS_SUCCESS ||
        (tlayout = pango_cairo_create_layout(tcr)) == NULL) {
      /* measuring unavailable; bitmap width estimate fallback */
      if (tlayout) g_object_unref(tlayout);
      if (tcr) cairo_destroy(tcr);
      if (m_surf) { cairo_surface_destroy(m_surf); m_surf = NULL; }
      int eff = scale < 1 ? 1 : scale;
      return text_width_px(s, eff);
    }
    m_cr = tcr;
    m_layout = tlayout;
  }
  pango_layout_set_font_description(m_layout, get_cached_font_desc(scale, bold));
  pango_layout_set_text(m_layout, s, -1);
  int pw = 0, ph = 0;
  pango_layout_get_pixel_size(m_layout, &pw, &ph);
  (void)ph;
  return pw;
}
#endif

static int text_width_px(const char *s, int scale) {
  if (!s || !s[0]) return 0;
#ifdef MODERNWM_HAS_CAIRO_PANGO
  return pango_measure_text(s, scale, true);
#else
  int len = (int)strlen(s);
  int eff = scale < 1 ? 1 : scale;
  return len * 6 * eff - eff;
#endif
}

static void draw_text_vcentered(uint32_t *dst, int w, int h, int x, int y,
                                const char *s, int scale, uint32_t fg,
                                double alpha, bool outline, bool centered,
                                bool vcenter, bool bold, bool premul) {
  if (!s || !s[0]) return;
#ifdef MODERNWM_HAS_CAIRO_PANGO
  (void)premul;
  (void)glyph_5x7;
  pango_render_text(dst, w, h, x, y, s, scale, fg, alpha, outline, centered, vcenter, bold);
#else
  (void)bold;
  int eff = scale < 1 ? 1 : scale;
  int total_w = text_width_px(s, eff);
  int start_x = centered ? x - total_w / 2 : x;
  int draw_y = vcenter ? (y - (7 * eff) / 2) : y;

  if (outline) {
    for (int oy = -1; oy <= 1; oy++) {
      for (int ox = -1; ox <= 1; ox++) {
        if (ox == 0 && oy == 0) continue;
        int cx = start_x + ox;
        int cy = draw_y + oy;
        for (const char *p = s; *p; p++) {
          const uint8_t *g = glyph_5x7(*p);
          for (int row = 0; row < 7; row++) {
            uint8_t bits = g[row];
            for (int col = 0; col < 5; col++) {
              if (bits & (1u << (4 - col))) {
                fill_rect(dst, w, h, cx + col * eff, cy + row * eff,
                          eff, eff, PAL_VOID, alpha * 0.9, premul);
              }
            }
          }
          cx += 6 * eff;
        }
      }
    }
  }

  int cx = start_x;
  for (const char *p = s; *p; p++) {
    const uint8_t *g = glyph_5x7(*p);
    for (int row = 0; row < 7; row++) {
      uint8_t bits = g[row];
      for (int col = 0; col < 5; col++) {
        if (bits & (1u << (4 - col))) {
          fill_rect(dst, w, h, cx + col * eff, draw_y + row * eff,
                    eff, eff, fg, alpha, premul);
        }
      }
    }
    cx += 6 * eff;
  }
#endif
}

static void draw_text(uint32_t *dst, int w, int h, int x, int y, const char *s,
                      int scale, uint32_t fg, double alpha, bool outline,
                      bool centered, bool premul) {
  draw_text_vcentered(dst, w, h, x, y, s, scale, fg, alpha, outline, centered, false, true, premul);
}

/* ---------------- Double-Buffered wlr_buffer Slab Pool ---------------- */

static void canvas_buffer_destroy(struct wlr_buffer *buffer) {
  struct modernwm_canvas_buffer *buf = wl_container_of(buffer, buf, base);
  if (buf->pool && buf->pool->width == buf->width && buf->pool->height == buf->height &&
      buf->pool->count < MODERNWM_SLAB_POOL_CAP) {
    buf->pool->slabs[buf->pool->count++] = buf->pixels;
  } else {
    free(buf->pixels);
  }
  free(buf);
}

static bool canvas_buffer_begin_data_ptr(struct wlr_buffer *buffer, uint32_t flags,
                                         void **data, uint32_t *format, size_t *stride) {
  (void)flags;
  struct modernwm_canvas_buffer *buf = wl_container_of(buffer, buf, base);
  *data = buf->pixels;
  *format = DRM_FORMAT_ARGB8888;
  *stride = buf->stride;
  return true;
}

static void canvas_buffer_end_data_ptr(struct wlr_buffer *buffer) {
  (void)buffer;
}

static const struct wlr_buffer_impl canvas_buffer_impl = {
    .destroy = canvas_buffer_destroy,
    .begin_data_ptr_access = canvas_buffer_begin_data_ptr,
    .end_data_ptr_access = canvas_buffer_end_data_ptr,
};

static struct modernwm_canvas_buffer *acquire_canvas_buffer(struct modernwm_slab_pool *pool,
                                                          int width, int height,
                                                          bool clear_zero) {
  if (width < 1) width = 1;
  if (height < 1) height = 1;
  /* bound total pixels to avoid size_t overflow / OOM */
  if ((size_t)width > SIZE_MAX / 4u / (size_t)height) return NULL;
  if ((size_t)width * (size_t)height > (SIZE_MAX / 4u)) return NULL;
  if (pool->width != width || pool->height != height) {
    for (int i = 0; i < pool->count; i++) {
      free(pool->slabs[i]);
      pool->slabs[i] = NULL;
    }
    pool->count = 0;
    pool->width = width;
    pool->height = height;
  }

  struct modernwm_canvas_buffer *buf = calloc(1, sizeof(*buf));
  if (!buf) return NULL;
  buf->width = width;
  buf->height = height;
  buf->stride = (size_t)width * 4u;
  buf->pool = pool;

  if (pool->count > 0) {
    buf->pixels = pool->slabs[--pool->count];
  } else {
    buf->pixels = malloc(buf->stride * (size_t)height);
  }
  if (!buf->pixels) {
    free(buf);
    return NULL;
  }
  if (clear_zero) {
    memset(buf->pixels, 0, buf->stride * (size_t)height);
  }

  wlr_buffer_init(&buf->base, &canvas_buffer_impl, width, height);
  return buf;
}

void modernwm_slab_pool_destroy(struct modernwm_slab_pool *pool) {
  for (int i = 0; i < pool->count; i++) {
    free(pool->slabs[i]);
    pool->slabs[i] = NULL;
  }
  pool->count = 0;
}

/* ---------------- Built-in Wallpaper Engine ---------------- */

void modernwm_render_init(struct modernwm_server *server) {
  if (!server) return;
  server->wallpaper_dirty = true;
}

void modernwm_wallpaper_free(struct modernwm_server *server) {
  if (!server) return;
  free(server->wallpaper_src_pixels);
  server->wallpaper_src_pixels = NULL;
  server->wallpaper_src_w = 0;
  server->wallpaper_src_h = 0;
  server->wallpaper_src_valid = false;
  server->wallpaper_loaded_path[0] = '\0';

  free(server->wallpaper_out_pixels);
  server->wallpaper_out_pixels = NULL;
  server->wallpaper_out_w = 0;
  server->wallpaper_out_h = 0;
}

static bool load_wallpaper_source(struct modernwm_server *server, const char *raw_path) {
  char resolved[512];
  resolved[0] = '\0';
  if (raw_path && raw_path[0]) {
    modernwm_expand_user_path(raw_path, resolved, sizeof(resolved));
  }

  if (resolved[0] == '\0') {
    free(server->wallpaper_src_pixels);
    server->wallpaper_src_pixels = NULL;
    server->wallpaper_src_w = 0;
    server->wallpaper_src_h = 0;
    server->wallpaper_src_valid = false;
    server->wallpaper_loaded_path[0] = '\0';
    return false;
  }

  if (server->wallpaper_loaded_path[0] &&
      strcmp(server->wallpaper_loaded_path, resolved) == 0) {
    return server->wallpaper_src_valid;
  }

  free(server->wallpaper_src_pixels);
  server->wallpaper_src_pixels = NULL;
  server->wallpaper_src_w = 0;
  server->wallpaper_src_h = 0;
  server->wallpaper_src_valid = false;
  modernwm_safe_copy(server->wallpaper_loaded_path, sizeof(server->wallpaper_loaded_path), resolved);

  if (access(resolved, R_OK) != 0) {
    return false;
  }

  uint32_t *pix = NULL;
  int sw = 0, sh = 0;
  if (modernwm_img_load_argb(resolved, &pix, &sw, &sh) && sw > 0 && sh > 0) {
    server->wallpaper_src_pixels = pix;
    server->wallpaper_src_w = sw;
    server->wallpaper_src_h = sh;
    server->wallpaper_src_valid = true;
    return true;
  }
  if (pix) free(pix);

  return false;
}

static inline uint32_t sample_bilinear_argb(const uint32_t *src, int sw, int sh,
                                            double u, double v, uint32_t bg_col) {
  if (u < 0.0) u = 0.0;
  if (v < 0.0) v = 0.0;
  double max_u = (double)(sw - 1);
  double max_v = (double)(sh - 1);
  if (u > max_u) u = max_u;
  if (v > max_v) v = max_v;

  int x0 = (int)u;
  int y0 = (int)v;
  int x1 = (x0 + 1 < sw) ? (x0 + 1) : x0;
  int y1 = (y0 + 1 < sh) ? (y0 + 1) : y0;
  double fx = u - (double)x0;
  double fy = v - (double)y0;
  double w00 = (1.0 - fx) * (1.0 - fy);
  double w10 = fx * (1.0 - fy);
  double w01 = (1.0 - fx) * fy;
  double w11 = fx * fy;

  uint32_t c00 = src[(size_t)y0 * (size_t)sw + (size_t)x0];
  uint32_t c10 = src[(size_t)y0 * (size_t)sw + (size_t)x1];
  uint32_t c01 = src[(size_t)y1 * (size_t)sw + (size_t)x0];
  uint32_t c11 = src[(size_t)y1 * (size_t)sw + (size_t)x1];

  double a = w00 * ((c00 >> 24) & 0xFFu) + w10 * ((c10 >> 24) & 0xFFu) +
             w01 * ((c01 >> 24) & 0xFFu) + w11 * ((c11 >> 24) & 0xFFu);
  double r = w00 * ((c00 >> 16) & 0xFFu) + w10 * ((c10 >> 16) & 0xFFu) +
             w01 * ((c01 >> 16) & 0xFFu) + w11 * ((c11 >> 16) & 0xFFu);
  double g = w00 * ((c00 >> 8) & 0xFFu) + w10 * ((c10 >> 8) & 0xFFu) +
             w01 * ((c01 >> 8) & 0xFFu) + w11 * ((c11 >> 8) & 0xFFu);
  double b = w00 * (c00 & 0xFFu) + w10 * (c10 & 0xFFu) +
             w01 * (c01 & 0xFFu) + w11 * (c11 & 0xFFu);

  if (a < 254.5) {
    double fa = a / 255.0;
    double inv = 1.0 - fa;
    r = r * fa + ((bg_col >> 16) & 0xFFu) * inv;
    g = g * fa + ((bg_col >> 8) & 0xFFu) * inv;
    b = b * fa + (bg_col & 0xFFu) * inv;
  }

  return make_argb(0xFFu,
                   (uint8_t)fmin(255.0, fmax(0.0, r + 0.5)),
                   (uint8_t)fmin(255.0, fmax(0.0, g + 0.5)),
                   (uint8_t)fmin(255.0, fmax(0.0, b + 0.5)));
}

static void render_wallpaper_pixels(struct modernwm_server *server, uint32_t *dst,
                                    int out_w, int out_h) {
  uint32_t c_void = pal_col(server->pal_void, PAL_VOID);
  uint32_t c_surface = pal_col(server->pal_surface, 0xFF242933u);
  uint32_t c_panel = pal_col(server->pal_panel, 0xFF2C323Eu);
  uint32_t bg_col = server->wallpaper_color ? (server->wallpaper_color | 0xFF000000u) : c_void;

  bool has_img = (server->wallpaper_mode != MODERNWM_WALLPAPER_SOLID) &&
                 load_wallpaper_source(server, server->wallpaper_path);

  if (!has_img) {
    if (server->wallpaper_color != 0 || server->wallpaper_mode == MODERNWM_WALLPAPER_SOLID) {
      size_t total = (size_t)out_w * (size_t)out_h;
      uint64_t fill64 = ((uint64_t)bg_col << 32) | (uint64_t)bg_col;
      uint64_t *dst64 = (uint64_t *)dst;
      size_t pairs = total >> 1;
      for (size_t i = 0; i < pairs; i++) dst64[i] = fill64;
      if (total & 1u) dst[total - 1u] = bg_col;
      return;
    }

    /* Clean default desktop backdrop when no wallpaper image is set yet */
    uint32_t top_col = mix_argb_smooth(c_void, c_surface, 0.58);
    uint32_t mid_col = mix_argb_smooth(c_void, c_panel, 0.24);
    double inv_h = (out_h > 1) ? (1.0 / (double)(out_h - 1)) : 0.0;
    double cx = out_w * 0.5;
    double cy = out_h * 0.44;
    double inv_rx = (out_w > 0) ? (1.0 / (out_w * 0.55)) : 1.0;
    double inv_ry = (out_h > 0) ? (1.0 / (out_h * 0.55)) : 1.0;

    for (int y = 0; y < out_h; y++) {
      double ty = (double)y * inv_h;
      uint32_t row_base = mix_argb_smooth(top_col, c_void, ty);
      double dy = ((double)y - cy) * inv_ry;
      double dy2 = dy * dy;
      uint32_t *drow = dst + (size_t)y * (size_t)out_w;
      for (int x = 0; x < out_w; x++) {
        double dx = ((double)x - cx) * inv_rx;
        double d2 = dx * dx + dy2;
        if (d2 < 1.0) {
          double glow = (1.0 - d2) * (1.0 - d2) * 0.42;
          drow[x] = mix_argb_smooth(row_base, mid_col, glow);
        } else {
          drow[x] = row_base;
        }
      }
    }
    return;
  }

  const uint32_t *src = server->wallpaper_src_pixels;
  int sw = server->wallpaper_src_w;
  int sh = server->wallpaper_src_h;
  ModernwmWallpaperMode mode = server->wallpaper_mode;
  if (!src || sw <= 0 || sh <= 0) {
    /* source invalid; solid background fallback, no div/mod by zero */
    size_t total = (size_t)out_w * (size_t)out_h;
    for (size_t i = 0; i < total; i++) dst[i] = bg_col;
    return;
  }

  if (mode == MODERNWM_WALLPAPER_TILE) {
    for (int y = 0; y < out_h; y++) {
      int sy = y % sh;
      const uint32_t *srow = src + (size_t)sy * (size_t)sw;
      uint32_t *drow = dst + (size_t)y * (size_t)out_w;
      for (int x = 0; x < out_w; x++) {
        uint32_t c = srow[x % sw];
        uint8_t a = (c >> 24) & 0xFFu;
        drow[x] = (a == 255u) ? c : mix_argb_smooth(bg_col, c | 0xFF000000u, (double)a / 255.0);
      }
    }
    return;
  }

  if (mode == MODERNWM_WALLPAPER_CENTER) {
    int ox = (out_w - sw) / 2;
    int oy = (out_h - sh) / 2;
    for (int y = 0; y < out_h; y++) {
      int sy = y - oy;
      uint32_t *drow = dst + (size_t)y * (size_t)out_w;
      if (sy < 0 || sy >= sh) {
        for (int x = 0; x < out_w; x++) drow[x] = bg_col;
        continue;
      }
      const uint32_t *srow = src + (size_t)sy * (size_t)sw;
      for (int x = 0; x < out_w; x++) {
        int sx = x - ox;
        if (sx < 0 || sx >= sw) {
          drow[x] = bg_col;
        } else {
          uint32_t c = srow[sx];
          uint8_t a = (c >> 24) & 0xFFu;
          drow[x] = (a == 255u) ? c : mix_argb_smooth(bg_col, c | 0xFF000000u, (double)a / 255.0);
        }
      }
    }
    return;
  }

  if (mode == MODERNWM_WALLPAPER_STRETCH) {
    double scale_x = (out_w > 1) ? ((double)(sw - 1) / (double)(out_w - 1)) : 0.0;
    double scale_y = (out_h > 1) ? ((double)(sh - 1) / (double)(out_h - 1)) : 0.0;
    for (int y = 0; y < out_h; y++) {
      double v = (double)y * scale_y;
      uint32_t *drow = dst + (size_t)y * (size_t)out_w;
      for (int x = 0; x < out_w; x++) {
        drow[x] = sample_bilinear_argb(src, sw, sh, (double)x * scale_x, v, bg_col);
      }
    }
    return;
  }

  if (mode == MODERNWM_WALLPAPER_FIT) {
    double sx = (double)out_w / (double)sw;
    double sy = (double)out_h / (double)sh;
    double scale = (sx < sy) ? sx : sy;
    int draw_w = (int)llround((double)sw * scale);
    int draw_h = (int)llround((double)sh * scale);
    if (draw_w < 1) draw_w = 1;
    if (draw_h < 1) draw_h = 1;
    int ox = (out_w - draw_w) / 2;
    int oy = (out_h - draw_h) / 2;
    double inv_scale = (scale > 1e-6) ? (1.0 / scale) : 1.0;

    for (int y = 0; y < out_h; y++) {
      uint32_t *drow = dst + (size_t)y * (size_t)out_w;
      if (y < oy || y >= oy + draw_h) {
        for (int x = 0; x < out_w; x++) drow[x] = bg_col;
        continue;
      }
      double v = ((double)(y - oy) + 0.5) * inv_scale - 0.5;
      for (int x = 0; x < out_w; x++) {
        if (x < ox || x >= ox + draw_w) {
          drow[x] = bg_col;
        } else {
          double u = ((double)(x - ox) + 0.5) * inv_scale - 0.5;
          drow[x] = sample_bilinear_argb(src, sw, sh, u, v, bg_col);
        }
      }
    }
    return;
  }

  /* Default: MODERNWM_WALLPAPER_FILL (aspect-preserving cover/crop) */
  double sx = (double)out_w / (double)sw;
  double sy = (double)out_h / (double)sh;
  double scale = (sx > sy) ? sx : sy;
  double inv_scale = (scale > 1e-6) ? (1.0 / scale) : 1.0;
  double vis_w = (double)out_w * inv_scale;
  double vis_h = (double)out_h * inv_scale;
  double off_u = ((double)sw - vis_w) * 0.5;
  double off_v = ((double)sh - vis_h) * 0.5;

  for (int y = 0; y < out_h; y++) {
    double v = off_v + ((double)y + 0.5) * inv_scale - 0.5;
    uint32_t *drow = dst + (size_t)y * (size_t)out_w;
    for (int x = 0; x < out_w; x++) {
      double u = off_u + ((double)x + 0.5) * inv_scale - 0.5;
      drow[x] = sample_bilinear_argb(src, sw, sh, u, v, bg_col);
    }
  }
}

void modernwm_render_wallpaper_frame(struct modernwm_server *server, int out_w, int out_h) {
  if (!server || !server->wallpaper_scene_buf || out_w <= 0 || out_h <= 0) return;

  struct modernwm_canvas_buffer *buf =
      acquire_canvas_buffer(&server->wallpaper_pool, out_w, out_h, false);
  if (!buf) return;

  render_wallpaper_pixels(server, buf->pixels, out_w, out_h);

  /* Cache rendered wallpaper pixels for crisp/blurred window FX compositing */
  size_t byte_sz = (size_t)out_w * (size_t)out_h * sizeof(uint32_t);
  if (server->wallpaper_out_w != out_w || server->wallpaper_out_h != out_h ||
      !server->wallpaper_out_pixels) {
    free(server->wallpaper_out_pixels);
    server->wallpaper_out_pixels = malloc(byte_sz);
    if (server->wallpaper_out_pixels) {
      server->wallpaper_out_w = out_w;
      server->wallpaper_out_h = out_h;
    } else {
      server->wallpaper_out_w = 0;
      server->wallpaper_out_h = 0;
    }
  }
  if (server->wallpaper_out_pixels) {
    memcpy(server->wallpaper_out_pixels, buf->pixels, byte_sz);
    server->wallpaper_blur_gen++;
  }

  apply_icc_color_transform(server, buf->pixels, out_w, out_h, false);
  wlr_scene_buffer_set_buffer(server->wallpaper_scene_buf, &buf->base);
  wlr_scene_buffer_set_dest_size(server->wallpaper_scene_buf, out_w, out_h);
  pixman_region32_t opaque;
  pixman_region32_init_rect(&opaque, 0, 0, out_w, out_h);
  wlr_scene_buffer_set_opaque_region(server->wallpaper_scene_buf, &opaque);
  pixman_region32_fini(&opaque);
  wlr_buffer_drop(&buf->base);
}

/* ---------------- Wallpaper-Backed Blurred Window FX, Rounded Borders & Shadows ---------------- */

static void blit_blurred_rounded_rect(uint32_t *dst, int out_w, int out_h,
                                      const uint32_t *qbuf, int qw, int qh,
                                      int rx, int ry, int rw, int rh, int radius) {
  if (rw <= 0 || rh <= 0 || !qbuf || qw <= 0 || qh <= 0) return;
  if (radius < 0) radius = 0;
  int max_r = (rw < rh ? rw : rh) / 2;
  if (radius > max_r) radius = max_r;

  int x0 = rx < 0 ? 0 : rx;
  int y0 = ry < 0 ? 0 : ry;
  int x1 = (rx + rw > out_w) ? out_w : (rx + rw);
  int y1 = (ry + rh > out_h) ? out_h : (ry + rh);
  double r_f = (double)radius;

  for (int y = y0; y < y1; y++) {
    int sy = (y * qh) / out_h;
    if (sy >= qh) sy = qh - 1;
    const uint32_t *srow = qbuf + (size_t)sy * (size_t)qw;
    uint32_t *drow = dst + (size_t)y * (size_t)out_w;
    double dy_in = (y - ry < radius)
                       ? (double)(radius - (y - ry))
                       : ((y >= ry + rh - radius) ? (double)(y - (ry + rh - radius) + 1) : 0.0);
    for (int x = x0; x < x1; x++) {
      if (radius > 0 && dy_in > 0.0) {
        double dx_in = (x - rx < radius)
                           ? (double)(radius - (x - rx))
                           : ((x >= rx + rw - radius) ? (double)(x - (rx + rw - radius) + 1) : 0.0);
        if (dx_in > 0.0 && hypot(dx_in, dy_in) > r_f + 0.5) {
          continue;
        }
      }
      int sx = (x * qw) / out_w;
      if (sx >= qw) sx = qw - 1;
      drow[x] = srow[sx];
    }
  }
}

static void overlay_clear_and_mask_corners(uint32_t *bpx, const uint32_t *bg_px,
                                           int out_w, int out_h,
                                           int tx, int ty, int tw, int th,
                                           int rounding) {
  if (!bpx || !bg_px || tw <= 0 || th <= 0) return;
  int x0 = tx < 0 ? 0 : tx;
  int y0 = ty < 0 ? 0 : ty;
  int x1 = (tx + tw) > out_w ? out_w : (tx + tw);
  int y1 = (ty + th) > out_h ? out_h : (ty + th);
  if (x0 >= x1 || y0 >= y1) return;

  int r = rounding < 0 ? 0 : rounding;
  int max_r = (tw < th ? tw : th) / 2;
  if (r > max_r) r = max_r;

  /* 1. Clear interior of this window in the overlay buffer so lower windows'
        borders cannot bleed over a raised/floating window above them. */
  int mid_y0 = ty + r;
  int mid_y1 = ty + th - r;
  if (mid_y0 < y0) mid_y0 = y0;
  if (mid_y1 > y1) mid_y1 = y1;
  for (int y = mid_y0; y < mid_y1; y++) {
    memset(&bpx[(size_t)y * (size_t)out_w + (size_t)x0], 0,
           (size_t)(x1 - x0) * sizeof(uint32_t));
  }
  if (r <= 0) return;

  /* 2. For the top and bottom corner bands, clear inside the rounded client
        interior and paint the exact crisp underlay (wallpaper + drop shadow)
        over the protruding 90-degree rectangular client corner triangles. */
  int bands[2][2] = {
    {y0, mid_y0 < y1 ? mid_y0 : y1},
    {mid_y1 > y0 ? mid_y1 : y0, y1},
  };
  int c_left_end = tx + r + 1;
  int c_right_start = tx + tw - r - 1;
  if (c_left_end > x1) c_left_end = x1;
  if (c_right_start < x0) c_right_start = x0;

  for (int b = 0; b < 2; b++) {
    for (int y = bands[b][0]; y < bands[b][1]; y++) {
      uint32_t *brow = &bpx[(size_t)y * (size_t)out_w];
      const uint32_t *srow = &bg_px[(size_t)y * (size_t)out_w];
      /* Fast-clear straight middle span between left and right corner arcs */
      if (c_right_start > c_left_end) {
        memset(&brow[c_left_end], 0,
               (size_t)(c_right_start - c_left_end) * sizeof(uint32_t));
      }
      double py = (double)y + 0.5;
      int spans[2][2] = {
        {x0, c_left_end},
        {c_right_start > c_left_end ? c_right_start : c_left_end, x1},
      };
      for (int s = 0; s < 2; s++) {
        for (int x = spans[s][0]; x < spans[s][1]; x++) {
          double px_c = (double)x + 0.5;
          double d = rounded_rect_sdf(px_c, py, (double)tx, (double)ty,
                                      (double)tw, (double)th, (double)r);
          if (d <= -0.5) {
            brow[x] = 0u;
          } else {
            double cov = (d >= 0.5) ? 1.0 : (d + 0.5);
            uint32_t bgc = srow[x];
            if (cov >= 0.995) {
              brow[x] = bgc | 0xFF000000u;
            } else {
              uint8_t a = (uint8_t)llround(cov * 255.0);
              uint8_t rr = (uint8_t)(((bgc >> 16) & 0xFFu) * a / 255u);
              uint8_t gg = (uint8_t)(((bgc >> 8) & 0xFFu) * a / 255u);
              uint8_t bb = (uint8_t)((bgc & 0xFFu) * a / 255u);
              brow[x] = make_argb(a, rr, gg, bb);
            }
          }
        }
      }
    }
  }
}

void modernwm_render_window_fx(struct modernwm_server *server, int out_x, int out_y, int out_w, int out_h) {
  if (!server->win_fx_scene_buf || out_w <= 0 || out_h <= 0) return;

  struct modernwm_canvas_buffer *buf =
      acquire_canvas_buffer(&server->win_fx_pool, out_w, out_h, false);
  if (!buf) return;

  struct modernwm_canvas_buffer *bbuf = NULL;
  uint32_t *bpx = NULL;
  if (server->win_border_scene_buf) {
    bbuf = acquire_canvas_buffer(&server->win_border_pool, out_w, out_h, true);
    if (bbuf) {
      bpx = bbuf->pixels;
    }
  }

  uint32_t c_void = pal_col(server->pal_void, PAL_VOID);
  uint32_t c_surface = pal_col(server->pal_surface, 0xFF242933u);
  uint32_t c_panel = pal_col(server->pal_panel, 0xFF2C323Eu);
  uint32_t c_border = pal_col(server->pal_border, PAL_BORDER);
  uint32_t c_accent = pal_col(server->pal_accent, PAL_ACCENT);
  uint32_t c_sec = pal_col(server->pal_secondary, PAL_SECONDARY);

  uint32_t *px = buf->pixels;

  /* Start from the crisp rendered wallpaper so gaps between tiled windows stay razor-sharp */
  if (server->wallpaper_out_pixels &&
      server->wallpaper_out_w == out_w && server->wallpaper_out_h == out_h) {
    memcpy(px, server->wallpaper_out_pixels, (size_t)out_w * (size_t)out_h * sizeof(uint32_t));
  } else {
    render_wallpaper_pixels(server, px, out_w, out_h);
  }

  bool any_blur = false;
  if (server->deco_blur_passes > 0 && server->deco_blur_size > 0) {
    for (int i = 0; i < server->visible_tile_count; i++) {
      if (server->visible_tiles[i].blur_enabled) {
        any_blur = true;
        break;
      }
    }
  }

  uint32_t *qbuf = NULL;
  int qw = 0, qh = 0;
  if (any_blur) {
    qw = out_w / 4;
    qh = out_h / 4;
    if (qw < 32) qw = 32;
    if (qh < 32) qh = 32;
    bool need_reblur = (server->win_fx_qw != qw || server->win_fx_qh != qh ||
                        !server->win_fx_qbuf || !server->win_fx_qtmp ||
                        server->win_fx_blur_gen != server->wallpaper_blur_gen ||
                        server->win_fx_blur_size != server->deco_blur_size ||
                        server->win_fx_blur_passes != server->deco_blur_passes);
    if (server->win_fx_qw != qw || server->win_fx_qh != qh ||
        !server->win_fx_qbuf || !server->win_fx_qtmp) {
      free(server->win_fx_qbuf);
      free(server->win_fx_qtmp);
      server->win_fx_qbuf = malloc((size_t)qw * (size_t)qh * sizeof(uint32_t));
      server->win_fx_qtmp = malloc((size_t)qw * (size_t)qh * sizeof(uint32_t));
      if (server->win_fx_qbuf && server->win_fx_qtmp) {
        server->win_fx_qw = qw;
        server->win_fx_qh = qh;
      } else {
        free(server->win_fx_qbuf);
        free(server->win_fx_qtmp);
        server->win_fx_qbuf = NULL;
        server->win_fx_qtmp = NULL;
        server->win_fx_qw = 0;
        server->win_fx_qh = 0;
      }
      need_reblur = true;
    }
    qbuf = server->win_fx_qbuf;
    uint32_t *qtmp = server->win_fx_qtmp;
    if (need_reblur && qbuf && qtmp) {
      for (int y = 0; y < qh; y++) {
        int sy = (y * out_h) / qh;
        if (sy >= out_h) sy = out_h - 1;
        const uint32_t *srow = px + (size_t)sy * (size_t)out_w;
        uint32_t *drow = qbuf + (size_t)y * (size_t)qw;
        for (int x = 0; x < qw; x++) {
          int sx = (x * out_w) / qw;
          if (sx >= out_w) sx = out_w - 1;
          drow[x] = srow[sx];
        }
      }
      int radius = server->deco_blur_size / 2;
      if (radius < 1) radius = 1;
      int passes = server->deco_blur_passes > 4 ? 4 : server->deco_blur_passes;
      for (int p = 0; p < passes; p++) {
        box_blur_argb(qbuf, qtmp, qw, qh, radius);
      }
      server->win_fx_blur_gen = server->wallpaper_blur_gen;
      server->win_fx_blur_size = server->deco_blur_size;
      server->win_fx_blur_passes = server->deco_blur_passes;
    }
  }

  /* Pass 1: Draw all soft drop shadows onto the underlay first so each window's
     outer corner mask captures the exact crisp wallpaper + drop shadow pixels. */
  for (int i = 0; i < server->visible_tile_count; i++) {
    const struct modernwm_tile_rect *t = &server->visible_tiles[i];
    /* Tiled windows get no exterior shadow: the halo extends past the tile
     * rect and would paint over the gaps_in strip shared with a neighbour. */
    if (t->w <= 4 || t->h <= 4 || !t->shadow_enabled || !t->floating) continue;
    int rounding = t->rounding < 0 ? 0 : (t->rounding > 28 ? 28 : t->rounding);
    int border_sz = t->border_size < 0 ? 0 : (t->border_size > 10 ? 10 : t->border_size);
    int outer_r = (rounding > 0) ? (rounding + border_sz) : 0;
    int tx = t->x - out_x;
    int ty = t->y - out_y;
    draw_rounded_rect(px, out_w, out_h,
                      tx - border_sz - 4, ty - border_sz - 2,
                      t->w + border_sz * 2 + 10, t->h + border_sz * 2 + 12,
                      outer_r + 4, 0xFF000000u, 0.34, 0, 0, 0.0, false);
  }

  /* Pass 2: Composite each window's blurred frosted backdrop into the underlay
     and render crisp concentric rounded borders + corner masks into the overlay
     buffer directly above client windows so square client corners never poke
     through or clip the outer border arc. */
  for (int i = 0; i < server->visible_tile_count; i++) {
    const struct modernwm_tile_rect *t = &server->visible_tiles[i];
    if (t->w <= 4 || t->h <= 4) continue;

    int rounding = t->rounding;
    if (rounding < 0) rounding = 0;
    if (rounding > 28) rounding = 28;
    int border_sz = t->border_size;
    if (border_sz < 0) border_sz = 0;
    if (border_sz > 10) border_sz = 10;
    /* gaps_in is the distance between tile rects, so a tiled border must be
     * drawn inside its tile rect; expanding it outward eats border_sz from
     * each neighbour and can erase the middle gap entirely (e.g. gaps_in=6
     * with border_size=3 left 0px). Floating windows keep the exterior
     * border/shadow treatment since they have no tiled neighbours. */
    int outer_r = (t->floating && rounding > 0) ? (rounding + border_sz) : rounding;

    int tx = t->x - out_x;
    int ty = t->y - out_y;
    int fx = t->floating ? tx - border_sz : tx;
    int fy = t->floating ? ty - border_sz : ty;
    int fw = t->floating ? t->w + border_sz * 2 : t->w;
    int fh = t->floating ? t->h + border_sz * 2 : t->h;

    /* Snapshot crisp wallpaper+shadow corners into overlay before painting blur/fill */
    if (bpx) {
      overlay_clear_and_mask_corners(bpx, px, out_w, out_h, tx, ty, t->w, t->h, rounding);
    }

    if (t->blur_enabled && qbuf) {
      blit_blurred_rounded_rect(px, out_w, out_h, qbuf, qw, qh,
                                tx, ty, t->w, t->h, rounding);
    }

    bool full_fx = t->focused || t->hovered;
    uint32_t frame_fill = full_fx
                              ? c_surface
                              : (server->deco_dim_inactive ? mix_argb(c_panel, c_void, 0.45) : c_panel);
    double fill_a = 1.0;
    if (t->blur_enabled && qbuf) {
      /* Blurred wallpaper is already blitted underneath; apply only a light frosted tint
       * so translucent surfaces (e.g. foot terminal at ~0.80 opacity) show vivid frosted glass. */
      fill_a = t->glass_enabled ? (full_fx ? 0.14 : 0.22) : (full_fx ? 0.24 : 0.34);
    } else if (t->glass_enabled || t->opacity < 0.99) {
      double base_op = (t->opacity < 0.99) ? t->opacity : 0.68;
      fill_a = full_fx ? base_op : fmax(0.42, base_op - 0.14);
    }
    uint32_t bcol_a = 0, bcol_b = 0;
    if (t->sandboxed) {
      /* Amber-gold for Ephemeral Sandbox, Jade-emerald for Persistent Vault */
      uint32_t sb_hi = (t->sandbox_mode == MWM_SANDBOX_PERSISTENT) ? 0xFF10B981u : 0xFFF59E0Bu;
      uint32_t sb_lo = (t->sandbox_mode == MWM_SANDBOX_PERSISTENT) ? 0xFF059669u : 0xFFD97706u;
      bcol_a = full_fx ? sb_hi : mix_argb(sb_lo, c_border, 0.45);
      bcol_b = full_fx ? sb_lo : mix_argb(sb_lo, c_border, 0.65);
    } else {
      modernwm_resolve_border_colors(server, c_accent, c_sec, c_border,
                                   full_fx, &bcol_a, &bcol_b);
    }

    if (bpx) {
      draw_rounded_rect(px, out_w, out_h, tx, ty, t->w, t->h, rounding,
                        frame_fill, fill_a, 0, 0, 0.0, false);
      if (border_sz > 0) {
        draw_styled_rounded_rect_ex(bpx, out_w, out_h,
                                    fx, fy, fw, fh, outer_r,
                                    0, 0.0,
                                    border_sz, server->deco_border_style,
                                    server->deco_border_angle, full_fx,
                                    bcol_a, bcol_b, full_fx ? 0.98 : 0.78, true);
      }
    } else {
      draw_styled_rounded_rect_ex(px, out_w, out_h,
                                  fx, fy, fw, fh, outer_r,
                                  frame_fill, fill_a,
                                  border_sz, server->deco_border_style,
                                  server->deco_border_angle, full_fx,
                                  bcol_a, bcol_b, full_fx ? 0.98 : 0.78, false);
    }
  }

  apply_icc_color_transform(server, px, out_w, out_h, false);
  wlr_scene_buffer_set_buffer(server->win_fx_scene_buf, &buf->base);
  wlr_scene_buffer_set_dest_size(server->win_fx_scene_buf, out_w, out_h);
  pixman_region32_t opaque;
  pixman_region32_init_rect(&opaque, 0, 0, out_w, out_h);
  wlr_scene_buffer_set_opaque_region(server->win_fx_scene_buf, &opaque);
  pixman_region32_fini(&opaque);
  wlr_buffer_drop(&buf->base);

  if (bbuf && server->win_border_scene_buf) {
    apply_icc_color_transform(server, bpx, out_w, out_h, true);
    wlr_scene_buffer_set_buffer(server->win_border_scene_buf, &bbuf->base);
    wlr_scene_buffer_set_dest_size(server->win_border_scene_buf, out_w, out_h);
    wlr_buffer_drop(&bbuf->base);
  }
}

/* ---------------- Status Bar Layout & Render (ModernWM) ---------------- */

struct hud_layout {
  int start_x, start_w;
  int apps_x, apps_w;
  int ws_x[MODERNWM_MAX_WORKSPACES];
  int ws_w[MODERNWM_MAX_WORKSPACES];
  int ws_shown;
  int layout_x, layout_w;

  int right_bound;
  int clock_x, clock_w;
  int tui_x, tui_w;
  int media_x, media_w;
  int bat_x, bat_w;
  int vol_x, vol_w;
  int bt_x, bt_w;
  int net_x, net_w;
  int gpu_x, gpu_w;
  int sys_x, sys_w;

  char clock_lbl[20];
  char media_lbl[80];
  char bat_lbl[20];
  char vol_lbl[20];
  char bt_lbl[16];
  char net_lbl[24];
  char gpu_lbl[20];
  char sys_lbl[40];
};

static const char *tiling_layout_short_label(const struct modernwm_server *server) {
  if (!server->autotile_enabled || server->tiling_layout == MODERNWM_LAYOUT_FLOAT) return "FLOAT";
  if (server->monocle_fullscreen || server->tiling_layout == MODERNWM_LAYOUT_MONOCLE) return "MONO";
  if (server->tiling_layout == MODERNWM_LAYOUT_FIBONACCI) return "FIBO";
  if (server->tiling_layout == MODERNWM_LAYOUT_MASTER) return "MAST";
  if (server->tiling_layout == MODERNWM_LAYOUT_CENTERED_MASTER) return "CMST";
  if (server->tiling_layout == MODERNWM_LAYOUT_COLUMNS) return "COLS";
  return "DWIN";
}

static void compute_hud_layout(struct modernwm_server *server, int out_w,
                               struct hud_layout *l) {
  memset(l, 0, sizeof(*l));

  int rx = out_w - 8;

  if (server->status_bar_show_clock) {
    const char *clk = server->metrics.clock_str[0] ? server->metrics.clock_str : "--:--:--";
    snprintf(l->clock_lbl, sizeof(l->clock_lbl), "%.18s", clk);
    l->clock_w = text_width_px(l->clock_lbl, 1) + 14;
    rx -= l->clock_w;
    l->clock_x = rx;
    rx -= 6;
  }

  if (server->status_bar_show_media) {
    if (server->metrics.media_title[0]) {
      snprintf(l->media_lbl, sizeof(l->media_lbl), "%s %.28s",
               server->metrics.media_playing ? "▶" : "❚❚", server->metrics.media_title);
    } else {
      snprintf(l->media_lbl, sizeof(l->media_lbl), "No media playing");
    }
    l->media_w = text_width_px(l->media_lbl, 1) + 26;
    if (rx - l->media_w > 300) {
      rx -= l->media_w;
      l->media_x = rx;
      rx -= 6;
    } else {
      l->media_w = 0;
    }
  }

  if (server->status_bar_show_cfg) {
    l->tui_w = text_width_px("CFG", 1) + 28;
    rx -= l->tui_w;
    l->tui_x = rx;
    rx -= 6;
  }

  if (server->status_bar_show_battery && server->metrics.has_battery) {
    snprintf(l->bat_lbl, sizeof(l->bat_lbl), "BAT %d%%%s",
             server->metrics.bat_pct, server->metrics.bat_charging ? "+" : "");
    l->bat_w = text_width_px(l->bat_lbl, 1) + 26;
    if (rx - l->bat_w > 340) {
      rx -= l->bat_w;
      l->bat_x = rx;
      rx -= 6;
    } else {
      l->bat_w = 0;
    }
  }

  if (server->status_bar_show_volume) {
    if (server->metrics.vol_muted) {
      snprintf(l->vol_lbl, sizeof(l->vol_lbl), "MUTE");
    } else if (server->metrics.has_vol) {
      snprintf(l->vol_lbl, sizeof(l->vol_lbl), "VOL %d%%", server->metrics.vol_pct);
    } else {
      snprintf(l->vol_lbl, sizeof(l->vol_lbl), "VOL");
    }
    l->vol_w = text_width_px(l->vol_lbl, 1) + 26;
    if (rx - l->vol_w > 300) {
      rx -= l->vol_w;
      l->vol_x = rx;
      rx -= 6;
    } else {
      l->vol_w = 0;
    }
  }

  if (server->status_bar_show_bluetooth) {
    if (!server->metrics.bt_present) {
      snprintf(l->bt_lbl, sizeof(l->bt_lbl), "BT --");
    } else {
      snprintf(l->bt_lbl, sizeof(l->bt_lbl), "%s",
               server->metrics.bt_powered ? "BT ON" : "BT OFF");
    }
    l->bt_w = text_width_px(l->bt_lbl, 1) + 26;
    if (rx - l->bt_w > 290) {
      rx -= l->bt_w;
      l->bt_x = rx;
      rx -= 6;
    } else {
      l->bt_w = 0;
    }
  }

  if (server->status_bar_show_network) {
    if (server->metrics.net_up && server->metrics.net_iface[0]) {
      size_t ilen = strlen(server->metrics.net_iface);
      if (ilen > 11) {
        snprintf(l->net_lbl, sizeof(l->net_lbl), "%.9s..", server->metrics.net_iface);
      } else {
        snprintf(l->net_lbl, sizeof(l->net_lbl), "%.16s", server->metrics.net_iface);
      }
    } else {
      snprintf(l->net_lbl, sizeof(l->net_lbl), "%s",
               server->metrics.net_up ? "NET UP" : "OFFLINE");
    }
    l->net_w = text_width_px(l->net_lbl, 1) + 28;
    if (rx - l->net_w > 280) {
      rx -= l->net_w;
      l->net_x = rx;
      rx -= 6;
    } else {
      l->net_w = 0;
    }
  }

  if (server->status_bar_show_gpu) {
    if (server->metrics.has_gpu) {
      snprintf(l->gpu_lbl, sizeof(l->gpu_lbl), "GPU %d%%", server->metrics.gpu_pct);
    } else {
      snprintf(l->gpu_lbl, sizeof(l->gpu_lbl), "GPU --");
    }
    l->gpu_w = text_width_px(l->gpu_lbl, 1) + 28;
    if (rx - l->gpu_w > 260) {
      rx -= l->gpu_w;
      l->gpu_x = rx;
      rx -= 6;
    } else {
      l->gpu_w = 0;
    }
  }

  if (server->status_bar_show_cpu_mem) {
    snprintf(l->sys_lbl, sizeof(l->sys_lbl), "CPU %d%% \xc2\xb7 %.1fG",
             server->metrics.cpu_pct, server->metrics.mem_used_gb);
    l->sys_w = text_width_px(l->sys_lbl, 1) + 28;
    if (rx - l->sys_w > 240) {
      rx -= l->sys_w;
      l->sys_x = rx;
      rx -= 6;
    } else {
      l->sys_w = 0;
    }
  }

  l->right_bound = rx;

  int lx = 10;
  l->start_x = lx;
  l->start_w = text_width_px("Start", 1) + 32;
  lx += l->start_w + 6;

  l->apps_x = lx;
  l->apps_w = text_width_px("Apps", 1) + 30;
  lx += l->apps_w + 8;

  if (server->status_bar_show_workspaces) {
    for (int i = 0; i < server->workspace_count && i < MODERNWM_MAX_WORKSPACES; i++) {
      const struct modernwm_workspace *ws = &server->workspaces[i];
      int win_cnt = 0;
      struct modernwm_window *v;
      wl_list_for_each(v, &server->windows, link) {
        if (v->mapped && !v->is_override_redirect && v->workspace_idx == i) win_cnt++;
      }
      bool ws_sb = (ws->sandbox.mode != MWM_SANDBOX_OFF);
      char tab[64];
      if (ws_sb && win_cnt > 0) {
        snprintf(tab, sizeof(tab), "S:%.20s [%d]", ws->name, win_cnt);
      } else if (ws_sb) {
        snprintf(tab, sizeof(tab), "S:%.22s", ws->name);
      } else if (win_cnt > 0) {
        snprintf(tab, sizeof(tab), "%.24s [%d]", ws->name, win_cnt);
      } else {
        snprintf(tab, sizeof(tab), "%.24s", ws->name);
      }
      int tw = text_width_px(tab, 1) + 18;
      if (tw < 28) tw = 28;
      if (lx + tw > l->right_bound - 76) break;
      l->ws_x[i] = lx;
      l->ws_w[i] = tw;
      l->ws_shown = i + 1;
      lx += tw + 5;
    }
  }

  if (server->status_bar_show_layout) {
    const char *lay_lbl = tiling_layout_short_label(server);
    int lw = text_width_px(lay_lbl, 1) + 16;
    if (lx + lw < l->right_bound) {
      l->layout_x = lx + 2;
      l->layout_w = lw;
      lx += lw + 8;
    }
  }
}

static void draw_box_outline(uint32_t *dst, int w, int h, int x, int y, int bw, int bh,
                             int thickness, uint32_t col, double alpha, bool premul) {
  if (thickness <= 0 || bw <= 0 || bh <= 0) return;
  fill_rect(dst, w, h, x, y, bw, thickness, col, alpha, premul);
  fill_rect(dst, w, h, x, y + bh - thickness, bw, thickness, col, alpha, premul);
  fill_rect(dst, w, h, x, y, thickness, bh, col, alpha, premul);
  fill_rect(dst, w, h, x + bw - thickness, y, thickness, bh, col, alpha, premul);
}

void modernwm_render_hud_frame(struct modernwm_server *server, int out_w) {
  if (!server->hud_scene_buf || out_w <= 0) return;
  if (!server->status_bar_enabled) return;

  int bar_w = modernwm_hud_bar_w(server, out_w);

  struct modernwm_canvas_buffer *buf =
      acquire_canvas_buffer(&server->hud_pool, bar_w, MODERNWM_HUD_HEIGHT, true);
  if (!buf) return;

  struct hud_layout l;
  compute_hud_layout(server, bar_w, &l);

  uint32_t c_void = pal_col(server->pal_void, PAL_VOID);
  uint32_t c_surface = pal_col(server->pal_surface, 0xFF242933u);
  uint32_t c_panel = pal_col(server->pal_panel, 0xFF2C323Eu);
  uint32_t c_border = pal_col(server->pal_border, PAL_HUD_BORDER);
  uint32_t c_accent = pal_col(server->pal_accent, PAL_ACCENT);
  uint32_t c_sec = pal_col(server->pal_secondary, PAL_SECONDARY);
  uint32_t c_text = pal_col(server->pal_text, PAL_TEXT);
  uint32_t c_muted = pal_col(server->pal_muted, PAL_MUTED);
  uint32_t c_star_core = mix_argb(c_text, PAL_STAR_CORE, 0.55);

  uint32_t *px = buf->pixels;
  memset(px, 0, (size_t)bar_w * (size_t)MODERNWM_HUD_HEIGHT * sizeof(uint32_t));

  int bar_round = server->status_bar_floating
                      ? (server->deco_rounding < 0 ? 0 : (server->deco_rounding > 14 ? 14 : server->deco_rounding))
                      : 0;
  int bar_border = server->deco_border_size > 0
                       ? (server->deco_border_size > 4 ? 4 : server->deco_border_size)
                       : 2;

  g_border_angle_deg = server->deco_border_angle;
  enum modernwm_border_style bstyle = server->deco_border_style;
  uint32_t bar_col_a = 0, bar_col_b = 0;
  uint32_t inact_col_a = 0, inact_col_b = 0;
  modernwm_resolve_border_colors(server, c_accent, c_sec, c_border, true, &bar_col_a, &bar_col_b);
  modernwm_resolve_border_colors(server, c_accent, c_sec, c_border, false, &inact_col_a, &inact_col_b);

  /* Translucent glass bar matching Studio Surface + full-brightness chromatic border */
  draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                           0, 0, bar_w, MODERNWM_HUD_HEIGHT, bar_round,
                           c_surface, 0.88,
                           bar_border, bstyle, true,
                           bar_col_a, bar_col_b, 1.0, true);
  /* Subtle inner glass top sheen */
  fill_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
            bar_border + bar_round / 2, bar_border,
            bar_w - (bar_border * 2 + bar_round), 1,
            mix_argb(c_text, 0xFFFFFFFFu, 0.45), 0.08, true);

  int pill_r = server->status_bar_floating
                   ? (bar_round > 4 ? 6 : bar_round)
                   : (server->deco_rounding > 4 ? 5 : (server->deco_rounding < 0 ? 0 : server->deco_rounding));
  int sy_btn = (MODERNWM_HUD_HEIGHT - 26) / 2;
  int sy_pill = (MODERNWM_HUD_HEIGHT - 24) / 2;
  int ico_cy = MODERNWM_HUD_HEIGHT / 2;
  uint32_t mod_idle_fill = mix_argb(c_surface, c_panel, 0.56);

  {
    int sx = l.start_x, sw = l.start_w, sh = 26;
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_START_MENU);
    uint32_t fill = server->sys_menu_open
                        ? c_accent
                        : mix_argb(c_panel, c_accent, hov ? 0.32 : 0.16);
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             sx, sy_btn, sw, sh, pill_r,
                             fill, server->sys_menu_open ? 0.96 : 0.86,
                             1, bstyle, true,
                             bar_col_a, bar_col_b, 0.92, true);
    draw_modernwm_icon(px, bar_w, MODERNWM_HUD_HEIGHT, sx + 14, ico_cy,
                     ICON_START,
                     server->sys_menu_open ? c_void : c_accent,
                     server->sys_menu_open ? c_surface : c_sec,
                     1.0, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, sx + 25, ico_cy, "Start", 1,
                        server->sys_menu_open ? c_void : c_star_core, 1.0, false, false, true, true, true);
  }

  {
    int ax = l.apps_x, aw = l.apps_w, ah = 26;
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_APPS);
    bool hl = (server->launcher_open || hov);
    uint32_t fill = server->launcher_open
                        ? c_accent
                        : (hov ? mix_argb(c_panel, c_accent, 0.20) : mod_idle_fill);
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             ax, sy_btn, aw, ah, pill_r,
                             fill, hl ? 0.88 : 0.62, 1, bstyle, hl,
                             hl ? bar_col_a : inact_col_a,
                             hl ? bar_col_b : inact_col_b,
                             hl ? 0.88 : 0.42, true);
    draw_modernwm_icon(px, bar_w, MODERNWM_HUD_HEIGHT, ax + 14, ico_cy,
                     ICON_ROCKET,
                     server->launcher_open ? c_void : c_accent,
                     server->launcher_open ? c_surface : c_star_core,
                     1.0, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, ax + 25, ico_cy, "Apps", 1,
                        server->launcher_open ? c_void : c_text, 0.96, false, false, true, true, true);
  }

  for (int i = 0; i < l.ws_shown; i++) {
    const struct modernwm_workspace *ws = &server->workspaces[i];
    bool act = (i == server->active_workspace_idx);
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_WORKSPACE && server->hud_hover_arg == i);
    int win_cnt = 0;
    struct modernwm_window *v;
    wl_list_for_each(v, &server->windows, link) {
      if (v->mapped && !v->is_override_redirect && v->workspace_idx == i) win_cnt++;
    }
    bool ws_sb = (ws->sandbox.mode != MWM_SANDBOX_OFF);
    char tab[64];
    if (ws_sb && win_cnt > 0) {
      snprintf(tab, sizeof(tab), "S:%.20s [%d]", ws->name, win_cnt);
    } else if (ws_sb) {
      snprintf(tab, sizeof(tab), "S:%.22s", ws->name);
    } else if (win_cnt > 0) {
      snprintf(tab, sizeof(tab), "%.24s [%d]", ws->name, win_cnt);
    } else {
      snprintf(tab, sizeof(tab), "%.24s", ws->name);
    }
    uint32_t sb_col = (ws->sandbox.mode == MWM_SANDBOX_PERSISTENT) ? 0xFF10B981u : 0xFFF59E0Bu;
    uint32_t wfill = act ? mix_argb(c_panel, ws_sb ? sb_col : c_accent, 0.24)
                         : (hov ? mix_argb(c_panel, ws_sb ? sb_col : c_accent, 0.14) : mod_idle_fill);
    uint32_t wb_a = ws_sb ? sb_col : ((act || hov) ? bar_col_a : inact_col_a);
    uint32_t wb_b = ws_sb ? mix_argb(sb_col, c_panel, 0.30) : ((act || hov) ? bar_col_b : inact_col_b);
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.ws_x[i], sy_pill, l.ws_w[i], 24, pill_r,
                             wfill, (act || hov) ? 0.86 : 0.58,
                             1, bstyle, (act || hov || ws_sb), wb_a, wb_b,
                             (act || hov || ws_sb) ? 0.88 : 0.36, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.ws_x[i] + l.ws_w[i] / 2, ico_cy, tab, 1,
                        (act || hov) ? c_star_core : (ws_sb ? sb_col : (win_cnt > 0 ? c_text : c_muted)),
                        0.95, false, true, true, act, true);
  }

  if (l.layout_w > 0) {
    const char *lay_lbl = tiling_layout_short_label(server);
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_LAYOUT);
    uint32_t lb_a = hov ? bar_col_a : (server->autotile_enabled ? inact_col_a : c_muted);
    uint32_t lb_b = hov ? bar_col_b : (server->autotile_enabled ? inact_col_b : mix_argb(c_muted, c_sec, 0.35));
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.layout_x, sy_pill, l.layout_w, 24, pill_r,
                             hov ? mix_argb(c_panel, c_accent, 0.16) : mod_idle_fill,
                             hov ? 0.84 : 0.56, 1, bstyle, hov, lb_a, lb_b,
                             hov ? 0.86 : 0.36, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.layout_x + l.layout_w / 2, ico_cy, lay_lbl, 1,
                        server->autotile_enabled ? c_accent : c_muted, 0.92, false, true, true, true, true);
  }

  if (l.sys_w > 0) {
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_CPU_MEM);
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.sys_x, sy_pill, l.sys_w, 24, pill_r,
                             hov ? mix_argb(c_panel, c_accent, 0.16) : mod_idle_fill,
                             hov ? 0.84 : 0.58, 1,
                             bstyle, hov,
                             hov ? bar_col_a : inact_col_a,
                             hov ? bar_col_b : inact_col_b,
                             hov ? 0.88 : 0.38, true);
    draw_modernwm_icon(px, bar_w, MODERNWM_HUD_HEIGHT, l.sys_x + 12, ico_cy,
                     ICON_CPU, c_accent, c_sec, 0.95, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.sys_x + 22, ico_cy, l.sys_lbl, 1,
                        c_text, 0.92, false, false, true, false, true);
  }
  if (l.gpu_w > 0) {
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_GPU);
    uint32_t gcol = (server->metrics.has_gpu && server->metrics.gpu_pct >= 85)
                        ? 0xFFFB7185u
                        : ((server->metrics.has_gpu && server->metrics.gpu_pct >= 60) ? c_accent : c_sec);
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.gpu_x, sy_pill, l.gpu_w, 24, pill_r,
                             hov ? mix_argb(c_panel, gcol, 0.16) : mod_idle_fill,
                             hov ? 0.84 : 0.58, 1,
                             bstyle, hov,
                             hov ? gcol : inact_col_a,
                             hov ? bar_col_a : inact_col_b,
                             hov ? 0.88 : 0.38, true);
    draw_modernwm_icon(px, bar_w, MODERNWM_HUD_HEIGHT, l.gpu_x + 12, ico_cy,
                     ICON_GPU, gcol, c_accent, 0.95, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.gpu_x + 22, ico_cy, l.gpu_lbl, 1,
                        c_text, 0.92, false, false, true, false, true);
  }
  if (l.net_w > 0) {
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_NETWORK);
    uint32_t ncol = server->metrics.net_up ? 0xFF34D399u : 0xFFFB7185u;
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.net_x, sy_pill, l.net_w, 24, pill_r,
                             hov ? mix_argb(c_panel, ncol, 0.16) : mod_idle_fill,
                             hov ? 0.84 : 0.58, 1,
                             bstyle, hov,
                             hov ? ncol : inact_col_a,
                             hov ? bar_col_b : inact_col_b,
                             hov ? 0.88 : 0.38, true);
    draw_modernwm_icon(px, bar_w, MODERNWM_HUD_HEIGHT, l.net_x + 12, ico_cy,
                     ICON_WIFI, ncol, c_sec, 0.95, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.net_x + 22, ico_cy, l.net_lbl, 1,
                        ncol, 0.94, false, false, true, false, true);
  }
  if (l.bt_w > 0) {
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_BLUETOOTH);
    uint32_t btcol = (server->metrics.bt_present && server->metrics.bt_powered) ? c_sec : c_muted;
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.bt_x, sy_pill, l.bt_w, 24, pill_r,
                             hov ? mix_argb(c_panel, btcol, 0.16) : mod_idle_fill,
                             hov ? 0.84 : 0.58, 1,
                             bstyle, hov,
                             hov ? btcol : inact_col_a,
                             hov ? bar_col_b : inact_col_b,
                             hov ? 0.88 : 0.38, true);
    draw_modernwm_icon(px, bar_w, MODERNWM_HUD_HEIGHT, l.bt_x + 12, ico_cy,
                     ICON_BLUETOOTH, btcol, c_accent, 0.95, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.bt_x + 22, ico_cy, l.bt_lbl, 1,
                        btcol, 0.94, false, false, true, false, true);
  }
  if (l.vol_w > 0) {
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_VOLUME);
    uint32_t vcol = server->metrics.vol_muted ? 0xFFFB7185u : c_sec;
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.vol_x, sy_pill, l.vol_w, 24, pill_r,
                             hov ? mix_argb(c_panel, vcol, 0.16) : mod_idle_fill,
                             hov ? 0.84 : 0.58, 1,
                             bstyle, hov,
                             hov ? vcol : inact_col_a,
                             hov ? bar_col_a : inact_col_b,
                             hov ? 0.88 : 0.38, true);
    draw_modernwm_icon(px, bar_w, MODERNWM_HUD_HEIGHT, l.vol_x + 12, ico_cy,
                     server->metrics.vol_muted ? ICON_MUTE : ICON_VOLUME,
                     vcol, c_accent, 0.95, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.vol_x + 22, ico_cy, l.vol_lbl, 1,
                        vcol, 0.94, false, false, true, false, true);
  }
  if (l.bat_w > 0) {
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_BATTERY);
    uint32_t bcol = server->metrics.bat_pct <= 20 ? 0xFFFB7185u :
                    (server->metrics.bat_charging ? 0xFF34D399u : c_text);
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.bat_x, sy_pill, l.bat_w, 24, pill_r,
                             hov ? mix_argb(c_panel, bcol, 0.16) : mod_idle_fill,
                             hov ? 0.84 : 0.58, 1,
                             bstyle, hov,
                             hov ? bcol : inact_col_a,
                             hov ? bar_col_a : inact_col_b,
                             hov ? 0.88 : 0.38, true);
    draw_modernwm_icon(px, bar_w, MODERNWM_HUD_HEIGHT, l.bat_x + 12, ico_cy,
                     ICON_BATTERY, bcol, c_accent, 0.95, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.bat_x + 22, ico_cy, l.bat_lbl, 1,
                        bcol, 0.94, false, false, true, false, true);
  }
  if (l.tui_w > 0) {
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_TUI);
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.tui_x, sy_pill, l.tui_w, 24, pill_r,
                             hov ? mix_argb(c_panel, c_sec, 0.22) : mix_argb(c_panel, c_sec, 0.10),
                             hov ? 0.88 : 0.72, 1,
                             bstyle, true,
                             bar_col_b, bar_col_a, hov ? 0.92 : 0.62, true);
    draw_modernwm_icon(px, bar_w, MODERNWM_HUD_HEIGHT, l.tui_x + 12, ico_cy,
                     ICON_TUI, c_sec, c_accent, 0.98, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.tui_x + 22, ico_cy, "CFG", 1,
                        c_sec, 0.96, false, false, true, true, true);
  }
  if (l.media_w > 0) {
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_MEDIA);
    bool has_track = server->metrics.media_title[0] != '\0';
    uint32_t mcol = (has_track && server->metrics.media_playing) ? c_accent : c_muted;
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.media_x, sy_pill, l.media_w, 24, pill_r,
                             hov ? mix_argb(c_panel, mcol, 0.16) : mod_idle_fill,
                             hov ? 0.84 : 0.58, 1,
                             bstyle, hov,
                             hov ? mcol : inact_col_a,
                             hov ? bar_col_b : inact_col_b,
                             hov ? 0.88 : 0.38, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT,
                        l.media_x + l.media_w / 2, ico_cy, l.media_lbl, 1,
                        mcol, 0.94, false, true, true, true, true);
  }
  if (l.clock_w > 0) {
    bool hov = (server->hud_hover_action == MODERNWM_HUD_ACT_CLOCK || server->clock_popup_pinned);
    draw_styled_rounded_rect(px, bar_w, MODERNWM_HUD_HEIGHT,
                             l.clock_x, sy_pill, l.clock_w, 24, pill_r,
                             hov ? mix_argb(c_panel, c_accent, 0.16) : mod_idle_fill,
                             hov ? 0.84 : 0.58, 1,
                             bstyle, hov,
                             hov ? bar_col_a : inact_col_a,
                             hov ? bar_col_b : inact_col_b,
                             hov ? 0.88 : 0.38, true);
    draw_text_vcentered(px, bar_w, MODERNWM_HUD_HEIGHT, l.clock_x + l.clock_w / 2, ico_cy, l.clock_lbl, 1,
                        c_text, 0.96, false, true, true, true, true);
  }

  apply_icc_color_transform(server, px, bar_w, MODERNWM_HUD_HEIGHT, true);
  wlr_scene_buffer_set_buffer(server->hud_scene_buf, &buf->base);
  wlr_scene_buffer_set_dest_size(server->hud_scene_buf, bar_w, MODERNWM_HUD_HEIGHT);
  wlr_buffer_drop(&buf->base);
}

static void draw_meter_bar(uint32_t *dst, int w, int h, int bx, int by,
                           int bw, int bh, int pct, uint32_t bg_col,
                           uint32_t border_col, uint32_t fill_col) {
  if (bw <= 2 || bh <= 2) return;
  int clamped = pct < 0 ? 0 : (pct > 100 ? 100 : pct);
  fill_rect(dst, w, h, bx, by, bw, bh, bg_col, 0.95, true);
  draw_box_outline(dst, w, h, bx, by, bw, bh, 1, border_col, 0.95, true);
  int inner_w = bw - 2;
  int fill_w = (inner_w * clamped + 50) / 100;
  if (clamped > 0 && fill_w < 1) fill_w = 1;
  if (fill_w > 0) {
    fill_rect(dst, w, h, bx + 1, by + 1, fill_w, bh - 2, fill_col, 0.98, true);
  }
}

static uint32_t load_heat_color(int pct, uint32_t sec_col, uint32_t accent_col) {
  if (pct >= 85) return 0xFFFB7185u;
  if (pct >= 60) return accent_col;
  if (pct >= 30) return sec_col;
  return 0xFF34D399u;
}

static void format_mhz_short(int mhz, char *out, size_t out_sz) {
  if (mhz >= 1000) {
    snprintf(out, out_sz, "%.2fG", (double)mhz / 1000.0);
  } else if (mhz > 0) {
    snprintf(out, out_sz, "%dM", mhz);
  } else {
    snprintf(out, out_sz, "----");
  }
}

void modernwm_render_hud_tooltip(struct modernwm_server *server,
                               int out_w, int out_h,
                               int *out_tip_x, int *out_tip_y) {
  if (!server || !server->tooltip_scene_buf || out_w <= 0 || out_h <= 0) return;

  enum modernwm_hud_action act = (enum modernwm_hud_action)server->hud_hover_action;
  if (act == MODERNWM_HUD_ACT_NONE && server->clock_popup_pinned) {
    act = MODERNWM_HUD_ACT_CLOCK;
  }
  if (act == MODERNWM_HUD_ACT_NONE) {
    wlr_scene_node_set_enabled(&server->tooltip_scene_buf->node, false);
    return;
  }

  int bar_w = modernwm_hud_bar_w(server, out_w);
  int bar_off_x = modernwm_hud_bar_x(server, out_w);

  struct hud_layout l;
  compute_hud_layout(server, bar_w, &l);

  int anchor_cx = out_w / 2;
  int tip_w = 290;
  int tip_h = 84;
  const struct modernwm_sys_metrics *m = &server->metrics;

  int cores = m->cpu_core_count > 0 ? m->cpu_core_count : 1;
  if (cores > MODERNWM_MAX_CPU_CORES) cores = MODERNWM_MAX_CPU_CORES;
  int cpu_cols = (cores > 16) ? 4 : ((cores > 1) ? 2 : 1);
  int cpu_rows = (cores + cpu_cols - 1) / cpu_cols;
  int cpu_cell_w = (cpu_cols == 4) ? 168 : 204;

  switch (act) {
    case MODERNWM_HUD_ACT_CPU_MEM:
      anchor_cx = (l.sys_w > 0) ? (bar_off_x + l.sys_x + l.sys_w / 2) : (out_w - 220);
      tip_w = cpu_cols * cpu_cell_w + 24;
      if (tip_w < 380) tip_w = 380;
      if (tip_w > out_w - 16) tip_w = out_w - 16;
      tip_h = 40 + cpu_rows * 15 + (m->mem_swap_total_gb > 0.05 ? 42 : 28) + 24;
      break;
    case MODERNWM_HUD_ACT_GPU:
      anchor_cx = (l.gpu_w > 0) ? (bar_off_x + l.gpu_x + l.gpu_w / 2) : (out_w - 180);
      tip_w = 310;
      tip_h = 128;
      break;
    case MODERNWM_HUD_ACT_NETWORK:
      anchor_cx = (l.net_w > 0) ? (bar_off_x + l.net_x + l.net_w / 2) : (out_w - 160);
      tip_w = 324;
      tip_h = 124;
      break;
    case MODERNWM_HUD_ACT_BLUETOOTH:
      anchor_cx = (l.bt_w > 0) ? (bar_off_x + l.bt_x + l.bt_w / 2) : (out_w - 150);
      tip_w = 296;
      tip_h = 92;
      break;
    case MODERNWM_HUD_ACT_VOLUME:
      anchor_cx = (l.vol_w > 0) ? (bar_off_x + l.vol_x + l.vol_w / 2) : (out_w - 140);
      tip_w = 304;
      tip_h = 98;
      break;
    case MODERNWM_HUD_ACT_BATTERY:
      anchor_cx = (l.bat_w > 0) ? (bar_off_x + l.bat_x + l.bat_w / 2) : (out_w - 120);
      tip_w = 296;
      tip_h = 110;
      break;
    case MODERNWM_HUD_ACT_CLOCK:
      anchor_cx = (l.clock_w > 0) ? (bar_off_x + l.clock_x + l.clock_w / 2) : (out_w - 60);
      tip_w = 248;
      tip_h = 182;
      break;
    case MODERNWM_HUD_ACT_START_MENU:
      anchor_cx = bar_off_x + l.start_x + l.start_w / 2;
      tip_w = 264;
      tip_h = 56;
      break;
    case MODERNWM_HUD_ACT_APPS:
      anchor_cx = bar_off_x + l.apps_x + l.apps_w / 2;
      tip_w = 268;
      tip_h = 56;
      break;
    case MODERNWM_HUD_ACT_WORKSPACE:
      if (server->hud_hover_arg >= 0 && server->hud_hover_arg < l.ws_shown) {
        anchor_cx = bar_off_x + l.ws_x[server->hud_hover_arg] + l.ws_w[server->hud_hover_arg] / 2;
      }
      tip_w = 286;
      tip_h = 56;
      break;
    case MODERNWM_HUD_ACT_LAYOUT:
      anchor_cx = bar_off_x + l.layout_x + l.layout_w / 2;
      tip_w = 286;
      tip_h = 56;
      break;
    case MODERNWM_HUD_ACT_TUI:
      anchor_cx = bar_off_x + l.tui_x + l.tui_w / 2;
      tip_w = 286;
      tip_h = 56;
      break;
    default:
      wlr_scene_node_set_enabled(&server->tooltip_scene_buf->node, false);
      return;
  }

  int hud_reserved = modernwm_hud_reserved_h(server);
  if (tip_w > out_w - 16) tip_w = out_w - 16;
  if (tip_h > out_h - hud_reserved - 12) tip_h = out_h - hud_reserved - 12;
  if (tip_w < 120 || tip_h < 40) return;

  int tip_edge_x = server->status_bar_floating ? MODERNWM_HUD_MARGIN_X : 6;
  int tip_my = modernwm_hud_margin_y(server);
  int tip_gap = server->status_bar_floating ? 6 : 2;
  int tip_x = anchor_cx - tip_w / 2;
  if (tip_x < tip_edge_x) tip_x = tip_edge_x;
  if (tip_x + tip_w > out_w - tip_edge_x) tip_x = out_w - tip_w - tip_edge_x;
  int tip_y = server->status_bar_bottom
                  ? (out_h - tip_my - MODERNWM_HUD_HEIGHT - tip_h - tip_gap)
                  : (tip_my + MODERNWM_HUD_HEIGHT + tip_gap);
  if (tip_y < 4) tip_y = 4;

  struct modernwm_canvas_buffer *buf =
      acquire_canvas_buffer(&server->tooltip_pool, tip_w, tip_h, true);
  if (!buf) return;

  uint32_t c_void = pal_col(server->pal_void, PAL_VOID);
  uint32_t c_surface = pal_col(server->pal_surface, 0xFF242933u);
  uint32_t c_panel = pal_col(server->pal_panel, 0xFF2C323Eu);
  uint32_t c_border = pal_col(server->pal_border, PAL_HUD_BORDER);
  uint32_t c_accent = pal_col(server->pal_accent, PAL_ACCENT);
  uint32_t c_sec = pal_col(server->pal_secondary, PAL_SECONDARY);
  uint32_t c_text = pal_col(server->pal_text, PAL_TEXT);
  uint32_t c_muted = pal_col(server->pal_muted, PAL_MUTED);
  uint32_t c_green = 0xFF34D399u;
  uint32_t c_red = 0xFFFB7185u;

  uint32_t *px = buf->pixels;
  memset(px, 0, (size_t)tip_w * (size_t)tip_h * sizeof(uint32_t));
  int tip_round = server->deco_rounding > 8 ? 8 : (server->deco_rounding < 0 ? 0 : server->deco_rounding);
  uint32_t tip_col_a = 0, tip_col_b = 0;
  modernwm_resolve_border_colors(server, c_accent, c_sec, c_border, true, &tip_col_a, &tip_col_b);
  draw_styled_rounded_rect(px, tip_w, tip_h, 0, 0, tip_w, tip_h, tip_round,
                           c_surface, 0.97, 2, server->deco_border_style, true,
                           tip_col_a, tip_col_b, 0.98, true);
  fill_rect(px, tip_w, tip_h, 4, 3, tip_w - 8, 23, c_panel, 0.98, true);
  fill_rect(px, tip_w, tip_h, 2, 26, tip_w - 4, 1, c_border, 1.0, true);

  if (act == MODERNWM_HUD_ACT_CPU_MEM) {
    char hdr[96], avg_s[16];
    format_mhz_short(m->cpu_avg_mhz, avg_s, sizeof(avg_s));
    if (m->cpu_temp_c > 0) {
      snprintf(hdr, sizeof(hdr), "CPU %d%%  AVG %s  %dC  LOAD %.2f",
               m->cpu_pct, avg_s, m->cpu_temp_c, m->load_avg_1);
    } else {
      snprintf(hdr, sizeof(hdr), "CPU %d%%  AVG %s  LOAD %.2f  (%d CORES)",
               m->cpu_pct, avg_s, m->load_avg_1, cores);
    }
    draw_text(px, tip_w, tip_h, 10, 11, hdr, 1, c_accent, 1.0, false, false, true);

    int grid_y = 33;
    int actual_cell_w = (tip_w - 20) / cpu_cols;
    for (int i = 0; i < cores; i++) {
      int col = i % cpu_cols;
      int row = i / cpu_cols;
      int cx = 10 + col * actual_cell_w;
      int cy = grid_y + row * 15;
      char cidx[8], cpct[8], cmhz[12];
      snprintf(cidx, sizeof(cidx), "C%02d", i);
      int pct = m->core_pct[i];
      snprintf(cpct, sizeof(cpct), "%3d%%", pct);
      format_mhz_short(m->core_mhz[i], cmhz, sizeof(cmhz));
      uint32_t bar_col = load_heat_color(pct, c_sec, c_accent);

      draw_text(px, tip_w, tip_h, cx, cy + 2, cidx, 1, c_muted, 0.95, false, false, true);
      int bar_x = cx + 24;
      int bar_w_c = actual_cell_w - 94;
      if (bar_w_c < 24) bar_w_c = 24;
      draw_meter_bar(px, tip_w, tip_h, bar_x, cy + 1, bar_w_c, 9, pct,
                     c_void, c_border, bar_col);
      draw_text(px, tip_w, tip_h, bar_x + bar_w_c + 4, cy + 2, cpct, 1,
                c_text, 0.96, false, false, true);
      draw_text(px, tip_w, tip_h, bar_x + bar_w_c + 32, cy + 2, cmhz, 1,
                c_sec, 0.95, false, false, true);
    }

    int mem_y = grid_y + cpu_rows * 15 + 6;
    fill_rect(px, tip_w, tip_h, 8, mem_y - 3, tip_w - 16, 1, c_border, 0.9, true);
    int mem_pct = (m->mem_total_gb > 0.01)
                      ? (int)llround((m->mem_used_gb / m->mem_total_gb) * 100.0)
                      : 0;
    char mem_line[64];
    snprintf(mem_line, sizeof(mem_line), "RAM %.1f/%.1fG (%d%%)",
             m->mem_used_gb, m->mem_total_gb, mem_pct);
    draw_text(px, tip_w, tip_h, 10, mem_y + 2, mem_line, 1, c_text, 0.98, false, false, true);
    draw_meter_bar(px, tip_w, tip_h, 160, mem_y + 1, tip_w - 172, 10, mem_pct,
                   c_void, c_border, load_heat_color(mem_pct, c_sec, c_accent));

    if (m->mem_swap_total_gb > 0.05) {
      int sw_pct = (int)llround((m->mem_swap_used_gb / m->mem_swap_total_gb) * 100.0);
      char sw_line[64];
      snprintf(sw_line, sizeof(sw_line), "SWP %.1f/%.1fG (%d%%)",
               m->mem_swap_used_gb, m->mem_swap_total_gb, sw_pct);
      draw_text(px, tip_w, tip_h, 10, mem_y + 16, sw_line, 1, c_muted, 0.95, false, false, true);
      draw_meter_bar(px, tip_w, tip_h, 160, mem_y + 15, tip_w - 172, 10, sw_pct,
                     c_void, c_border, c_sec);
    }

    draw_text(px, tip_w, tip_h, 10, tip_h - 15,
              "CLICK: OPEN SYSTEM MONITOR (BTOP / HTOP)", 1, c_muted, 0.95, false, false, true);
  } else if (act == MODERNWM_HUD_ACT_GPU) {
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "GPU  %s",
             m->gpu_vendor_name[0] ? m->gpu_vendor_name : "GRAPHICS");
    draw_text(px, tip_w, tip_h, 10, 11, hdr, 1, c_accent, 1.0, false, false, true);

    char lstr[48];
    snprintf(lstr, sizeof(lstr), "LOAD  %3d%%", m->has_gpu ? m->gpu_pct : 0);
    draw_text(px, tip_w, tip_h, 10, 36, lstr, 1, c_text, 0.98, false, false, true);
    draw_meter_bar(px, tip_w, tip_h, 90, 35, tip_w - 102, 10,
                   m->has_gpu ? m->gpu_pct : 0, c_void, c_border,
                   load_heat_color(m->gpu_pct, c_sec, c_accent));

    char clk_s[64];
    if (m->gpu_sclk_mhz > 0) {
      snprintf(clk_s, sizeof(clk_s), "CLOCK: %d MHZ", m->gpu_sclk_mhz);
    } else {
      snprintf(clk_s, sizeof(clk_s), "CLOCK: AUTO / DYNAMIC");
    }
    draw_text(px, tip_w, tip_h, 10, 54, clk_s, 1, c_sec, 0.96, false, false, true);

    char therm_s[64];
    if (m->gpu_temp_c > 0 && m->gpu_power_dw >= 0) {
      snprintf(therm_s, sizeof(therm_s), "TEMP: %dC   POWER: %.1f W",
               m->gpu_temp_c, (double)m->gpu_power_dw / 10.0);
    } else if (m->gpu_temp_c > 0) {
      snprintf(therm_s, sizeof(therm_s), "TEMP: %dC", m->gpu_temp_c);
    } else if (m->gpu_power_dw >= 0) {
      snprintf(therm_s, sizeof(therm_s), "POWER: %.1f W", (double)m->gpu_power_dw / 10.0);
    } else {
      snprintf(therm_s, sizeof(therm_s), "STATE: %s", m->has_gpu ? "ACTIVE" : "IDLE / SUSPENDED");
    }
    draw_text(px, tip_w, tip_h, 10, 70, therm_s, 1, c_text, 0.95, false, false, true);

    if (m->gpu_vram_total_mb > 0) {
      int vp = (int)llround(((double)m->gpu_vram_used_mb / (double)m->gpu_vram_total_mb) * 100.0);
      char vram_s[64];
      if (m->gpu_vram_total_mb >= 2048) {
        snprintf(vram_s, sizeof(vram_s), "VRAM %.1f/%.1fG",
                 (double)m->gpu_vram_used_mb / 1024.0,
                 (double)m->gpu_vram_total_mb / 1024.0);
      } else {
        snprintf(vram_s, sizeof(vram_s), "VRAM %llu/%lluM",
                 m->gpu_vram_used_mb, m->gpu_vram_total_mb);
      }
      draw_text(px, tip_w, tip_h, 10, 88, vram_s, 1, c_text, 0.96, false, false, true);
      draw_meter_bar(px, tip_w, tip_h, 128, 87, tip_w - 140, 10, vp,
                     c_void, c_border, load_heat_color(vp, c_sec, c_accent));
    } else {
      draw_text(px, tip_w, tip_h, 10, 88, "VRAM: SHARED / SYSTEM", 1, c_muted, 0.94, false, false, true);
    }

    draw_text(px, tip_w, tip_h, 10, tip_h - 15,
              "CLICK: OPEN GPU MONITOR (NVTOP / BTOP)", 1, c_muted, 0.95, false, false, true);
  } else if (act == MODERNWM_HUD_ACT_NETWORK) {
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "NETWORK  %s",
             m->net_up ? (m->net_is_wifi ? "WI-FI CONNECTED" : "WIRED CONNECTED") : "DISCONNECTED");
    draw_text(px, tip_w, tip_h, 10, 11, hdr, 1, m->net_up ? c_green : c_red,
              1.0, false, false, true);

    char if_line[64];
    snprintf(if_line, sizeof(if_line), "IFACE: %s (%s)",
             m->net_iface[0] ? m->net_iface : "NONE",
             m->net_is_wifi ? "WI-FI" : "ETHERNET");
    draw_text(px, tip_w, tip_h, 10, 36, if_line, 1, c_text, 0.98, false, false, true);

    if (m->net_is_wifi && m->net_up) {
      char ssid_line[64];
      snprintf(ssid_line, sizeof(ssid_line), "SSID:  %s",
               m->net_ssid[0] ? m->net_ssid : "(WIRELESS)");
      draw_text(px, tip_w, tip_h, 10, 52, ssid_line, 1, c_accent, 0.98, false, false, true);
      char sig_line[64];
      if (m->net_signal_dbm != 0) {
        snprintf(sig_line, sizeof(sig_line), "SIG %d%% (%d dBm)",
                 m->net_signal_pct, m->net_signal_dbm);
      } else {
        snprintf(sig_line, sizeof(sig_line), "SIG %d%%", m->net_signal_pct);
      }
      draw_text(px, tip_w, tip_h, 10, 68, sig_line, 1, c_text, 0.96, false, false, true);
      draw_meter_bar(px, tip_w, tip_h, 146, 67, tip_w - 158, 10, m->net_signal_pct,
                     c_void, c_border, c_green);
    } else if (m->net_up && m->net_speed_mbps > 0) {
      char spd_line[64];
      snprintf(spd_line, sizeof(spd_line), "LINK:  %d MBPS FULL", m->net_speed_mbps);
      draw_text(px, tip_w, tip_h, 10, 52, spd_line, 1, c_sec, 0.96, false, false, true);
    } else {
      draw_text(px, tip_w, tip_h, 10, 52,
                m->net_up ? "LINK:  ACTIVE" : "NO ACTIVE CARRIER",
                1, c_muted, 0.95, false, false, true);
    }

    char ip_line[64];
    snprintf(ip_line, sizeof(ip_line), "IPV4:  %s", m->net_ipv4[0] ? m->net_ipv4 : "--");
    draw_text(px, tip_w, tip_h, 10, 84, ip_line, 1, c_sec, 0.96, false, false, true);

    draw_text(px, tip_w, tip_h, 10, tip_h - 15,
              "L-CLICK: NETWORKMANAGER   R-CLICK: NMTUI", 1, c_muted, 0.95, false, false, true);
  } else if (act == MODERNWM_HUD_ACT_BLUETOOTH) {
    char bhdr[64];
    snprintf(bhdr, sizeof(bhdr), "BLUETOOTH  %s",
             !m->bt_present ? "NO ADAPTER" : (m->bt_powered ? "POWERED ON" : "SOFT BLOCKED"));
    draw_text(px, tip_w, tip_h, 10, 11, bhdr, 1,
              (m->bt_present && m->bt_powered) ? c_sec : c_muted, 1.0, false, false, true);
    draw_text(px, tip_w, tip_h, 10, 38,
              !m->bt_present ? "ADAPTER: NOT DETECTED (/sys/class/bluetooth)"
                             : (m->bt_powered ? "RADIO: ACTIVE & READY TO PAIR"
                                              : "RADIO: DISABLED VIA RFKILL"),
              1, c_text, 0.96, false, false, true);
    draw_text(px, tip_w, tip_h, 10, tip_h - 15,
              "CLICK: OPEN BLUETOOTH MANAGER / BLUETOOTHCTL", 1, c_muted, 0.95, false, false, true);
  } else if (act == MODERNWM_HUD_ACT_VOLUME) {
    draw_text(px, tip_w, tip_h, 10, 11, "AUDIO OUTPUT (PIPEWIRE)", 1, c_accent, 1.0, false, false, true);
    char vline[48];
    if (m->vol_muted) {
      snprintf(vline, sizeof(vline), "STATE: MUTED (%d%%)", m->has_vol ? m->vol_pct : 0);
    } else {
      snprintf(vline, sizeof(vline), "LEVEL: %d%%", m->has_vol ? m->vol_pct : 0);
    }
    draw_text(px, tip_w, tip_h, 10, 38, vline, 1, m->vol_muted ? c_red : c_text, 0.98, false, false, true);
    draw_meter_bar(px, tip_w, tip_h, 10, 54, tip_w - 20, 11,
                   m->vol_muted ? 0 : (m->has_vol ? m->vol_pct : 0),
                   c_void, c_border, m->vol_muted ? c_red : c_sec);
    draw_text(px, tip_w, tip_h, 10, tip_h - 15,
              "L-CLICK: MUTE  SCROLL: +/-5%  R-CLICK: MIXER", 1, c_muted, 0.95, false, false, true);
  } else if (act == MODERNWM_HUD_ACT_BATTERY) {
    draw_text(px, tip_w, tip_h, 10, 11, "POWER & BATTERY", 1, c_accent, 1.0, false, false, true);
    char bline[64];
    snprintf(bline, sizeof(bline), "CHARGE: %d%% (%s)",
             m->bat_pct, m->bat_charging ? "CHARGING" : "DISCHARGING");
    draw_text(px, tip_w, tip_h, 10, 36, bline, 1,
              m->bat_pct <= 20 ? c_red : (m->bat_charging ? c_green : c_text),
              0.98, false, false, true);
    draw_meter_bar(px, tip_w, tip_h, 10, 51, tip_w - 20, 10, m->bat_pct,
                   c_void, c_border, m->bat_pct <= 20 ? c_red : (m->bat_charging ? c_green : c_sec));
    char pline[64];
    if (m->bat_power_dw >= 0 && m->bat_rem_min > 0) {
      snprintf(pline, sizeof(pline), "DRAW: %.1f W   EST: %dh %02dm",
               (double)m->bat_power_dw / 10.0, m->bat_rem_min / 60, m->bat_rem_min % 60);
    } else if (m->bat_power_dw >= 0) {
      snprintf(pline, sizeof(pline), "POWER DRAW: %.1f W", (double)m->bat_power_dw / 10.0);
    } else {
      snprintf(pline, sizeof(pline), "AC / BATTERY TELEMETRY ACTIVE");
    }
    draw_text(px, tip_w, tip_h, 10, 68, pline, 1, c_sec, 0.96, false, false, true);
    draw_text(px, tip_w, tip_h, 10, tip_h - 15,
              "CLICK: OPEN POWER / SYSTEM STATS", 1, c_muted, 0.95, false, false, true);
  } else if (act == MODERNWM_HUD_ACT_CLOCK) {
    time_t now_t = time(NULL);
    struct tm tm_now;
    localtime_r(&now_t, &tm_now);
    char hdr[64];
    strftime(hdr, sizeof(hdr), "%a %Y-%m-%d  %H:%M:%S", &tm_now);
    draw_text(px, tip_w, tip_h, 10, 11, hdr, 1, c_accent, 1.0, false, false, true);

    long up_s = (long)m->uptime_sec;
    int up_d = (int)(up_s / 86400);
    int up_h = (int)((up_s % 86400) / 3600);
    int up_m = (int)((up_s % 3600) / 60);
    char upline[64];
    snprintf(upline, sizeof(upline), "UPTIME: %dd %02dh %02dm", up_d, up_h, up_m);
    draw_text(px, tip_w, tip_h, 10, 34, upline, 1, c_sec, 0.96, false, false, true);

    static const char *const k_dow[7] = {"MO", "TU", "WE", "TH", "FR", "SA", "SU"};
    int gx0 = 16;
    int col_step = (tip_w - 32) / 7;
    for (int d = 0; d < 7; d++) {
      draw_text(px, tip_w, tip_h, gx0 + d * col_step + 4, 52, k_dow[d], 1,
                c_muted, 0.95, false, false, true);
    }
    int yr = tm_now.tm_year + 1900;
    int mon = tm_now.tm_mon;
    static const int mdays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int dim = mdays[mon];
    if (mon == 1 && ((yr % 4 == 0 && yr % 100 != 0) || (yr % 400 == 0))) dim = 29;
    struct tm first = tm_now;
    first.tm_mday = 1;
    mktime(&first);
    int start_col = (first.tm_wday + 6) % 7;

    for (int day = 1; day <= dim; day++) {
      int idx = start_col + (day - 1);
      int c = idx % 7;
      int r = idx / 7;
      int dx = gx0 + c * col_step;
      int dy = 68 + r * 15;
      char dstr[8];
      snprintf(dstr, sizeof(dstr), "%2d", day);
      bool today = (day == tm_now.tm_mday);
      if (today) {
        fill_rect(px, tip_w, tip_h, dx + 1, dy - 2, col_step - 4, 12, c_accent, 0.95, true);
      }
      draw_text(px, tip_w, tip_h, dx + 4, dy, dstr, 1,
                today ? c_void : c_text, 0.98, false, false, true);
    }
    draw_text(px, tip_w, tip_h, 10, tip_h - 15,
              server->clock_popup_pinned ? "PINNED (CLICK TO UNPIN)" : "CLICK: PIN / CALENDAR APP",
              1, c_muted, 0.95, false, false, true);
  } else {
    const char *title = "MODERNWM HUD";
    const char *sub = "CLICK TO ACTIVATE";
    char dyn_title[64];
    if (act == MODERNWM_HUD_ACT_START_MENU) {
      title = "MODERNWM SYSTEM MENU";
      sub = "CLICK OR ALT+M TO TOGGLE";
    } else if (act == MODERNWM_HUD_ACT_APPS) {
      title = "BUILT-IN APP LAUNCHER";
      sub = "CLICK OR ALT+D TO SEARCH APPS";
    } else if (act == MODERNWM_HUD_ACT_WORKSPACE) {
      int idx = server->hud_hover_arg;
      if (idx >= 0 && idx < server->workspace_count) {
        snprintf(dyn_title, sizeof(dyn_title), "WORKSPACE %s",
                 server->workspaces[idx].name);
        title = dyn_title;
      } else {
        title = "WORKSPACE";
      }
      sub = "CLICK OR ALT+1..9 TO SWITCH";
    } else if (act == MODERNWM_HUD_ACT_LAYOUT) {
      title = "AUTOTILER LAYOUT";
      sub = "CLICK OR ALT+G TO CYCLE LAYOUT";
    } else if (act == MODERNWM_HUD_ACT_TUI) {
      title = "MODERNWM CONFIG";
      sub = "CLICK OR ALT+T TO OPEN";
    }
    draw_text(px, tip_w, tip_h, 10, 11, title, 1, c_accent, 1.0, false, false, true);
    draw_text(px, tip_w, tip_h, 10, 36, sub, 1, c_text, 0.96, false, false, true);
  }

  apply_icc_color_transform(server, px, tip_w, tip_h, true);
  wlr_scene_buffer_set_buffer(server->tooltip_scene_buf, &buf->base);
  wlr_scene_buffer_set_dest_size(server->tooltip_scene_buf, tip_w, tip_h);
  wlr_buffer_drop(&buf->base);
  if (out_tip_x) *out_tip_x = tip_x;
  if (out_tip_y) *out_tip_y = tip_y;
}

bool modernwm_hud_hit_test(struct modernwm_server *server, int out_w, int out_h,
                         double sx, double sy,
                         enum modernwm_hud_action *out_action,
                         int *out_system_idx) {
  *out_action = MODERNWM_HUD_ACT_NONE;
  *out_system_idx = -1;
  if (!server->status_bar_enabled) return false;

  int bar_w = modernwm_hud_bar_w(server, out_w);
  int hud_x = modernwm_hud_bar_x(server, out_w);
  int hud_my = modernwm_hud_margin_y(server);
  int hud_y = server->status_bar_bottom
                  ? (out_h - hud_my - MODERNWM_HUD_HEIGHT)
                  : hud_my;
  if (sy < hud_y || sy > hud_y + MODERNWM_HUD_HEIGHT) return false;
  if (sx < hud_x || sx > hud_x + bar_w) return false;

  double lx = sx - hud_x;
  struct hud_layout l;
  compute_hud_layout(server, bar_w, &l);

  if (lx >= l.start_x && lx <= l.start_x + l.start_w) {
    *out_action = MODERNWM_HUD_ACT_START_MENU;
    return true;
  }
  if (lx >= l.apps_x && lx <= l.apps_x + l.apps_w) {
    *out_action = MODERNWM_HUD_ACT_APPS;
    return true;
  }
  for (int i = 0; i < l.ws_shown; i++) {
    if (lx >= l.ws_x[i] && lx <= l.ws_x[i] + l.ws_w[i]) {
      *out_action = MODERNWM_HUD_ACT_WORKSPACE;
      *out_system_idx = i;
      return true;
    }
  }
  if (l.layout_w > 0 && lx >= l.layout_x && lx <= l.layout_x + l.layout_w) {
    *out_action = MODERNWM_HUD_ACT_LAYOUT;
    return true;
  }
  if (l.sys_w > 0 && lx >= l.sys_x && lx <= l.sys_x + l.sys_w) {
    *out_action = MODERNWM_HUD_ACT_CPU_MEM;
    return true;
  }
  if (l.gpu_w > 0 && lx >= l.gpu_x && lx <= l.gpu_x + l.gpu_w) {
    *out_action = MODERNWM_HUD_ACT_GPU;
    return true;
  }
  if (l.net_w > 0 && lx >= l.net_x && lx <= l.net_x + l.net_w) {
    *out_action = MODERNWM_HUD_ACT_NETWORK;
    return true;
  }
  if (l.bt_w > 0 && lx >= l.bt_x && lx <= l.bt_x + l.bt_w) {
    *out_action = MODERNWM_HUD_ACT_BLUETOOTH;
    return true;
  }
  if (l.vol_w > 0 && lx >= l.vol_x && lx <= l.vol_x + l.vol_w) {
    *out_action = MODERNWM_HUD_ACT_VOLUME;
    return true;
  }
  if (l.bat_w > 0 && lx >= l.bat_x && lx <= l.bat_x + l.bat_w) {
    *out_action = MODERNWM_HUD_ACT_BATTERY;
    return true;
  }
  if (l.tui_w > 0 && lx >= l.tui_x && lx <= l.tui_x + l.tui_w) {
    *out_action = MODERNWM_HUD_ACT_TUI;
    return true;
  }
  if (l.media_w > 0 && lx >= l.media_x && lx <= l.media_x + l.media_w) {
    *out_action = MODERNWM_HUD_ACT_MEDIA;
    return true;
  }
  if (l.clock_w > 0 && lx >= l.clock_x && lx <= l.clock_x + l.clock_w) {
    *out_action = MODERNWM_HUD_ACT_CLOCK;
    return true;
  }
  return true;
}

/* ---------------- Windows XP-Inspired System Menu & Launcher (ModernWM v0.1.0) ---------------- */

static const struct {
  const char *title;
  const char *sub;
  enum modernwm_icon_kind icon_kind;
  enum modernwm_xp_menu_action action;
  int tone_idx;
} XP_LEFT_ITEMS[6] = {
    {"BUILT-IN APP LAUNCHER", "ALT+D * SEARCH DESKTOP APPS", ICON_ROCKET, MODERNWM_XP_LAUNCHER, 0},
    {"TERMINAL / TMUX", "ALT+RET * SPAWN TERMINAL", ICON_TERMINAL, MODERNWM_XP_TERMINAL, 1},
    {"WEB BROWSER", "ALT+W * SPAWN BROWSER", ICON_BROWSER, MODERNWM_XP_BROWSER, 2},
    {"MODERNWM CONFIG", "ALT+T * WALLPAPER, BAR & TILING", ICON_SLIDERS, MODERNWM_XP_TUI, 0},
    {"FILE MANAGER", "Alt+F", ICON_FOLDER, MODERNWM_XP_FILES, 1},
    {"RELOAD CONFIG", "ALT+R * RELOAD CONFIG & WALLPAPER", ICON_RELOAD, MODERNWM_XP_RELOAD, 2},
};

/* Hover / Hit-test IDs:
 *   0..5      = left 6 program items
 *   100..104  = right workspace tabs
 *   200..203  = right quick actions (200=Cycle Layout, 201=Reload Config,
 *               202=Warp Config, 203=App Launcher)
 *   300       = bottom EXIT COMPOSITOR
 *   301       = header [X] close button
 */
static int xp_menu_compute_right_actions(const struct modernwm_server *server,
                                         enum modernwm_xp_menu_action *acts,
                                         const char **labels,
                                         enum modernwm_icon_kind *icons,
                                         int *hover_ids) {
  (void)server;
  int count = 0;
  acts[count] = MODERNWM_XP_CYCLE_LAYOUT;
  labels[count] = "CYCLE LAYOUT";
  icons[count] = ICON_OVERVIEW;
  hover_ids[count] = 200;
  count++;

  acts[count] = MODERNWM_XP_RELOAD;
  labels[count] = "RELOAD CONFIG";
  icons[count] = ICON_RELOAD;
  hover_ids[count] = 201;
  count++;

  acts[count] = MODERNWM_XP_TUI;
  labels[count] = "MODERNWM CONFIG";
  icons[count] = ICON_SLIDERS;
  hover_ids[count] = 202;
  count++;

  acts[count] = MODERNWM_XP_LAUNCHER;
  labels[count] = "APP LAUNCHER";
  icons[count] = ICON_ROCKET;
  hover_ids[count] = 203;
  count++;

  return count;
}

void modernwm_render_xp_menu(struct modernwm_server *server) {
  if (!server->menu_scene_buf || !server->sys_menu_open) return;

  const int w = MODERNWM_XP_MENU_W;
  const int h = MODERNWM_XP_MENU_H;
  struct modernwm_canvas_buffer *buf =
      acquire_canvas_buffer(&server->menu_pool, w, h, true);
  if (!buf) return;

  uint32_t c_void = pal_col(server->pal_void, PAL_VOID);
  uint32_t c_surface = pal_col(server->pal_surface, 0xFF242933u);
  uint32_t c_panel = pal_col(server->pal_panel, 0xFF2C323Eu);
  uint32_t c_border = pal_col(server->pal_border, PAL_BORDER);
  uint32_t c_accent = pal_col(server->pal_accent, PAL_ACCENT);
  uint32_t c_sec = pal_col(server->pal_secondary, PAL_SECONDARY);
  uint32_t c_text = pal_col(server->pal_text, PAL_TEXT);
  uint32_t c_muted = pal_col(server->pal_muted, PAL_MUTED);
  uint32_t c_star_core = mix_argb(c_text, PAL_STAR_CORE, 0.55);

  g_border_angle_deg = server->deco_border_angle;
  enum modernwm_border_style bstyle = server->deco_border_style;
  uint32_t m_col_a = 0, m_col_b = 0;
  modernwm_resolve_border_colors(server, c_accent, c_sec, c_border, true, &m_col_a, &m_col_b);

  uint32_t *px = buf->pixels;
  memset(px, 0, (size_t)w * (size_t)h * sizeof(uint32_t));
  int m_round = server->deco_rounding > 12 ? 12 : (server->deco_rounding < 0 ? 0 : server->deco_rounding);
  int m_btn_r = m_round > 5 ? 5 : m_round;
  draw_styled_rounded_rect(px, w, h, 0, 0, w, h, m_round,
                           c_surface, 0.96, 0, bstyle, true, m_col_a, m_col_b, 0.0, true);

  fill_rect(px, w, h, 2, 2, w - 4, 50, c_panel, 0.96, true);
  fill_rect(px, w, h, 2, 52, (w - 4) / 2, 2, m_col_a, 1.0, true);
  fill_rect(px, w, h, 2 + (w - 4) / 2, 52, (w - 4) - (w - 4) / 2, 2, m_col_b, 1.0, true);

  /* Bold [M] badge */
  draw_styled_rounded_rect(px, w, h, 12, 12, 28, 28, m_btn_r,
                           c_accent, 1.0, 2, bstyle, true, c_star_core, m_col_b, 1.0, true);
  draw_text(px, w, h, 26, 19, "M", 2, c_void, 1.0, false, true, true);

  draw_text(px, w, h, 50, 12, "MODERNWM v0.1.0", 2, c_star_core, 1.0, false, false, true);
  draw_text(px, w, h, 50, 31, "WAYLAND COMPOSITOR * SYSTEM MENU", 1, c_sec, 1.0, false, false, true);

  bool hover_close = (server->sys_menu_hover == 301);
  draw_styled_rounded_rect(px, w, h, w - 34, 15, 22, 22, m_btn_r,
                           hover_close ? c_accent : c_void, 1.0, 1, bstyle, true,
                           m_col_a, m_col_b, 1.0, true);
  draw_modernwm_icon(px, w, h, w - 23, 26, ICON_CLOSE,
                   hover_close ? c_void : c_accent,
                   hover_close ? c_surface : c_sec,
                   1.0, true);

  const int left_w = 260;
  const int body_y = 54;
  const int footer_y = h - 36;
  const int body_h = footer_y - body_y;
  fill_rect(px, w, h, 2, body_y, left_w, body_h, c_void, 0.96, true);
  fill_rect(px, w, h, 2 + left_w, body_y, 1, body_h, c_border, 1.0, true);
  fill_rect(px, w, h, 3 + left_w, body_y, w - 5 - left_w, body_h, c_panel, 0.96, true);

  int active_left = (server->sys_menu_hover >= 0 && server->sys_menu_hover < 6)
                        ? server->sys_menu_hover
                        : (server->sys_menu_hover < 0 ? server->sys_menu_selected : -1);
  uint32_t icon_cols[3] = {c_accent, c_sec, mix_argb(c_sec, c_star_core, 0.35)};

  for (int i = 0; i < 6; i++) {
    int ry = 62 + i * 46;
    bool sel = (active_left == i);
    if (sel) {
      draw_styled_rounded_rect(px, w, h, 8, ry, left_w - 12, 42, m_btn_r,
                               c_accent, 1.0, 0, bstyle, true, m_col_a, m_col_b, 0.0, true);
    } else if (i > 0) {
      fill_rect(px, w, h, 12, ry - 2, left_w - 20, 1, c_border, 0.65, true);
    }

    uint32_t ic = sel ? c_void : icon_cols[XP_LEFT_ITEMS[i].tone_idx % 3];
    uint32_t ihi = sel ? c_surface : (ic == c_accent ? c_sec : c_accent);
    if (!sel) {
      draw_styled_rounded_rect(px, w, h, 14, ry + 9, 22, 24, 4,
                               mix_argb(c_void, ic, 0.14), 1.0, 1, bstyle, true,
                               ic, ihi, 0.85, true);
    }
    draw_modernwm_icon(px, w, h, 25, ry + 21,
                     XP_LEFT_ITEMS[i].icon_kind, ic, ihi, 1.0, true);

    draw_text(px, w, h, 42, ry + 9, XP_LEFT_ITEMS[i].title, 1,
              sel ? c_void : c_text, 1.0, false, false, true);
    draw_text(px, w, h, 42, ry + 24, XP_LEFT_ITEMS[i].sub, 1,
              sel ? c_void : c_muted, 0.95, false, false, true);
  }

  fill_rect(px, w, h, 10, 344, left_w - 16, 1, c_border, 1.0, true);
  draw_text(px, w, h, 14, 354, "ALT+M TOGGLE  *  ARROW / CLICK", 1,
            c_muted, 0.92, false, false, true);
  char lay_status[64];
  snprintf(lay_status, sizeof(lay_status), "LAYOUT: %s  *  WALLPAPER: %s",
           tiling_layout_short_label(server),
           modernwm_wallpaper_mode_str(server->wallpaper_mode));
  draw_text(px, w, h, 14, 370, lay_status, 1, c_sec, 0.86, false, false, true);

  /* Right Column: Workspaces + Quick Actions */
  int rx = 3 + left_w;
  int rw = w - 2 - rx;
  draw_text(px, w, h, rx + 12, 62, "WORKSPACES", 1, c_sec, 1.0, false, false, true);

  int shown_ws = server->workspace_count < 5 ? server->workspace_count : 5;
  for (int i = 0; i < shown_ws; i++) {
    const struct modernwm_workspace *ws = &server->workspaces[i];
    int sy_pos = 78 + i * 26;
    bool act = (i == server->active_workspace_idx);
    bool hov = (server->sys_menu_hover == 100 + i);
    int win_cnt = 0;
    struct modernwm_window *v;
    wl_list_for_each(v, &server->windows, link) {
      if (v->mapped && !v->is_override_redirect && v->workspace_idx == i) win_cnt++;
    }
    if (hov) {
      draw_styled_rounded_rect(px, w, h, rx + 8, sy_pos, rw - 16, 22, 4,
                               c_accent, 1.0, 0, bstyle, true, m_col_a, m_col_b, 0.0, true);
    } else if (act) {
      draw_styled_rounded_rect(px, w, h, rx + 8, sy_pos, rw - 16, 22, 4,
                               mix_argb(c_panel, c_accent, 0.22), 1.0,
                               0, bstyle, true, m_col_a, m_col_b, 0.0, true);
      fill_rect(px, w, h, rx + 8, sy_pos + 2, 2, 18, c_accent, 1.0, true);
    }
    fill_rect(px, w, h, rx + 14, sy_pos + 7, 8, 8, hov ? c_void : (act ? c_accent : c_sec), 1.0, true);
    char lbl[40];
    snprintf(lbl, sizeof(lbl), "WS %.16s", ws->name);
    draw_text(px, w, h, rx + 28, sy_pos + 8, lbl, 1,
              hov ? c_void : (act ? c_star_core : c_text), 1.0, false, false, true);
    char cnt_str[16];
    snprintf(cnt_str, sizeof(cnt_str), "[%d]", win_cnt);
    draw_text(px, w, h, w - 38, sy_pos + 8, cnt_str, 1,
              hov ? c_void : c_muted, 0.9, false, false, true);
  }

  int act_y0 = 78 + shown_ws * 26 + 8;
  fill_rect(px, w, h, rx + 10, act_y0 - 5, rw - 20, 1, c_border, 1.0, true);

  enum modernwm_xp_menu_action r_acts[6];
  const char *r_lbls[6];
  enum modernwm_icon_kind r_icons[6];
  int r_hids[6];
  int r_cnt = xp_menu_compute_right_actions(server, r_acts, r_lbls, r_icons, r_hids);
  for (int i = 0; i < r_cnt; i++) {
    int ay = act_y0 + i * 28;
    if (ay + 24 > footer_y - 2) break;
    bool hov = (server->sys_menu_hover == r_hids[i]);
    if (hov) {
      draw_styled_rounded_rect(px, w, h, rx + 8, ay, rw - 16, 24, 4,
                               c_accent, 1.0, 0, bstyle,
                               true, m_col_a, m_col_b, 0.0, true);
    }
    uint32_t rcol = hov ? c_void : c_text;
    draw_modernwm_icon(px, w, h, rx + 19, ay + 12, r_icons[i],
                     hov ? c_void : c_sec,
                     hov ? c_surface : c_accent, 1.0, true);
    draw_text(px, w, h, rx + 31, ay + 8, r_lbls[i], 1, rcol, 1.0, false, false, true);
  }

  /* Footer Bar */
  fill_rect(px, w, h, 2, footer_y, w - 4, 1, c_border, 1.0, true);
  fill_rect(px, w, h, 2, footer_y + 1, w - 4, h - footer_y - 3, c_panel, 0.96, true);

  draw_modernwm_icon(px, w, h, 19, footer_y + 18, ICON_START, c_accent, c_sec, 1.0, true);
  draw_text(px, w, h, 30, footer_y + 14, "MODERNWM * WAYLAND COMPOSITOR", 1,
            c_muted, 0.94, false, false, true);

  bool hover_exit = (server->sys_menu_hover == 300);
  int ex_x = w - 138, ex_y = footer_y + 6, ex_w = 126, ex_h = 24;
  draw_styled_rounded_rect(px, w, h, ex_x, ex_y, ex_w, ex_h, m_btn_r,
                           hover_exit ? c_accent : mix_argb(c_panel, c_accent, 0.16),
                           1.0, 1, bstyle, true, m_col_a, m_col_b, 1.0, true);
  draw_text(px, w, h, ex_x + ex_w / 2, ex_y + 8, "EXIT COMPOSITOR", 1,
            hover_exit ? c_void : c_accent, 1.0, false, true, true);

  mask_rounded_rect_corners(px, w, h, 1.0, 1.0, (double)(w - 2), (double)(h - 2), (double)m_round);
  draw_styled_rounded_rect(px, w, h, 0, 0, w, h, m_round, 0, 0.0, 2,
                           bstyle, true, m_col_a, m_col_b, 0.98, true);

  apply_icc_color_transform(server, px, w, h, true);
  wlr_scene_buffer_set_buffer(server->menu_scene_buf, &buf->base);
  wlr_scene_buffer_set_dest_size(server->menu_scene_buf, w, h);
  wlr_buffer_drop(&buf->base);
}

static bool xp_menu_eval_pos(struct modernwm_server *server, int out_w, int out_h,
                             double sx, double sy,
                             enum modernwm_xp_menu_action *out_action,
                             int *out_arg, int *out_hover_id) {
  *out_action = MODERNWM_XP_NONE;
  *out_arg = -1;
  *out_hover_id = -1;
  if (!server->sys_menu_open) return false;

  int hud_my = modernwm_hud_margin_y(server);
  int menu_gap = server->status_bar_floating ? 6 : 2;
  int mx = server->status_bar_floating ? MODERNWM_HUD_MARGIN_X : 8;
  /* match update_desktop_scene: builtin HUD only if status bar on AND no external mbar */
  bool builtin_hud = server->status_bar_enabled && !server->external_mbar_mapped;
  int my = server->status_bar_bottom
               ? (out_h -
                  (builtin_hud
                       ? (hud_my + MODERNWM_HUD_HEIGHT + menu_gap)
                       : 8) -
                  MODERNWM_XP_MENU_H)
               : (builtin_hud
                      ? (hud_my + MODERNWM_HUD_HEIGHT + menu_gap)
                      : 8);
  if (my < 8) my = 8;

  double lx = sx - mx;
  double ly = sy - my;
  if (lx < 0.0 || lx > MODERNWM_XP_MENU_W || ly < 0.0 || ly > MODERNWM_XP_MENU_H) {
    return false;
  }

  if (lx >= MODERNWM_XP_MENU_W - 36 && lx <= MODERNWM_XP_MENU_W - 10 &&
      ly >= 13.0 && ly <= 39.0) {
    *out_action = MODERNWM_XP_CLOSE;
    *out_hover_id = 301;
    return true;
  }

  const int left_w = 260;
  if (lx >= 2.0 && lx <= left_w + 1.0 && ly >= 60.0 && ly < 60.0 + 6 * 46.0) {
    int idx = (int)floor((ly - 60.0) / 46.0);
    if (idx >= 0 && idx < 6) {
      *out_action = XP_LEFT_ITEMS[idx].action;
      *out_hover_id = idx;
      return true;
    }
  }

  int rx = 3 + left_w;
  int shown_ws = server->workspace_count < 5 ? server->workspace_count : 5;
  if (lx >= rx + 2.0 && lx <= MODERNWM_XP_MENU_W - 2.0 &&
      ly >= 76.0 && ly < 76.0 + shown_ws * 26.0) {
    int idx = (int)floor((ly - 76.0) / 26.0);
    if (idx >= 0 && idx < shown_ws) {
      *out_action = MODERNWM_XP_WORKSPACE;
      *out_arg = idx;
      *out_hover_id = 100 + idx;
      return true;
    }
  }

  int footer_y = MODERNWM_XP_MENU_H - 36;
  int act_y0 = 78 + shown_ws * 26 + 8;
  enum modernwm_xp_menu_action r_acts[6];
  const char *r_lbls[6];
  enum modernwm_icon_kind r_icons[6];
  int r_hids[6];
  int r_cnt = xp_menu_compute_right_actions(server, r_acts, r_lbls, r_icons, r_hids);
  if (lx >= rx + 2.0 && lx <= MODERNWM_XP_MENU_W - 2.0 &&
      ly >= (double)(act_y0 - 2) && ly < (double)footer_y) {
    int idx = (int)floor((ly - (double)(act_y0 - 2)) / 28.0);
    if (idx >= 0 && idx < r_cnt) {
      *out_action = r_acts[idx];
      *out_hover_id = r_hids[idx];
      return true;
    }
  }

  int ex_x = MODERNWM_XP_MENU_W - 138;
  if (lx >= ex_x && lx <= ex_x + 126 && ly >= footer_y + 6 && ly <= footer_y + 30) {
    *out_action = MODERNWM_XP_EXIT;
    *out_hover_id = 300;
    return true;
  }

  return true;
}

int modernwm_xp_menu_hover_at(struct modernwm_server *server, int out_w, int out_h,
                            double sx, double sy) {
  enum modernwm_xp_menu_action act = MODERNWM_XP_NONE;
  int arg = -1;
  int hid = -1;
  xp_menu_eval_pos(server, out_w, out_h, sx, sy, &act, &arg, &hid);
  return hid;
}

bool modernwm_xp_menu_hit_test(struct modernwm_server *server, int out_w, int out_h,
                             double sx, double sy,
                             enum modernwm_xp_menu_action *out_action,
                             int *out_arg) {
  int hid = -1;
  return xp_menu_eval_pos(server, out_w, out_h, sx, sy, out_action, out_arg, &hid);
}

/* ---------------- Built-In Application Launcher Modal ---------------- */

void modernwm_render_launcher(struct modernwm_server *server,
                            const int *filtered_indices, int filtered_count) {
  if (!server->launcher_scene_buf || !server->launcher_open) return;

  const int w = MODERNWM_LAUNCHER_W;
  const int h = MODERNWM_LAUNCHER_H;
  struct modernwm_canvas_buffer *buf =
      acquire_canvas_buffer(&server->launcher_pool, w, h, true);
  if (!buf) return;

  uint32_t c_void = pal_col(server->pal_void, PAL_VOID);
  uint32_t c_surface = pal_col(server->pal_surface, PAL_HUD_BG);
  uint32_t c_panel = pal_col(server->pal_panel, 0xFF1A1610u);
  uint32_t c_border = pal_col(server->pal_border, PAL_BORDER);
  uint32_t c_accent = pal_col(server->pal_accent, PAL_ACCENT);
  uint32_t c_sec = pal_col(server->pal_secondary, PAL_SECONDARY);
  uint32_t c_text = pal_col(server->pal_text, PAL_TEXT);
  uint32_t c_muted = pal_col(server->pal_muted, PAL_MUTED);
  uint32_t c_star_core = mix_argb(c_text, PAL_STAR_CORE, 0.55);

  uint32_t l_col_a = 0, l_col_b = 0, l_inact_a = 0, l_inact_b = 0;
  modernwm_resolve_border_colors(server, c_accent, c_sec, c_border, true, &l_col_a, &l_col_b);
  modernwm_resolve_border_colors(server, c_accent, c_sec, c_border, false, &l_inact_a, &l_inact_b);

  uint32_t *px = buf->pixels;
  memset(px, 0, (size_t)w * (size_t)h * sizeof(uint32_t));
  int l_round = server->deco_rounding > 12 ? 12 : (server->deco_rounding < 0 ? 0 : server->deco_rounding);
  int l_btn_r = l_round > 5 ? 5 : l_round;
  draw_styled_rounded_rect(px, w, h, 0, 0, w, h, l_round,
                           c_surface, 0.96, 0, server->deco_border_style,
                           true, l_col_a, l_col_b, 0.0, true);

  fill_rect(px, w, h, 2, 2, w - 4, 36, c_panel, 0.96, true);
  fill_rect(px, w, h, 2, 38, w - 4, 1, c_border, 1.0, true);

  draw_modernwm_icon(px, w, h, 19, 20, ICON_ROCKET, c_accent, c_star_core, 1.0, true);
  draw_text(px, w, h, 32, 17, "MODERNWM BUILT-IN APP LAUNCHER", 1,
            c_star_core, 1.0, false, false, true);

  bool hov_close = (server->launcher_hover == -3);
  draw_styled_rounded_rect(px, w, h, w - 34, 9, 22, 22, l_btn_r,
                           hov_close ? c_accent : c_void, 1.0, 1, server->deco_border_style,
                           hov_close,
                           hov_close ? l_col_a : l_inact_a,
                           hov_close ? l_col_b : l_inact_b, 1.0, true);
  draw_modernwm_icon(px, w, h, w - 23, 20, ICON_CLOSE,
                   hov_close ? c_void : c_muted,
                   hov_close ? c_surface : c_accent, 1.0, true);

  int search_y = 39;

  fill_rect(px, w, h, 2, search_y, w - 4, 38, c_void, 0.96, true);
  fill_rect(px, w, h, 2, search_y + 38, w - 4, 1, c_border, 1.0, true);
  draw_modernwm_icon(px, w, h, 19, search_y + 19, ICON_SEARCH, c_accent, c_sec, 1.0, true);

  char qbuf[160];
  if (server->launcher_query[0] != '\0') {
    snprintf(qbuf, sizeof(qbuf), "%.72s_", server->launcher_query);
  } else {
    snprintf(qbuf, sizeof(qbuf), "FILTER APPS, TERMINAL, MODERNWM CONFIG...");
  }
  draw_text(px, w, h, 32, search_y + 15, qbuf, 1,
            server->launcher_query[0] ? c_text : c_muted, 1.0, false, false, true);
  draw_text(px, w, h, w - 36, search_y + 15, "ESC", 1, c_muted, 0.85, false, false, true);

  int list_y = search_y + 39;
  int footer_y = h - 32;
  int max_rows = (footer_y - list_y) / 44;
  if (max_rows < 1) max_rows = 1;

  bool has_query = (server->launcher_query[0] != '\0');
  int total_rows = filtered_count + (has_query ? 1 : 0);
  int sel = server->launcher_selected;
  if (sel < 0) sel = 0;
  if (total_rows > 0 && sel >= total_rows) sel = total_rows - 1;

  int max_scroll = total_rows > max_rows ? (total_rows - max_rows) : 0;
  int start_idx = server->launcher_scroll;
  if (start_idx < 0) start_idx = 0;
  if (start_idx > max_scroll) start_idx = max_scroll;
  server->launcher_scroll = start_idx;

  int row_right_pad = (total_rows > max_rows) ? 14 : 4;

  if (total_rows == 0) {
    draw_text(px, w, h, 24, list_y + 20, "NO APPLICATIONS FOUND", 1,
              c_muted, 0.9, false, false, true);
  } else {
    int rows_to_draw = total_rows - start_idx;
    if (rows_to_draw > max_rows) rows_to_draw = max_rows;
    for (int r = 0; r < rows_to_draw; r++) {
      int fidx = start_idx + r;
      int ry = list_y + r * 44;
      bool is_sel = (fidx == sel);
      bool is_hov = (fidx == server->launcher_hover);
      bool is_custom = (has_query && fidx == filtered_count);

      if (is_sel) {
        draw_styled_rounded_rect(px, w, h, 6, ry + 2, w - row_right_pad - 8, 39, 6,
                                 mix_argb(c_surface, c_accent, 0.22), 1.0,
                                 0, server->deco_border_style, true, l_col_a, l_col_b, 0.0, true);
        fill_rect(px, w, h, 6, ry + 5, 3, 33, c_accent, 1.0, true);
      } else if (is_hov) {
        draw_styled_rounded_rect(px, w, h, 6, ry + 2, w - row_right_pad - 8, 39, 6,
                                 mix_argb(c_surface, c_panel, 0.65), 1.0,
                                 0, server->deco_border_style, false, l_inact_a, l_inact_b, 0.0, true);
        fill_rect(px, w, h, 6, ry + 5, 2, 33, c_border, 1.0, true);
      }
      fill_rect(px, w, h, 8, ry + 43, w - row_right_pad - 12, 1, c_border, 0.72, true);

      if (is_custom) {
        char custom_title[96];
        char custom_sub[96];
        snprintf(custom_title, sizeof(custom_title), "LAUNCH CUSTOM APP: \"%.48s\"", server->launcher_query);
        snprintf(custom_sub, sizeof(custom_sub), "RUN COMMAND DIRECTLY IN MODERNWM (MATCHABLE IN [DECORATION])");
        draw_modernwm_icon(px, w, h, 26, ry + 22, ICON_ROCKET, c_accent, c_sec, 1.0, true);
        draw_text(px, w, h, 46, ry + 10, custom_title, 1, c_accent, 1.0, false, false, true);
        draw_text(px, w, h, 46, ry + 26, custom_sub, 1, c_muted, 0.95, false, false, true);
      } else {
        int app_idx = filtered_indices[fidx];
        struct modernwm_app_entry *app = &server->launcher_apps[app_idx];

        if (!app->icon_tried && app->icon_name[0]) {
          app->icon_tried = true;
          char icon_path[768] = "";
          if (app->icon_name[0] == '/' && access(app->icon_name, R_OK) == 0) {
            snprintf(icon_path, sizeof(icon_path), "%.767s", app->icon_name);
          } else {
            static const char *const k_dirs[] = {
                "/usr/share/icons/hicolor/48x48/apps",
                "/usr/share/icons/hicolor/64x64/apps",
                "/usr/share/icons/hicolor/32x32/apps",
                "/usr/share/icons/hicolor/24x24/apps",
                "/usr/share/icons/hicolor/128x128/apps",
                "/var/lib/flatpak/exports/share/icons/hicolor/48x48/apps",
                "/var/lib/flatpak/exports/share/icons/hicolor/64x64/apps",
                "/usr/share/pixmaps",
                NULL};
            static const char *const k_user_dirs[] = {
                ".local/share/icons/hicolor/48x48/apps",
                ".local/share/icons/hicolor/64x64/apps",
                ".local/share/flatpak/exports/share/icons/hicolor/48x48/apps",
                NULL};
            static const char *const k_exts[] = {".png", ".jpg", ".bmp", "", NULL};
            const char *home = getenv("HOME");
            for (int d = 0; k_dirs[d] && !icon_path[0]; d++) {
              for (int e = 0; e < 4; e++) {
                char cand[768];
                snprintf(cand, sizeof(cand), "%s/%.127s%s", k_dirs[d], app->icon_name, k_exts[e]);
                if (access(cand, R_OK) == 0) {
                  snprintf(icon_path, sizeof(icon_path), "%.767s", cand);
                  break;
                }
              }
            }
            if (!icon_path[0] && home && home[0]) {
              for (int ud = 0; k_user_dirs[ud] && !icon_path[0]; ud++) {
                for (int e = 0; e < 4; e++) {
                  char cand[768];
                  snprintf(cand, sizeof(cand), "%.255s/%s/%.127s%s",
                           home, k_user_dirs[ud], app->icon_name, k_exts[e]);
                  if (access(cand, R_OK) == 0) {
                    snprintf(icon_path, sizeof(icon_path), "%.767s", cand);
                    break;
                  }
                }
              }
            }
          }
          if (icon_path[0]) {
            uint32_t *ipix = NULL;
            int pw = 0, ph = 0;
            if (modernwm_img_load_scaled_argb(icon_path, 22, 22, true, false,
                                              &ipix, &pw, &ph)) {
              memset(app->icon_argb, 0, sizeof(app->icon_argb));
              int ox = (24 - pw) / 2;
              int oy = (24 - ph) / 2;
              for (int iy = 0; iy < ph && oy + iy < 24; iy++) {
                if (oy + iy < 0) continue;
                for (int ix = 0; ix < pw && ox + ix < 24; ix++) {
                  if (ox + ix < 0) continue;
                  app->icon_argb[(oy + iy) * 24 + (ox + ix)] = ipix[(size_t)iy * (size_t)pw + (size_t)ix];
                }
              }
              free(ipix);
              app->has_icon = true;
            }
          }
        }

        int text_x = 46;
        if (app->has_icon) {
          int ix0 = 14;
          int iy0 = ry + 10;
          for (int iy = 0; iy < 24; iy++) {
            for (int ix = 0; ix < 24; ix++) {
              uint32_t ic = app->icon_argb[iy * 24 + ix];
              uint8_t ia = (uint8_t)((ic >> 24) & 0xFFu);
              if (ia > 8) {
                blend_pixel_premul(px, w, h, ix0 + ix, iy0 + iy, ic, ia / 255.0);
              }
            }
          }
        } else {
          enum modernwm_icon_kind ik = ICON_ROCKET;
          if (strcmp(app->exec, "__MODERNWM_TUI__") == 0 ||
              strstr(app->exec, "mwm-config-cli")) {
            ik = ICON_SLIDERS;
          } else if (strcmp(app->exec, "__MODERNWM_TERMINAL__") == 0 || app->terminal ||
                     strstr(app->exec, "foot") || strstr(app->exec, "alacritty") ||
                     strstr(app->exec, "kitty") || strstr(app->exec, "tmux")) {
            ik = ICON_TERMINAL;
          } else if (strstr(app->exec, "firefox") || strstr(app->exec, "chrom") ||
                     strstr(app->exec, "brave") || strstr(app->name, "Browser")) {
            ik = ICON_BROWSER;
          } else if (strstr(app->exec, "nvim") || strstr(app->exec, "vim") ||
                     strstr(app->exec, "code") || strstr(app->exec, "helix")) {
            ik = ICON_EDITOR;
          } else if (strstr(app->exec, "nautilus") || strstr(app->exec, "dolphin") ||
                     strstr(app->exec, "thunar") || strstr(app->name, "File")) {
            ik = ICON_FOLDER;
          } else if (strstr(app->exec, "btop") || strstr(app->exec, "htop") ||
                     strstr(app->name, "Telemetry")) {
            ik = ICON_CPU;
          } else if (strstr(app->name, "Shader")) {
            ik = ICON_SPARKLES;
          } else if (strstr(app->name, "Notes")) {
            ik = ICON_NOTES;
          }
          draw_modernwm_icon(px, w, h, 26, ry + 22, ik, c_accent, c_sec, 1.0, true);
        }

        char name_short[64];
        snprintf(name_short, sizeof(name_short), "%.50s", app->name);
        draw_text(px, w, h, text_x, ry + 10, name_short, 1,
                  (is_sel || is_hov) ? c_star_core : c_text, 1.0, false, false, true);

        const char *exec_disp = app->exec;
        if (strcmp(app->exec, "__MODERNWM_TERMINAL__") == 0) exec_disp = "foot -e tmux (default terminal)";
        else if (strcmp(app->exec, "__MODERNWM_TUI__") == 0) exec_disp = "mwm-config-cli (modernwm config)";
        const char *tag = app->terminal ? "TERM" : (app->generic[0] ? app->generic : "APP");

        char sub_line[120];
        snprintf(sub_line, sizeof(sub_line), "%.40s * %.20s", exec_disp, tag);
        draw_text(px, w, h, text_x, ry + 26, sub_line, 1,
                  c_muted, 0.92, false, false, true);
      }

      if (is_sel) {
        draw_text(px, w, h, w - row_right_pad - 58, ry + 18, "[ENTER]", 1, c_accent, 1.0, false, false, true);
      }
    }

    if (total_rows > max_rows) {
      int sb_x = w - 10;
      int sb_y = list_y + 2;
      int sb_h = (footer_y - list_y) - 4;
      draw_styled_rounded_rect(px, w, h, sb_x, sb_y, 6, sb_h, 3, c_void, 0.95,
                               0, server->deco_border_style, false, l_inact_a, l_inact_b, 0.0, true);
      int thumb_h = (sb_h * max_rows) / total_rows;
      if (thumb_h < 20) thumb_h = 20;
      if (thumb_h > sb_h) thumb_h = sb_h;
      int thumb_y = sb_y + ((max_scroll > 0) ? ((sb_h - thumb_h) * start_idx) / max_scroll : 0);
      draw_styled_rounded_rect(px, w, h, sb_x + 1, thumb_y, 4, thumb_h, 2, c_accent, 1.0,
                               0, server->deco_border_style, true, l_col_a, l_col_b, 0.0, true);
    }
  }

  fill_rect(px, w, h, 2, footer_y, w - 4, 1, c_border, 1.0, true);
  fill_rect(px, w, h, 2, footer_y + 1, w - 4, h - footer_y - 3, c_panel, 0.96, true);
  draw_text(px, w, h, 14, footer_y + 12,
            "ENTER/CLICK: LAUNCH   WHEEL/ARROWS: SCROLL   ESC: CLOSE", 1,
            c_muted, 0.92, false, false, true);
  char cnt_lbl[24];
  snprintf(cnt_lbl, sizeof(cnt_lbl), "%d APPS", filtered_count);
  int cw = text_width_px(cnt_lbl, 1);
  draw_text(px, w, h, w - 14 - cw, footer_y + 12, cnt_lbl, 1,
            c_accent, 1.0, false, false, true);

  mask_rounded_rect_corners(px, w, h, 1.0, 1.0, (double)(w - 2), (double)(h - 2), (double)l_round);
  draw_styled_rounded_rect(px, w, h, 0, 0, w, h, l_round, 0, 0.0, 2,
                           server->deco_border_style, true, l_col_a, l_col_b, 0.98, true);

  apply_icc_color_transform(server, px, w, h, true);
  wlr_scene_buffer_set_buffer(server->launcher_scene_buf, &buf->base);
  wlr_scene_buffer_set_dest_size(server->launcher_scene_buf, w, h);
  wlr_buffer_drop(&buf->base);
}

bool modernwm_launcher_hit_test(struct modernwm_server *server, int out_w, int out_h,
                              double sx, double sy,
                              const int *filtered_indices, int filtered_count,
                              int *out_clicked_app_idx, bool *out_close_btn) {
  *out_clicked_app_idx = -1;
  *out_close_btn = false;
  if (!server->launcher_open) return false;

  int wx = (out_w - MODERNWM_LAUNCHER_W) / 2;
  int wy = (out_h - MODERNWM_LAUNCHER_H) / 2;
  if (wx < 8) wx = 8;
  if (wy < 8) wy = 8;
  double lx = sx - wx;
  double ly = sy - wy;

  if (lx < 0.0 || lx > MODERNWM_LAUNCHER_W || ly < 0.0 || ly > MODERNWM_LAUNCHER_H) {
    return false;
  }

  if (lx >= MODERNWM_LAUNCHER_W - 36 && lx <= MODERNWM_LAUNCHER_W - 10 &&
      ly >= 7.0 && ly <= 33.0) {
    *out_close_btn = true;
    return true;
  }

  int search_y = 39;
  int list_y = search_y + 39;
  int footer_y = MODERNWM_LAUNCHER_H - 32;
  int max_rows = (footer_y - list_y) / 44;
  if (max_rows < 1) max_rows = 1;

  bool has_query = (server->launcher_query[0] != '\0');
  int total_rows = filtered_count + (has_query ? 1 : 0);
  int max_scroll = total_rows > max_rows ? (total_rows - max_rows) : 0;
  int start_idx = server->launcher_scroll;
  if (start_idx < 0) start_idx = 0;
  if (start_idx > max_scroll) start_idx = max_scroll;

  if (lx >= 2.0 && lx <= MODERNWM_LAUNCHER_W - 14 && ly >= list_y && ly < footer_y) {
    int row = (int)((ly - list_y) / 44.0);
    if (row >= 0 && row < max_rows) {
      int fidx = start_idx + row;
      if (fidx >= 0 && fidx < filtered_count) {
        *out_clicked_app_idx = filtered_indices[fidx];
        return true;
      }
      if (has_query && fidx == filtered_count) {
        *out_clicked_app_idx = -2;
        return true;
      }
    }
  }

  return true;
}
