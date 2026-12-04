/*
 * mbar_overlays.c - Unified System Menu & Graphical App Launcher Overlays for mbar
 * Copyright (c) 2026 ModernWM Contributors — MIT License
 *
 * Maps an on-demand Wayland layer-shell overlay surface (namespace "mbar-overlay",
 * exclusive keyboard interactivity) styled with the active ModernWM palette and
 * border decoration. Replaces the separate mmenu binary and compositor-embedded
 * XP menu / launcher with a single fast external Wayland shell.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mbar_internal.h"

#include <ctype.h>
#include <linux/input-event-codes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-keysyms.h>

static void ov_add_zone(MbarApp *app, int x, int y, int w, int h,
                        MbarMenuActionKind kind, int arg, const char *title) {
  if (app->ov_zone_count >= MBAR_MENU_MAX_ZONES) return;
  MbarMenuZone *z = &app->ov_zones[app->ov_zone_count++];
  z->x = x;
  z->y = y;
  z->w = w;
  z->h = h;
  z->kind = kind;
  z->arg = arg;
  modernwm_safe_copy(z->title, sizeof(z->title), title);
}

static void launcher_refresh_matches(MbarApp *app) {
  app->launcher_match_count = mbar_launcher_filter(
      &app->launcher_idx, app->launcher_query,
      app->launcher_matches, MBAR_LAUNCHER_MAX_APPS);
  if (app->launcher_match_count <= 0) {
    app->launcher_selected = 0;
    app->launcher_scroll = 0;
  } else {
    if (app->launcher_selected >= app->launcher_match_count) {
      app->launcher_selected = app->launcher_match_count - 1;
    }
    if (app->launcher_selected < 0) app->launcher_selected = 0;
    if (app->launcher_selected < app->launcher_scroll) {
      app->launcher_scroll = app->launcher_selected;
    }
    if (app->launcher_selected >= app->launcher_scroll + MBAR_LAUNCHER_VISIBLE_ROWS) {
      app->launcher_scroll = app->launcher_selected - MBAR_LAUNCHER_VISIBLE_ROWS + 1;
    }
  }
}

static void launcher_launch_selected(MbarApp *app) {
  if (app->launcher_match_count > 0 &&
      app->launcher_selected >= 0 &&
      app->launcher_selected < app->launcher_match_count) {
    const MbarLauncherEntry *e =
        &app->launcher_idx.entries[app->launcher_matches[app->launcher_selected].idx];
    mbar_launcher_launch(e->exec, e->terminal);
    mbar_overlay_close(app);
    return;
  }
  /* Allow running raw command typed into the search bar if no desktop entry matched */
  if (app->launcher_query[0]) {
    mbar_launcher_launch(app->launcher_query, false);
    mbar_overlay_close(app);
  }
}

static void ov_layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                               uint32_t serial, uint32_t w, uint32_t h) {
  MbarApp *app = data;
  if (w > 0 && w <= 8192) app->ov_w = (int)w;
  if (h > 0 && h <= 8192) app->ov_h = (int)h;
  zwlr_layer_surface_v1_ack_configure(ls, serial);
  app->ov_configured = true;
  app->ov_dirty = true;
}

static void ov_layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
  (void)ls;
  MbarApp *app = data;
  mbar_overlay_close(app);
}

static const struct zwlr_layer_surface_v1_listener g_ov_layer_listener = {
    .configure = ov_layer_configure,
    .closed = ov_layer_closed,
};

void mbar_overlay_close(MbarApp *app) {
  if (!app) return;
  if (app->ptr_surface && app->ptr_surface == app->ov_surface) {
    app->ptr_surface = NULL;
  }
  if (app->ov_layer_surface) {
    zwlr_layer_surface_v1_destroy(app->ov_layer_surface);
    app->ov_layer_surface = NULL;
  }
  if (app->ov_surface) {
    wl_surface_destroy(app->ov_surface);
    app->ov_surface = NULL;
  }
  app->ov_mode = MBAR_OV_NONE;
  app->ov_configured = false;
  app->ov_dirty = false;
  app->ov_hover_idx = -1;
  app->ov_zone_count = 0;
  app->launcher_close_hover = false;
  if (app->ov_standalone) {
    app->running = false;
  }
}

