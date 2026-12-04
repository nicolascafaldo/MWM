#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE
#endif

#include "modernwm-render.h"

#include <drm_fourcc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
#endif

#include "modernwm-img.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ModernWM Dark Ash palette (ARGB8888) */
#define PAL_VOID         0xFF1C2027u
#define PAL_BORDER       0xFF414A5Cu
#define PAL_ACCENT       0xFF22D3EEu
#define PAL_SECONDARY    0xFFA78BFAu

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
    if (t->w <= 4 || t->h <= 4 || !t->shadow_enabled) continue;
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
    int outer_r = (rounding > 0) ? (rounding + border_sz) : 0;

    int tx = t->x - out_x;
    int ty = t->y - out_y;
    int fx = tx - border_sz;
    int fy = ty - border_sz;
    int fw = t->w + border_sz * 2;
    int fh = t->h + border_sz * 2;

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
