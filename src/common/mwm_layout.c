#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mwm_layout.h"

#include <math.h>
#include <string.h>
#include <strings.h>

MwmLayoutKind mwm_layout_parse(const char *name) {
  if (!name || !name[0]) return MWM_LAYOUT_DWINDLE;
  if (strcasecmp(name, "fibonacci") == 0 || strcasecmp(name, "spiral") == 0 ||
      strcasecmp(name, "golden") == 0) {
    return MWM_LAYOUT_FIBONACCI;
  }
  if (strcasecmp(name, "master") == 0 || strcasecmp(name, "master-stack") == 0) {
    return MWM_LAYOUT_MASTER;
  }
  if (strcasecmp(name, "centered-master") == 0 || strcasecmp(name, "centered_master") == 0 ||
      strcasecmp(name, "center-master") == 0 || strcasecmp(name, "centered") == 0) {
    return MWM_LAYOUT_CENTERED_MASTER;
  }
  if (strcasecmp(name, "columns") == 0 || strcasecmp(name, "cols") == 0) {
    return MWM_LAYOUT_COLUMNS;
  }
  if (strcasecmp(name, "monocle") == 0 || strcasecmp(name, "fullscreen") == 0) {
    return MWM_LAYOUT_MONOCLE;
  }
  if (strcasecmp(name, "float") == 0 || strcasecmp(name, "floating") == 0) {
    return MWM_LAYOUT_FLOAT;
  }
  return MWM_LAYOUT_DWINDLE;
}

const char *mwm_layout_name(MwmLayoutKind kind) {
  switch (kind) {
    case MWM_LAYOUT_DWINDLE:         return "dwindle";
    case MWM_LAYOUT_FIBONACCI:       return "fibonacci";
    case MWM_LAYOUT_MASTER:          return "master";
    case MWM_LAYOUT_CENTERED_MASTER: return "centered-master";
    case MWM_LAYOUT_COLUMNS:         return "columns";
    case MWM_LAYOUT_MONOCLE:         return "monocle";
    case MWM_LAYOUT_FLOAT:           return "float";
  }
  return "dwindle";
}

static void set_rect(MwmRect *r, int x, int y, int w, int h, bool visible) {
  if (w < 160) w = 160;
  if (h < 120) h = 120;
  r->x = x;
  r->y = y;
  r->w = w;
  r->h = h;
  r->visible = visible;
}