void mbar_overlay_open(MbarApp *app, MbarOverlayMode mode) {
  if (!app || mode == MBAR_OV_NONE) return;
  if (!app->compositor || !app->shm || !app->layer_shell) return;

  bool was_standalone = app->ov_standalone;
  if (app->ov_surface || app->ov_layer_surface) {
    /* Temporarily prevent closing from terminating a standalone invocation */
    app->ov_standalone = false;
    mbar_overlay_close(app);
    app->ov_standalone = was_standalone;
  }

  app->ov_mode = mode;
  app->ov_configured = false;
  app->ov_dirty = true;
  app->ov_hover_idx = -1;
  app->ov_zone_count = 0;
  app->launcher_close_hover = false;

  if (mode == MBAR_OV_MENU) {
    mbar_poll_ipc_state(app);
    app->ov_w = MBAR_MENU_W;
    app->ov_h = MBAR_MENU_H;
  } else {
    if (!app->launcher_idx.loaded) {
      mbar_launcher_index_load(&app->launcher_idx, true);
    }
    app->launcher_query[0] = '\0';
    app->launcher_selected = 0;
    app->launcher_scroll = 0;
    launcher_refresh_matches(app);
    app->ov_w = MBAR_LAUNCHER_W;
    app->ov_h = MBAR_LAUNCHER_H;
  }

  app->ov_surface = wl_compositor_create_surface(app->compositor);
  if (!app->ov_surface) {
    app->ov_mode = MBAR_OV_NONE;
    return;
  }
  app->ov_layer_surface = zwlr_layer_shell_v1_get_layer_surface(
      app->layer_shell, app->ov_surface, NULL,
      ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
      mode == MBAR_OV_MENU ? "mbar-menu" : "mbar-launcher");
  if (!app->ov_layer_surface) {
    wl_surface_destroy(app->ov_surface);
    app->ov_surface = NULL;
    app->ov_mode = MBAR_OV_NONE;
    return;
  }

  zwlr_layer_surface_v1_add_listener(app->ov_layer_surface, &g_ov_layer_listener, app);
  zwlr_layer_surface_v1_set_size(app->ov_layer_surface,
                                 (uint32_t)app->ov_w, (uint32_t)app->ov_h);
  if (mode == MBAR_OV_MENU) {
    int bar_off = app->cfg.floating ? 46 : 38;
    uint32_t anchor = (app->cfg.bottom ? ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM
                                       : ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP) |
                      ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    zwlr_layer_surface_v1_set_anchor(app->ov_layer_surface, anchor);
    zwlr_layer_surface_v1_set_margin(app->ov_layer_surface,
                                     app->cfg.bottom ? 0 : bar_off,
                                     0,
                                     app->cfg.bottom ? bar_off : 0,
                                     10);
  } else {
    /* Centered launcher overlay */
    zwlr_layer_surface_v1_set_anchor(app->ov_layer_surface, 0);
    zwlr_layer_surface_v1_set_margin(app->ov_layer_surface, 0, 0, 0, 0);
  }
  zwlr_layer_surface_v1_set_exclusive_zone(app->ov_layer_surface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      app->ov_layer_surface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
  wl_surface_commit(app->ov_surface);
}

void mbar_overlay_toggle(MbarApp *app, MbarOverlayMode mode) {
  if (!app || mode == MBAR_OV_NONE) return;
  if (app->ov_mode == mode) {
    mbar_overlay_close(app);
  } else {
    mbar_overlay_open(app, mode);
  }
}

static void ov_execute_menu_zone(MbarApp *app, const MbarMenuZone *z) {
  switch (z->kind) {
  case MBAR_MENU_ACT_CLOSE:
    mbar_overlay_close(app);
    return;
  case MBAR_MENU_ACT_LAUNCHER:
    /* Seamlessly switch in-place to the built-in graphical app launcher */
    mbar_overlay_open(app, MBAR_OV_LAUNCHER);
    return;
  case MBAR_MENU_ACT_TERMINAL: {
    const char *term = mbar_detect_terminal();
    char *const fb[] = {(char *)term, NULL};
    mbar_ipc_exec_or_fallback(term, fb);
    break;
  }
  case MBAR_MENU_ACT_BROWSER: {
    const char *br = mbar_has_executable("firefox") ? "firefox"
                   : (mbar_has_executable("chromium") ? "chromium"
                   : (mbar_has_executable("brave") ? "brave" : NULL));
    if (br) {
      char *const fb[] = {(char *)br, NULL};
      mbar_ipc_exec_or_fallback(br, fb);
    } else {
      char *const fb[] = {"xdg-open", "https://", NULL};
      mbar_ipc_exec_or_fallback("xdg-open https://", fb);
    }
    break;
  }
  case MBAR_MENU_ACT_FILES: {
    static const char *const gui_fms[] = {"dolphin", "thunar", "nautilus", "nemo",
                                          "pcmanfm-qt", "pcmanfm", "caja",
                                          "cosmic-files", "spacefm", NULL};
    static const char *const tui_fms[] = {"yazi", "lf", "ranger", "nnn", "mc", "vifm", NULL};
    const char *gui_fm = NULL;
    for (int i = 0; gui_fms[i]; i++) {
      if (mbar_has_executable(gui_fms[i])) { gui_fm = gui_fms[i]; break; }
    }
    const char *tui_fm = NULL;
    if (!gui_fm) {
      for (int i = 0; tui_fms[i]; i++) {
        if (mbar_has_executable(tui_fms[i])) { tui_fm = tui_fms[i]; break; }
      }
    }
    if (gui_fm) {
      char *const fb[] = {(char *)gui_fm, NULL};
      mbar_ipc_exec_or_fallback(gui_fm, fb);
    } else if (tui_fm) {
      mbar_launcher_launch(tui_fm, true);
    } else {
      const char *home = getenv("HOME");
      if (!home || !home[0]) home = "/";
      char *const fb[] = {"xdg-open", (char *)home, NULL};
      char req[512];
      snprintf(req, sizeof(req), "xdg-open \"%s\"", home);
      mbar_ipc_exec_or_fallback(req, fb);
    }
    break;
  }
  case MBAR_MENU_ACT_CONFIG: {
    char *const argv[] = {"mwm-config-cli", NULL};
    mbar_spawn_argv(argv);
    break;
  }
  case MBAR_MENU_ACT_WALLPAPER: {
    char *const argv[] = {"mwm-config-cli", "--tab", "wallpaper", NULL};
    mbar_spawn_argv(argv);
    break;
  }
  case MBAR_MENU_ACT_CYCLE_LAYOUT:
    mbar_ipc_request("cycle_layout", NULL, 0);
    mbar_poll_ipc_state(app);
    app->dirty = true;
    break;
  case MBAR_MENU_ACT_RELOAD:
    mbar_ipc_request("reload", NULL, 0);
    break;
  case MBAR_MENU_ACT_SWITCH_WS: {
    char cmd[48];
    snprintf(cmd, sizeof(cmd), "switch_workspace %d", z->arg);
    mbar_ipc_request(cmd, NULL, 0);
    mbar_poll_ipc_state(app);
    app->dirty = true;
    break;
  }
  case MBAR_MENU_ACT_EXIT:
    mbar_ipc_request("exit", NULL, 0);
    break;
  default:
    break;
  }
  mbar_overlay_close(app);
}

static void render_menu_overlay(MbarApp *app, cairo_t *cr, PangoLayout *layout, int w, int h) {
  const MbarConfig *c = &app->cfg;
  double r = c->rounding < 0 ? 0 : (c->rounding > 12 ? 12 : c->rounding);
  double bw = c->border_size > 0 ? (c->border_size > 4 ? 4.0 : c->border_size) : 2.0;

  app->ov_zone_count = 0;

  mbar_draw_styled_box(cr, c, 1, 1, w - 2, h - 2, r,
                       c->surface_bg, 0.97, c->border_a, c->border_b, 1.0, bw);
  mbar_draw_styled_box(cr, c, 2, 2, w - 4, 52, r > 2 ? r - 2 : 0,
                       c->panel_bg, 0.96, c->border_col, c->border_col, 0.0, 0.0);

  /* [M] badge */
  mbar_draw_styled_box(cr, c, 12, 13, 28, 28, 5.0,
                       c->accent, 1.0, c->border_a, c->border_b, 0.95, 1.5);
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 12", 20, 17, c->void_bg, "M");
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 11", 50, 11, c->text, "MODERNWM");
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace 8", 50, 30, c->sec, "SYSTEM MENU // MBAR SHELL");

  /* [X] close */
  bool hov_close = (app->ov_hover_idx == 0);
  mbar_draw_styled_box(cr, c, w - 34, 15, 22, 22, 4.0,
                       hov_close ? c->accent : c->void_bg, 0.95,
                       c->border_a, c->border_b, 0.9, 1.0);
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 9", w - 27, 19,
                  hov_close ? c->void_bg : c->accent, "X");
  ov_add_zone(app, w - 34, 15, 22, 22, MBAR_MENU_ACT_CLOSE, 0, "Close");

  int left_w = 250;
  int body_y = 56;
  int footer_y = h - 40;
  mbar_draw_styled_box(cr, c, 2, body_y, left_w, footer_y - body_y, 0.0,
                       c->void_bg, 0.95, c->border_col, c->border_col, 0.0, 0.0);
  mbar_draw_styled_box(cr, c, 3 + left_w, body_y, w - 5 - left_w, footer_y - body_y, 0.0,
                       c->panel_bg, 0.95, c->border_col, c->border_col, 0.0, 0.0);

  static const struct {
    const char *title;
    const char *sub;
    MbarMenuActionKind kind;
  } left_items[5] = {
      {"APP LAUNCHER", "Instant Fuzzy App Search", MBAR_MENU_ACT_LAUNCHER},
      {"TERMINAL", "Wayland Shell / Tmux", MBAR_MENU_ACT_TERMINAL},
      {"WEB BROWSER", "Default Browser", MBAR_MENU_ACT_BROWSER},
      {"FILE MANAGER", "Browse Home & Shortcuts", MBAR_MENU_ACT_FILES},
      {"MODERNWM CONFIG", "mwm-config-cli Studio", MBAR_MENU_ACT_CONFIG},
  };

  for (int i = 0; i < 5; i++) {
    int ry = 66 + i * 56;
    int zid = app->ov_zone_count;
    bool hov = (app->ov_hover_idx == zid);
    mbar_draw_styled_box(cr, c, 10, ry, left_w - 16, 48, 5.0,
                         hov ? c->accent : c->panel_bg, 0.96,
                         hov ? c->border_a : c->border_col,
                         hov ? c->border_b : c->border_col, 0.9, 1.0);
    mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 9", 18, ry + 9,
                    hov ? c->void_bg : c->text, left_items[i].title);
    mbar_draw_label(cr, layout, "JetBrains Mono, Monospace 8", 18, ry + 25,
                    hov ? c->void_bg : c->muted, left_items[i].sub);
    ov_add_zone(app, 10, ry, left_w - 16, 48, left_items[i].kind, i, left_items[i].title);
  }

  int rx = left_w + 10;
  int rw = w - rx - 10;
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 8", rx, 62, c->sec, "WORKSPACES");

  int shown = app->workspace_count < MBAR_MENU_MAX_WS ? app->workspace_count : MBAR_MENU_MAX_WS;
  int cols = 3;
  int gap = 6;
  int cw = (rw - gap * (cols - 1)) / cols;
  int ch = 46;
  for (int i = 0; i < shown; i++) {
    int col = i % cols;
    int row = i / cols;
    int bx = rx + col * (cw + gap);
    int by = 82 + row * (ch + gap);
    int zid = app->ov_zone_count;
    bool hov = (app->ov_hover_idx == zid);
    bool sb = app->workspaces[i].sandboxed;
    MbarRgb sb_col = app->workspaces[i].sandbox_persistent
                         ? (MbarRgb){0.06, 0.73, 0.51}
                         : (MbarRgb){0.96, 0.62, 0.04};
    char lbl[32];
    snprintf(lbl, sizeof(lbl), "WS %d", app->workspaces[i].index + 1);
    MbarRgb border_c = sb ? sb_col : (app->workspaces[i].active ? c->accent : c->border_col);
    mbar_draw_styled_box(cr, c, bx, by, cw, ch, 5.0,
                         hov ? c->accent : (app->workspaces[i].active ? c->surface_bg : c->void_bg),
                         0.96, border_c, sb ? sb_col : c->border_b, 0.95,
                         (app->workspaces[i].active || sb) ? 1.4 : 1.0);
    if (sb) {
      mbar_draw_shield_icon(cr, bx + cw - 11.0, by + 11.0, 9.5, hov ? c->void_bg : sb_col);
    }
    MbarRgb txt_c = hov ? c->void_bg : (sb ? sb_col : (app->workspaces[i].active ? c->accent : c->text));
    mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 9", bx + 8, by + 14, txt_c, lbl);
    ov_add_zone(app, bx, by, cw, ch, MBAR_MENU_ACT_SWITCH_WS, app->workspaces[i].index, lbl);
  }

  static const struct {
    const char *label;
    MbarMenuActionKind kind;
    bool highlight;
  } right_acts[3] = {
      {"CYCLE TILING LAYOUT", MBAR_MENU_ACT_CYCLE_LAYOUT, false},
      {"RELOAD CONFIG", MBAR_MENU_ACT_RELOAD, false},
      {"WALLPAPER PICKER", MBAR_MENU_ACT_WALLPAPER, true},
  };

  int ay0 = footer_y - 96;
  for (int i = 0; i < 3; i++) {
    int ay = ay0 + i * 28;
    int zid = app->ov_zone_count;
    bool hov = (app->ov_hover_idx == zid);
    MbarRgb f = hov ? c->accent : c->void_bg;
    MbarRgb tc = hov ? c->void_bg : (right_acts[i].highlight ? c->accent : c->text);
    mbar_draw_styled_box(cr, c, rx, ay, rw, 24, 4.0, f, 0.96,
                         right_acts[i].highlight ? c->accent : c->border_col,
                         c->border_b, 0.9, 1.0);
    mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 8", rx + 8, ay + 6, tc, right_acts[i].label);
    ov_add_zone(app, rx, ay, rw, 24, right_acts[i].kind, i, right_acts[i].label);
  }

  /* Footer */
  mbar_draw_styled_box(cr, c, 2, footer_y, w - 4, h - footer_y - 2, 0.0,
                       c->panel_bg, 0.96, c->border_col, c->border_col, 0.0, 0.0);
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace 8", 12, footer_y + 13, c->muted,
                  "MODERNWM WAYLAND SESSION");

  int ez = app->ov_zone_count;
  bool hov_exit = (app->ov_hover_idx == ez);
  mbar_draw_styled_box(cr, c, w - 134, footer_y + 8, 122, 24, 4.0,
                       hov_exit ? c->accent : c->void_bg, 0.96,
                       c->border_a, c->border_b, 0.9, 1.0);
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 8", w - 122, footer_y + 14,
                  hov_exit ? c->void_bg : c->accent, "EXIT COMPOSITOR");
  ov_add_zone(app, w - 134, footer_y + 8, 122, 24, MBAR_MENU_ACT_EXIT, 0, "EXIT");
}

static void render_launcher_overlay(MbarApp *app, cairo_t *cr, PangoLayout *layout, int w, int h) {
  const MbarConfig *c = &app->cfg;
  double r = c->rounding < 0 ? 0 : (c->rounding > 12 ? 12 : c->rounding);
  double bw = c->border_size > 0 ? (c->border_size > 4 ? 4.0 : c->border_size) : 2.0;

  mbar_draw_styled_box(cr, c, 1, 1, w - 2, h - 2, r,
                       c->surface_bg, 0.97, c->border_a, c->border_b, 1.0, bw);

  /* Header */
  mbar_draw_styled_box(cr, c, 2, 2, w - 4, 42, r > 2 ? r - 2 : 0,
                       c->panel_bg, 0.96, c->border_col, c->border_col, 0.0, 0.0);
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 10", 14, 14, c->accent,
                  "MODERNWM // APP LAUNCHER");
  char cnt_lbl[48];
  snprintf(cnt_lbl, sizeof(cnt_lbl), "%d/%d APPS",
           app->launcher_match_count, app->launcher_idx.count);
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace 8", w - 140, 16, c->muted, cnt_lbl);

  /* [X] close button */
  app->launcher_close_x = w - 34;
  app->launcher_close_y = 11;
  app->launcher_close_w = 22;
  app->launcher_close_h = 22;
  mbar_draw_styled_box(cr, c, app->launcher_close_x, app->launcher_close_y,
                       app->launcher_close_w, app->launcher_close_h, 4.0,
                       app->launcher_close_hover ? c->accent : c->void_bg, 0.95,
                       c->border_a, c->border_b, 0.9, 1.0);
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 9",
                  app->launcher_close_x + 7, app->launcher_close_y + 4,
                  app->launcher_close_hover ? c->void_bg : c->accent, "X");

  /* Search input bar */
  int sx = 12, sy = 52, sw = w - 24, sh = 36;
  mbar_draw_styled_box(cr, c, sx, sy, sw, sh, 6.0,
                       c->void_bg, 0.98, c->accent, c->sec, 0.95, 1.4);
  char qdisp[MBAR_LAUNCHER_MAX_QUERY + 32];
  if (app->launcher_query[0]) {
    snprintf(qdisp, sizeof(qdisp), "> %s_", app->launcher_query);
    mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 10", sx + 12, sy + 9, c->text, qdisp);
  } else {
    mbar_draw_label(cr, layout, "JetBrains Mono, Monospace 10", sx + 12, sy + 9, c->muted,
                    "> Type to filter apps or enter command...");
  }

  /* Results list */
  int list_y = 98;
  app->launcher_list_y = list_y;
  int row_h = MBAR_LAUNCHER_ROW_H;

  if (app->launcher_match_count == 0) {
    char empty_msg[192];
    if (app->launcher_query[0]) {
      snprintf(empty_msg, sizeof(empty_msg),
               "No desktop match — press Enter to run: %.80s", app->launcher_query);
    } else {
      snprintf(empty_msg, sizeof(empty_msg), "No applications indexed");
    }
    mbar_draw_label(cr, layout, "JetBrains Mono, Monospace 9", 18, list_y + 12, c->muted, empty_msg);
  } else {
    for (int row = 0; row < MBAR_LAUNCHER_VISIBLE_ROWS; row++) {
      int mi = app->launcher_scroll + row;
      if (mi >= app->launcher_match_count) break;
      const MbarLauncherEntry *e = &app->launcher_idx.entries[app->launcher_matches[mi].idx];
      int ry = list_y + row * row_h;
      bool sel = (mi == app->launcher_selected);
      bool hov = (app->ov_hover_idx == mi);
      if (sel || hov) {
        mbar_draw_styled_box(cr, c, 12, ry + 1, w - 24, row_h - 3, 5.0,
                             sel ? c->accent : c->panel_bg,
                             sel ? 0.95 : 0.85,
                             sel ? c->border_a : c->border_col,
                             sel ? c->border_b : c->border_col,
                             0.9, 1.0);
      }

      /* Badge: [APP] or [BIN] or [TUI] */
      const char *badge = e->terminal ? "[TUI]" : (e->from_desktop ? "[APP]" : "[BIN]");
      MbarRgb badge_col = sel ? c->void_bg : (e->from_desktop ? c->sec : c->muted);
      mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 8", 20, ry + 9, badge_col, badge);

      /* Application name */
      char name_trunc[40];
      snprintf(name_trunc, sizeof(name_trunc), "%.34s", e->name);
      mbar_draw_label(cr, layout, "JetBrains Mono, Monospace Bold 9", 68, ry + 8,
                      sel ? c->void_bg : c->text, name_trunc);

      /* Secondary hint (generic name or exec) */
      const char *hint = e->generic[0] ? e->generic : e->exec;
      char hint_trunc[34];
      snprintf(hint_trunc, sizeof(hint_trunc), "%.28s", hint);
      mbar_draw_label(cr, layout, "JetBrains Mono, Monospace 8", w - 210, ry + 9,
                      sel ? c->void_bg : c->muted, hint_trunc);
    }
  }

  /* Footer hint bar */
  int fy = h - 30;
  mbar_draw_styled_box(cr, c, 2, fy, w - 4, 28, 0.0,
                       c->panel_bg, 0.96, c->border_col, c->border_col, 0.0, 0.0);
  mbar_draw_label(cr, layout, "JetBrains Mono, Monospace 8", 14, fy + 8, c->muted,
                  "Enter: Launch  |  Up/Down: Navigate  |  Ctrl+U: Clear  |  Esc: Close");
}