int mwm_layout_solve(const MwmLayoutSpec *spec, int count, MwmRect *out_rects) {
  if (!spec || count < 0 || (count > 0 && !out_rects)) return -1;
  if (count == 0) return 0;

  /* Entry hardening (latent-dead-code duty): reject absurd sizes/coords
   * before any int arithmetic (area_x + g_out, area_w - 48, g_in * n, ...)
   * can overflow, instead of relying on every caller to clamp. Bounds are
   * output-class generous (65536 px covers multi-8K desktops), far above
   * anything the compositor's own clamps produce. */
  if (count > 1024) return -1;
  if (spec->area_w < 0 || spec->area_h < 0 ||
      spec->area_w > 65536 || spec->area_h > 65536) return -1;
  if (spec->area_x < -65536 || spec->area_x > 65536 ||
      spec->area_y < -65536 || spec->area_y > 65536) return -1;

  int g_out = spec->monocle_fullscreen ? 0 : spec->gaps_out;
  if (g_out < 0) g_out = 0;
  if (g_out > 4096) g_out = 4096;
  int g_in = spec->gaps_in;
  if (g_in < 0) g_in = 0;
  if (g_in > 4096) g_in = 4096;

  int ux = spec->area_x + g_out;
  int uy = spec->area_y + g_out;
  int uw = spec->area_w - g_out * 2;
  int uh = spec->area_h - g_out * 2;

  if (spec->smart_gaps && count == 1 && !spec->monocle_fullscreen) {
    ux = spec->area_x;
    uy = spec->area_y;
    uw = spec->area_w;
    uh = spec->area_h;
  }
  if (uw < 240) uw = 240;
  if (uh < 180) uh = 180;

  double master_ratio = spec->master_ratio;
  /* isfinite first: NaN comparisons are all false, so a NaN ratio would
   * otherwise slip past the range check into an llround() cast (UB). */
  if (!isfinite(master_ratio) || master_ratio < 0.25 || master_ratio > 0.85) master_ratio = 0.56;
  double spiral_ratio = spec->spiral_ratio;
  if (!isfinite(spiral_ratio) || spiral_ratio < 0.35 || spiral_ratio > 0.75) spiral_ratio = 0.618;

  if (spec->monocle_fullscreen || spec->layout == MWM_LAYOUT_MONOCLE) {
    int foc = (spec->focused_idx >= 0 && spec->focused_idx < count) ? spec->focused_idx : 0;
    for (int i = 0; i < count; i++) {
      set_rect(&out_rects[i], ux, uy, uw, uh, i == foc);
    }
    return count;
  }

  if (spec->layout == MWM_LAYOUT_FLOAT) {
    int fw = (int)(spec->area_w * 0.68);
    int fh = (int)(spec->area_h * 0.72);
    if (fw > spec->area_w - 48) fw = spec->area_w - 48;
    if (fh > spec->area_h - 48) fh = spec->area_h - 48;
    for (int i = 0; i < count; i++) {
      int fx = spec->area_x + (spec->area_w - fw) / 2 + (i * 22) % 88;
      int fy = spec->area_y + (spec->area_h - fh) / 2 + (i * 18) % 72;
      set_rect(&out_rects[i], fx, fy, fw, fh, true);
    }
    return count;
  }

  if (spec->layout == MWM_LAYOUT_MASTER) {
    if (count == 1) {
      set_rect(&out_rects[0], ux, uy, uw, uh, true);
      return 1;
    }
    int mw = (int)llround((double)(uw - g_in) * master_ratio);
    int max_mw = uw - g_in - 180;
    if (mw < 200) mw = 200;
    if (max_mw >= 200) {
      if (mw > max_mw) mw = max_mw;
    } else {
      mw = (uw - g_in) / 2;
      if (mw < 160) mw = 160;
    }
    set_rect(&out_rects[0], ux, uy, mw, uh, true);

    int stack_n = count - 1;
    int sx = ux + mw + g_in;
    int sw = uw - mw - g_in;
    if (sw < 0) sw = 0;
    int avail_h = uh - g_in * (stack_n - 1);
    int each_h = avail_h / stack_n;
    int sy = uy;
    for (int i = 1; i < count; i++) {
      int h = (i == count - 1) ? (uy + uh - sy) : each_h;
      set_rect(&out_rects[i], sx, sy, sw, h, true);
      sy += h + g_in;
    }
    return count;
  }

  if (spec->layout == MWM_LAYOUT_CENTERED_MASTER) {
    if (count == 1) {
      set_rect(&out_rects[0], ux, uy, uw, uh, true);
      return 1;
    }
    if (count == 2) {
      int mw = (int)llround((double)(uw - g_in) * master_ratio);
      int max_mw = uw - g_in - 180;
      if (mw < 200) mw = 200;
      if (max_mw >= 200) {
        if (mw > max_mw) mw = max_mw;
      } else {
        mw = (uw - g_in) / 2;
        if (mw < 160) mw = 160;
      }
      int rw2 = uw - mw - g_in;
      if (rw2 < 0) rw2 = 0;
      set_rect(&out_rects[0], ux, uy, mw, uh, true);
      set_rect(&out_rects[1], ux + mw + g_in, uy, rw2, uh, true);
      return 2;
    }
    int mw = (int)llround((double)(uw - g_in * 2) * master_ratio);
    int max_mw = uw - g_in * 2 - 320;
    if (mw < 220) mw = 220;
    if (max_mw >= 220) {
      if (mw > max_mw) mw = max_mw;
    } else {
      mw = (uw - g_in * 2) / 3;
      if (mw < 160) mw = 160;
    }
    int side_total = uw - mw - g_in * 2;
    if (side_total < 0) side_total = 0;
    int lw = side_total / 2;
    int rw_side = side_total - lw;
    int mx = ux + lw + g_in;
    int rx_side = mx + mw + g_in;
    set_rect(&out_rects[0], mx, uy, mw, uh, true);

    int left_cnt = 0, right_cnt = 0;
    for (int i = 1; i < count; i++) {
      if (i % 2 == 1) right_cnt++;
      else left_cnt++;
    }
    int li = 0, ri = 0;
    int ly = uy, ry_s = uy;
    int l_each = left_cnt > 0 ? (uh - g_in * (left_cnt - 1)) / left_cnt : uh;
    int r_each = right_cnt > 0 ? (uh - g_in * (right_cnt - 1)) / right_cnt : uh;
    for (int i = 1; i < count; i++) {
      if (i % 2 == 1) {
        int h = (ri == right_cnt - 1) ? (uy + uh - ry_s) : r_each;
        set_rect(&out_rects[i], rx_side, ry_s, rw_side, h, true);
        ry_s += h + g_in;
        ri++;
      } else {
        int h = (li == left_cnt - 1) ? (uy + uh - ly) : l_each;
        set_rect(&out_rects[i], ux, ly, lw, h, true);
        ly += h + g_in;
        li++;
      }
    }
    return count;
  }

  if (spec->layout == MWM_LAYOUT_COLUMNS) {
    int avail_w = uw - g_in * (count - 1);
    int each_w = avail_w / count;
    int cx = ux;
    for (int i = 0; i < count; i++) {
      int w = (i == count - 1) ? (ux + uw - cx) : each_w;
      set_rect(&out_rects[i], cx, uy, w, uh, true);
      cx += w + g_in;
    }
    return count;
  }

  if (spec->layout == MWM_LAYOUT_FIBONACCI) {
    int rx = ux, ry = uy, rw = uw, rh = uh;
    for (int i = 0; i < count; i++) {
      if (i == count - 1) {
        set_rect(&out_rects[i], rx, ry, rw, rh, true);
        break;
      }
      int dir = i % 4;
      if (dir == 0) {
        int w1 = (int)llround((double)(rw - g_in) * spiral_ratio);
        if (w1 < 160) w1 = (rw - g_in) / 2;
        if (w1 < 0) w1 = 0;
        set_rect(&out_rects[i], rx, ry, w1, rh, true);
        int step = w1 + g_in;
        if (step > rw) step = rw;
        rx += step;
        rw -= step;
      } else if (dir == 1) {
        int h1 = (int)llround((double)(rh - g_in) * spiral_ratio);
        if (h1 < 120) h1 = (rh - g_in) / 2;
        if (h1 < 0) h1 = 0;
        set_rect(&out_rects[i], rx, ry, rw, h1, true);
        int step = h1 + g_in;
        if (step > rh) step = rh;
        ry += step;
        rh -= step;
      } else if (dir == 2) {
        int w1 = (int)llround((double)(rw - g_in) * spiral_ratio);
        if (w1 < 160) w1 = (rw - g_in) / 2;
        if (w1 < 0) w1 = 0;
        int rem_w = rw - w1 - g_in;
        if (rem_w < 0) rem_w = 0;
        int x2 = rx + rem_w + ((rem_w > 0) ? g_in : 0);
        set_rect(&out_rects[i], x2, ry, w1, rh, true);
        rw = rem_w;
      } else {
        int h1 = (int)llround((double)(rh - g_in) * spiral_ratio);
        if (h1 < 120) h1 = (rh - g_in) / 2;
        if (h1 < 0) h1 = 0;
        int rem_h = rh - h1 - g_in;
        if (rem_h < 0) rem_h = 0;
        int y2 = ry + rem_h + ((rem_h > 0) ? g_in : 0);
        set_rect(&out_rects[i], rx, y2, rw, h1, true);
        rh = rem_h;
      }
    }
    return count;
  }

  /* Default: Dwindle binary space partitioning */
  int rx = ux, ry = uy, rw = uw, rh = uh;
  for (int i = 0; i < count; i++) {
    if (i == count - 1) {
      set_rect(&out_rects[i], rx, ry, rw, rh, true);
    } else if (rw >= rh) {
      int w1 = (rw - g_in) / 2;
      if (w1 < 0) w1 = 0;
      set_rect(&out_rects[i], rx, ry, w1, rh, true);
      int step = w1 + g_in;
      if (step > rw) step = rw;
      rx += step;
      rw -= step;
    } else {
      int h1 = (rh - g_in) / 2;
      if (h1 < 0) h1 = 0;
      set_rect(&out_rects[i], rx, ry, rw, h1, true);
      int step = h1 + g_in;
      if (step > rh) step = rh;
      ry += step;
      rh -= step;
    }
  }
  return count;
}

bool mwm_tx_coalesce_deadline(bool already_active, long long prev_start_ms,
                              long long now_ms, long long single_ms,
                              long long extend_ms, long long max_cap_ms,
                              long long *out_start_ms, long long *out_deadline_ms,
                              int *out_remaining_ms) {
  if (!out_start_ms || !out_deadline_ms || !out_remaining_ms) return false;
  if (single_ms <= 0 || extend_ms <= 0 || max_cap_ms < single_ms) return false;

  long long start_ms;
  long long target_deadline;
  if (!already_active) {
    start_ms = now_ms;
    target_deadline = now_ms + single_ms;
  } else {
    start_ms = prev_start_ms;
    long long max_deadline = start_ms + max_cap_ms;
    target_deadline = now_ms + extend_ms;
    if (target_deadline > max_deadline) {
      target_deadline = max_deadline;
    }
  }

  long long rem = target_deadline - now_ms;
  *out_start_ms = start_ms;
  *out_deadline_ms = target_deadline;
  if (rem <= 0) {
    *out_remaining_ms = 0;
    return false;
  }
  *out_remaining_ms = (int)rem;
  return true;
}