void mbar_overlay_render(MbarApp *app) {
  if (!app || app->ov_mode == MBAR_OV_NONE || !app->ov_configured || !app->shm || !app->ov_surface) {
    return;
  }
  int w = app->ov_w > 0 ? app->ov_w : (app->ov_mode == MBAR_OV_MENU ? MBAR_MENU_W : MBAR_LAUNCHER_W);
  int h = app->ov_h > 0 ? app->ov_h : (app->ov_mode == MBAR_OV_MENU ? MBAR_MENU_H : MBAR_LAUNCHER_H);
  if (w > 8192 || h > 8192) return;
  int stride = w * 4;
  size_t size = (size_t)stride * (size_t)h;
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
    munmap(data, size);
    close(fd);
    return;
  }
  cairo_t *cr = cairo_create(cs);
  if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
    if (cr) cairo_destroy(cr);
    cairo_surface_destroy(cs);
    munmap(data, size);
    close(fd);
    return;
  }
  PangoLayout *layout = pango_cairo_create_layout(cr);
  if (!layout) {
    cairo_destroy(cr);
    cairo_surface_destroy(cs);
    munmap(data, size);
    close(fd);
    return;
  }

  if (app->ov_mode == MBAR_OV_MENU) {
    render_menu_overlay(app, cr, layout, w, h);
  } else {
    render_launcher_overlay(app, cr, layout, w, h);
  }

  cairo_surface_flush(cs);
  g_object_unref(layout);
  cairo_destroy(cr);
  cairo_surface_destroy(cs);
  munmap(data, size);

  struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);
  if (!pool) {
    close(fd);
    return;
  }
  struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, w, h, stride, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  if (!buf) return;

  wl_buffer_add_listener(buf, &g_mbar_buf_listener, NULL);
  wl_surface_attach(app->ov_surface, buf, 0, 0);
  wl_surface_damage_buffer(app->ov_surface, 0, 0, w, h);
  wl_surface_commit(app->ov_surface);
  app->ov_dirty = false;
}

void mbar_overlay_pointer_motion(MbarApp *app, double x, double y) {
  if (!app || app->ov_mode == MBAR_OV_NONE) return;
  if (app->ov_mode == MBAR_OV_MENU) {
    int nh = -1;
    for (int i = 0; i < app->ov_zone_count; i++) {
      const MbarMenuZone *z = &app->ov_zones[i];
      if (x >= z->x && x <= z->x + z->w && y >= z->y && y <= z->y + z->h) {
        nh = i;
        break;
      }
    }
    if (nh != app->ov_hover_idx) {
      app->ov_hover_idx = nh;
      app->ov_dirty = true;
    }
  } else if (app->ov_mode == MBAR_OV_LAUNCHER) {
    bool chov = (x >= app->launcher_close_x &&
                 x <= app->launcher_close_x + app->launcher_close_w &&
                 y >= app->launcher_close_y &&
                 y <= app->launcher_close_y + app->launcher_close_h);
    int nh = -1;
    if (x >= 12 && x <= app->ov_w - 12 && y >= app->launcher_list_y) {
      int row = (int)((y - app->launcher_list_y) / MBAR_LAUNCHER_ROW_H);
      if (row >= 0 && row < MBAR_LAUNCHER_VISIBLE_ROWS) {
        int mi = app->launcher_scroll + row;
        if (mi >= 0 && mi < app->launcher_match_count) nh = mi;
      }
    }
    if (nh != app->ov_hover_idx || chov != app->launcher_close_hover) {
      app->ov_hover_idx = nh;
      app->launcher_close_hover = chov;
      app->ov_dirty = true;
    }
  }
}

void mbar_overlay_pointer_button(MbarApp *app, uint32_t button, uint32_t state) {
  if (!app || app->ov_mode == MBAR_OV_NONE) return;
  if (button != BTN_LEFT || state != WL_POINTER_BUTTON_STATE_PRESSED) return;

  if (app->ov_mode == MBAR_OV_MENU) {
    for (int i = 0; i < app->ov_zone_count; i++) {
      const MbarMenuZone *z = &app->ov_zones[i];
      if (app->ptr_x >= z->x && app->ptr_x <= z->x + z->w &&
          app->ptr_y >= z->y && app->ptr_y <= z->y + z->h) {
        ov_execute_menu_zone(app, z);
        return;
      }
    }
  } else if (app->ov_mode == MBAR_OV_LAUNCHER) {
    if (app->ptr_x >= app->launcher_close_x &&
        app->ptr_x <= app->launcher_close_x + app->launcher_close_w &&
        app->ptr_y >= app->launcher_close_y &&
        app->ptr_y <= app->launcher_close_y + app->launcher_close_h) {
      mbar_overlay_close(app);
      return;
    }
    if (app->ptr_x >= 12 && app->ptr_x <= app->ov_w - 12 &&
        app->ptr_y >= app->launcher_list_y) {
      int row = (int)((app->ptr_y - app->launcher_list_y) / MBAR_LAUNCHER_ROW_H);
      if (row >= 0 && row < MBAR_LAUNCHER_VISIBLE_ROWS) {
        int mi = app->launcher_scroll + row;
        if (mi >= 0 && mi < app->launcher_match_count) {
          app->launcher_selected = mi;
          launcher_launch_selected(app);
        }
      }
    }
  }
}

void mbar_overlay_pointer_axis(MbarApp *app, double dv) {
  if (!app || app->ov_mode != MBAR_OV_LAUNCHER) return;
  if (app->launcher_match_count <= 0) return;
  int step = dv > 0.0 ? 1 : (dv < 0.0 ? -1 : 0);
  if (step == 0) return;
  int next = app->launcher_selected + step;
  if (next < 0) next = 0;
  if (next >= app->launcher_match_count) next = app->launcher_match_count - 1;
  if (next != app->launcher_selected) {
    app->launcher_selected = next;
    if (app->launcher_selected < app->launcher_scroll) {
      app->launcher_scroll = app->launcher_selected;
    } else if (app->launcher_selected >= app->launcher_scroll + MBAR_LAUNCHER_VISIBLE_ROWS) {
      app->launcher_scroll = app->launcher_selected - MBAR_LAUNCHER_VISIBLE_ROWS + 1;
    }
    app->ov_dirty = true;
  }
}

void mbar_overlay_pointer_leave(MbarApp *app) {
  if (!app || app->ov_mode == MBAR_OV_NONE) return;
  if (app->ov_hover_idx != -1 || app->launcher_close_hover) {
    app->ov_hover_idx = -1;
    app->launcher_close_hover = false;
    app->ov_dirty = true;
  }
}

void mbar_overlay_key(MbarApp *app, uint32_t key, uint32_t state) {
  if (!app || app->ov_mode == MBAR_OV_NONE) return;
  if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;

  xkb_keysym_t sym = XKB_KEY_NoSymbol;
  if (app->xkb_state) {
    sym = xkb_state_key_get_one_sym(app->xkb_state, key + 8);
  }

  /* Escape closes either overlay */
  if (sym == XKB_KEY_Escape || key == KEY_ESC) {
    mbar_overlay_close(app);
    return;
  }

  if (app->ov_mode == MBAR_OV_MENU) {
    if (sym == XKB_KEY_q || sym == XKB_KEY_Q) {
      mbar_overlay_close(app);
    } else if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
      if (app->ov_hover_idx >= 0 && app->ov_hover_idx < app->ov_zone_count) {
        ov_execute_menu_zone(app, &app->ov_zones[app->ov_hover_idx]);
      } else {
        mbar_overlay_open(app, MBAR_OV_LAUNCHER);
      }
    }
    return;
  }

  /* Graphical launcher keyboard navigation & live search */
  if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter || key == KEY_ENTER) {
    launcher_launch_selected(app);
    return;
  }
  if (sym == XKB_KEY_Up || key == KEY_UP) {
    if (app->launcher_selected > 0) {
      app->launcher_selected--;
      if (app->launcher_selected < app->launcher_scroll) {
        app->launcher_scroll = app->launcher_selected;
      }
      app->ov_dirty = true;
    }
    return;
  }
  if (sym == XKB_KEY_Down || key == KEY_DOWN) {
    if (app->launcher_selected + 1 < app->launcher_match_count) {
      app->launcher_selected++;
      if (app->launcher_selected >= app->launcher_scroll + MBAR_LAUNCHER_VISIBLE_ROWS) {
        app->launcher_scroll = app->launcher_selected - MBAR_LAUNCHER_VISIBLE_ROWS + 1;
      }
      app->ov_dirty = true;
    }
    return;
  }
  if (sym == XKB_KEY_Page_Up || key == KEY_PAGEUP) {
    app->launcher_selected -= MBAR_LAUNCHER_VISIBLE_ROWS;
    if (app->launcher_selected < 0) app->launcher_selected = 0;
    if (app->launcher_selected < app->launcher_scroll) app->launcher_scroll = app->launcher_selected;
    app->ov_dirty = true;
    return;
  }
  if (sym == XKB_KEY_Page_Down || key == KEY_PAGEDOWN) {
    app->launcher_selected += MBAR_LAUNCHER_VISIBLE_ROWS;
    if (app->launcher_selected >= app->launcher_match_count) {
      app->launcher_selected = app->launcher_match_count > 0 ? app->launcher_match_count - 1 : 0;
    }
    if (app->launcher_selected >= app->launcher_scroll + MBAR_LAUNCHER_VISIBLE_ROWS) {
      app->launcher_scroll = app->launcher_selected - MBAR_LAUNCHER_VISIBLE_ROWS + 1;
    }
    app->ov_dirty = true;
    return;
  }
  if (sym == XKB_KEY_Home || key == KEY_HOME) {
    app->launcher_selected = 0;
    app->launcher_scroll = 0;
    app->ov_dirty = true;
    return;
  }
  if (sym == XKB_KEY_End || key == KEY_END) {
    if (app->launcher_match_count > 0) {
      app->launcher_selected = app->launcher_match_count - 1;
      if (app->launcher_selected >= MBAR_LAUNCHER_VISIBLE_ROWS) {
        app->launcher_scroll = app->launcher_selected - MBAR_LAUNCHER_VISIBLE_ROWS + 1;
      }
      app->ov_dirty = true;
    }
    return;
  }
  if (sym == XKB_KEY_BackSpace || key == KEY_BACKSPACE) {
    size_t len = strlen(app->launcher_query);
    if (len > 0) {
      /* Step back over UTF-8 continuation bytes */
      while (len > 0 && ((unsigned char)app->launcher_query[len - 1] & 0xC0) == 0x80) len--;
      if (len > 0) len--;
      app->launcher_query[len] = '\0';
      app->launcher_selected = 0;
      app->launcher_scroll = 0;
      launcher_refresh_matches(app);
      app->ov_dirty = true;
    }
    return;
  }

  bool ctrl = app->xkb_state &&
              xkb_state_mod_name_is_active(app->xkb_state, XKB_MOD_NAME_CTRL,
                                           XKB_STATE_MODS_EFFECTIVE) > 0;
  if (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U)) {
    if (app->launcher_query[0]) {
      app->launcher_query[0] = '\0';
      app->launcher_selected = 0;
      app->launcher_scroll = 0;
      launcher_refresh_matches(app);
      app->ov_dirty = true;
    }
    return;
  }

  /* Printable UTF-8 character input */
  if (app->xkb_state && !ctrl) {
    char utf8[16];
    int n = xkb_state_key_get_utf8(app->xkb_state, key + 8, utf8, sizeof(utf8));
    if (n > 0 && (unsigned char)utf8[0] >= 0x20 && utf8[0] != 0x7f) {
      size_t cur = strlen(app->launcher_query);
      if (cur + (size_t)n < sizeof(app->launcher_query)) {
        memcpy(app->launcher_query + cur, utf8, (size_t)n);
        app->launcher_query[cur + (size_t)n] = '\0';
        app->launcher_selected = 0;
        app->launcher_scroll = 0;
        launcher_refresh_matches(app);
        app->ov_dirty = true;
      }
    }
  }
}

void mbar_overlay_cleanup(MbarApp *app) {
  if (!app) return;
  bool was_standalone = app->ov_standalone;
  app->ov_standalone = false;
  mbar_overlay_close(app);
  app->ov_standalone = was_standalone;
}
