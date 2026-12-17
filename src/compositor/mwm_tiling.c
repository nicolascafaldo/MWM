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

#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif

/* Deferred SIGKILL escalation scheduled on the Wayland event loop. */
struct sandbox_kill_job {
  struct wl_event_source *timer;
  int *pidfds;
  int count;
};

static int sandbox_kill_timer_cb(void *data) {
  struct sandbox_kill_job *job = data;
  for (int i = 0; i < job->count; i++) {
    if (job->pidfds[i] >= 0) {
      /* pidfd targets the exact process; no PID-recycling risk. */
      (void)syscall(SYS_pidfd_send_signal, job->pidfds[i], SIGKILL, NULL, 0);
      close(job->pidfds[i]);
    }
  }
  if (job->timer) wl_event_source_remove(job->timer);
  free(job->pidfds);
  free(job);
  return 0;
}

bool build_scene_backdrop(struct modernwm_server *server) {
  server->bg_tree = wlr_scene_tree_create(&server->scene->tree);
  server->layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND] =
      wlr_scene_tree_create(&server->scene->tree);
  server->layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM] =
      wlr_scene_tree_create(&server->scene->tree);
  server->windows_tree = wlr_scene_tree_create(&server->scene->tree);
  server->win_border_tree = wlr_scene_tree_create(&server->scene->tree);
  server->popup_tree = wlr_scene_tree_create(&server->scene->tree);
  server->hud_tree = wlr_scene_tree_create(&server->scene->tree);
  server->layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_TOP] =
      wlr_scene_tree_create(&server->scene->tree);
  server->layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY] =
      wlr_scene_tree_create(&server->scene->tree);
  server->drag_icon_tree = wlr_scene_tree_create(&server->scene->tree);
  server->lock_tree = wlr_scene_tree_create(&server->scene->tree);

  if (!server->bg_tree || !server->windows_tree || !server->win_border_tree ||
      !server->popup_tree || !server->hud_tree || !server->drag_icon_tree ||
      !server->lock_tree ||
      !server->layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND] ||
      !server->layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM] ||
      !server->layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_TOP] ||
      !server->layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY]) {
    wlr_log(WLR_ERROR, "failed to create scene tree in build_scene_backdrop");
    return false;
  }

  server->backdrop_rect = wlr_scene_rect_create(server->bg_tree, 1600, 960, COL_VOID);
  if (!server->backdrop_rect) return false;
  wlr_scene_node_set_position(&server->backdrop_rect->node, 0, 0);

  server->wallpaper_scene_buf = wlr_scene_buffer_create(server->bg_tree, NULL);
  if (!server->wallpaper_scene_buf) return false;
  wlr_scene_node_set_position(&server->wallpaper_scene_buf->node, 0, 0);

  server->win_fx_scene_buf = wlr_scene_buffer_create(server->windows_tree, NULL);
  if (!server->win_fx_scene_buf) return false;
  wlr_scene_node_set_position(&server->win_fx_scene_buf->node, 0, 0);
  wlr_scene_node_set_enabled(&server->win_fx_scene_buf->node, false);

  server->win_border_scene_buf = wlr_scene_buffer_create(server->win_border_tree, NULL);
  if (!server->win_border_scene_buf) return false;
  wlr_scene_node_set_position(&server->win_border_scene_buf->node, 0, 0);
  wlr_scene_node_set_enabled(&server->win_border_scene_buf->node, false);

  server->hud_scene_buf = wlr_scene_buffer_create(server->hud_tree, NULL);
  if (!server->hud_scene_buf) return false;
  wlr_scene_node_set_position(&server->hud_scene_buf->node, 0, 0);

  server->menu_scene_buf = wlr_scene_buffer_create(server->hud_tree, NULL);
  if (!server->menu_scene_buf) return false;
  wlr_scene_node_set_enabled(&server->menu_scene_buf->node, false);

  server->launcher_scene_buf = wlr_scene_buffer_create(server->hud_tree, NULL);
  if (!server->launcher_scene_buf) return false;
  wlr_scene_node_set_enabled(&server->launcher_scene_buf->node, false);

  server->tooltip_scene_buf = wlr_scene_buffer_create(server->hud_tree, NULL);
  if (!server->tooltip_scene_buf) return false;
  wlr_scene_node_set_enabled(&server->tooltip_scene_buf->node, false);

  server->lock_bg_rect = wlr_scene_rect_create(server->lock_tree, 1600, 960, COL_VOID);
  if (!server->lock_bg_rect) return false;
  wlr_scene_node_set_position(&server->lock_bg_rect->node, 0, 0);
  wlr_scene_node_set_enabled(&server->lock_tree->node, false);

  modernwm_render_init(server);
  return true;
}

static bool rule_matches_window(const struct modernwm_window *window,
                                const struct modernwm_window_rule *rule) {
  if (!window || !rule || !rule->match[0]) return false;
  const char *app_id = window_app_id(window);
  const char *t = window_title_str(window);
  const char *title = (t && t[0]) ? t : window->title;
  const char *kind_tag = "app";
  if (app_id && (ci_contains(app_id, "foot") || ci_contains(app_id, "alacritty") ||
                 ci_contains(app_id, "kitty") || ci_contains(app_id, "ptyxis"))) {
    kind_tag = "terminal";
  } else if (app_id && (ci_contains(app_id, "wofi") || ci_contains(app_id, "fuzzel") ||
                        ci_contains(app_id, "rofi") || ci_contains(app_id, "modernwm-launcher"))) {
    kind_tag = "launcher";
  }

  if (rule->regex_count > 0) {
    for (int i = 0; i < rule->regex_count; i++) {
      const char *lit = rule->regex_literals[i];
      if (strcmp(lit, "*") == 0) return true;
      if (rule->regex_valid[i]) {
        const char *targets[4] = {app_id, title, window->title, kind_tag};
        for (int k = 0; k < 4; k++) {
          const char *subj = targets[k];
          if (subj && subj[0] &&
              regexec(&rule->regex_patterns[i], subj, 0, NULL, 0) == 0) {
            return true;
          }
        }
      } else if (lit[0] != '\0') {
        if (ci_contains(app_id, lit) || ci_contains(title, lit) ||
            ci_contains(window->title, lit) || strcasecmp(kind_tag, lit) == 0) {
          return true;
        }
      }
    }
    return false;
  }

  char buf[128];
  snprintf(buf, sizeof(buf), "%s", rule->match);
  char *tok = buf;
  while (tok && *tok) {
    char *comma = strchr(tok, ',');
    if (comma) *comma = '\0';
    while (*tok == ' ' || *tok == '\t') tok++;
    size_t len = strlen(tok);
    while (len > 0 && (tok[len - 1] == ' ' || tok[len - 1] == '\t')) {
      tok[--len] = '\0';
    }
    if (len > 0) {
      if (strcmp(tok, "*") == 0 ||
          ci_contains(app_id, tok) ||
          ci_contains(title, tok) ||
          ci_contains(window->title, tok) ||
          strcasecmp(kind_tag, tok) == 0) {
        return true;
      }
    }
    tok = comma ? (comma + 1) : NULL;
  }
  return false;
}

/* Transient/dialog windows must not inherit the global active_opacity /
 * dim_inactive fading: xdg toplevels with a parent (Qt/KDE dialogs),
 * auth/dialog apps, and XWayland modal/transient surfaces are user-perceived
 * popups; without an explicit rule opacity they render fully opaque. */
static bool window_is_transient(const struct modernwm_window *window) {
  if (!window) return false;
  if (window->xdg_toplevel) {
    if (window->xdg_toplevel->parent != NULL) return true;
    if (is_auth_or_dialog_app(window->xdg_toplevel->app_id,
                              window->xdg_toplevel->title)) return true;
  }
#ifdef MODERNWM_HAS_XWAYLAND
  if (window->is_xwayland && window->xwayland_surface) {
    if (window->xwayland_surface->parent != NULL) return true;
    if (window->xwayland_surface->modal) return true;
  }
#endif
  return false;
}

/* A window belongs to the floating tier when it is marked floating or when
 * autotiling is disabled / float layout is selected. Tiled windows must never
 * be raised above floating windows (and xdg popups, which live in
 * popup_tree above all window trees). */
static bool window_is_float_for_layout(const struct modernwm_server *server,
                                       const struct modernwm_window *window) {
  if (!window) return false;
  if (window->is_floating) return true;
  if (!server->autotile_enabled || server->tiling_layout == MODERNWM_LAYOUT_FLOAT) return true;
  return false;
}

static void resolve_window_fx(const struct modernwm_server *server,
                                     struct modernwm_window *window,
                                     struct modernwm_tile_rect *r) {
  int rounding = server->deco_rounding;
  int border_sz = server->deco_border_size;
  bool shadow = server->deco_shadow;
  bool blur = server->deco_blur;
  bool glass = false;
  double opacity = server->deco_active_opacity;
  bool opacity_explicit = false;
  bool blur_explicit_off = false;

  /* Rule-match memo (audit F6): rule_matches_window() runs up to
   * MODERNWM_MAX_RULE_TOKENS regexec() calls per rule per match subject on
   * every commit/layout pass. The match outcome depends only on the rule
   * set generation and the (app_id, title) strings, so memoise the matched
   * rule bitmask per window keyed by exact copies of those strings. Rotating
   * titles miss and recompute; overlong strings bypass the cache entirely. */
  uint32_t matched_mask = 0;
  {
    const char *app_id = window_app_id(window);
    const char *title_str = window_title_str(window);
    bool fits = strlen(app_id) < sizeof(window->fx_cache_app_id) &&
                strlen(title_str) < sizeof(window->fx_cache_title_str);
    bool hit = fits && window->fx_cache_valid &&
               window->fx_cache_gen == server->deco_rules_gen &&
               strcmp(window->fx_cache_app_id, app_id) == 0 &&
               strcmp(window->fx_cache_title_str, title_str) == 0 &&
               strcmp(window->fx_cache_wtitle, window->title) == 0;
    if (hit) {
      matched_mask = window->fx_rules_mask;
    } else {
      for (int i = 0; i < server->deco_rule_count; i++) {
        if (rule_matches_window(window, &server->deco_rules[i])) {
          matched_mask |= (uint32_t)1u << i;
        }
      }
      if (fits) {
        modernwm_safe_copy(window->fx_cache_app_id, sizeof(window->fx_cache_app_id), app_id);
        modernwm_safe_copy(window->fx_cache_title_str, sizeof(window->fx_cache_title_str), title_str);
        modernwm_safe_copy(window->fx_cache_wtitle, sizeof(window->fx_cache_wtitle), window->title);
        window->fx_rules_mask = matched_mask;
        window->fx_cache_gen = server->deco_rules_gen;
        window->fx_cache_valid = true;
      }
    }
  }

  for (int i = 0; i < server->deco_rule_count; i++) {
    const struct modernwm_window_rule *rule = &server->deco_rules[i];
    if (!(matched_mask & ((uint32_t)1u << i))) continue;
    if (rule->rounding >= 0) rounding = rule->rounding;
    if (rule->border_size >= 0) border_sz = rule->border_size;
    if (rule->shadow == 1) shadow = true;
    else if (rule->shadow == 0) shadow = false;

    if (rule->blur == 1) {
      blur = true;
      blur_explicit_off = false;
    } else if (rule->blur == 0) {
      blur = false;
      blur_explicit_off = true;
    }
    if (rule->glassmorph == 1) {
      glass = true;
      if (!blur_explicit_off) blur = true;
    } else if (rule->glassmorph == 0) {
      glass = false;
    }
    if (rule->opacity >= 0.0) {
      opacity = rule->opacity;
      opacity_explicit = true;
    }
  }

  /* Transient/dialog windows do not inherit the global active_opacity
   * fading unless a rule explicitly sets an opacity. */
  if (!opacity_explicit && window_is_transient(window)) {
    opacity = 1.0;
  }

  r->rounding = rounding < 0 ? 0 : (rounding > 24 ? 24 : rounding);
  r->border_size = border_sz < 0 ? 0 : (border_sz > 6 ? 6 : border_sz);
  r->shadow_enabled = shadow;
  r->blur_enabled = blur;
  r->glass_enabled = glass;
  r->opacity = opacity < 0.30 ? 0.30 : (opacity > 1.0 ? 1.0 : opacity);
}

void get_usable_work_area(struct modernwm_server *server,
                                 int *ux_out, int *uy_out,
                                 int *uw_out, int *uh_out,
                                 int *ow_out, int *oh_out) {
  struct wlr_box out_box = {0};
  get_primary_output_box(server, &out_box, NULL);
  int ow = out_box.width > 0 ? out_box.width : 1600;
  int oh = out_box.height > 0 ? out_box.height : 960;
  bool builtin_hud = server->status_bar_enabled && !server->external_mbar_mapped;
  int hud_reserved = builtin_hud ? modernwm_hud_reserved_h(server) : 0;
  int area_x = out_box.x;
  int area_y = out_box.y +
               ((builtin_hud && !server->status_bar_bottom) ? hud_reserved : 0);
  int area_w = ow;
  int area_h = oh - hud_reserved;
  if (area_h < 120) area_h = 120;

  struct modernwm_output *prim = get_primary_output(server);
  if (prim && prim->usable_area.width > 0 && prim->usable_area.height > 0) {
    area_x = prim->usable_area.x;
    area_y = prim->usable_area.y;
    area_w = prim->usable_area.width;
    area_h = prim->usable_area.height;
  } else if (server->usable_area.width > 0 && server->usable_area.height > 0) {
    area_x = server->usable_area.x;
    area_y = server->usable_area.y;
    area_w = server->usable_area.width;
    area_h = server->usable_area.height;
  }
  if (ow_out) *ow_out = ow;
  if (oh_out) *oh_out = oh;
  if (ux_out) *ux_out = area_x;
  if (uy_out) *uy_out = area_y;
  if (uw_out) *uw_out = area_w;
  if (uh_out) *uh_out = area_h;
}

void compute_initial_tile_box(struct modernwm_server *server,
                                     struct modernwm_window *new_window,
                                     int *out_w, int *out_h) {
  int ax = 0, ay = 0, aw = 1600, ah = 960;
  get_usable_work_area(server, &ax, &ay, &aw, &ah, NULL, NULL);
  (void)ax;
  (void)ay;
  int g_out = server->monocle_fullscreen ? 0 : server->gaps_out;
  int g_in = server->gaps_in;
  int uw = aw - g_out * 2;
  int uh = ah - g_out * 2;
  if (uw < 240) uw = 240;
  if (uh < 180) uh = 180;

  int tiled_cnt = 1;
  struct modernwm_window *p;
  wl_list_for_each(p, &server->windows, link) {
    if (p != new_window && p->mapped && !p->is_override_redirect &&
        !p->is_floating && p->workspace_idx == new_window->workspace_idx) {
      tiled_cnt++;
    }
  }

  if (server->smart_gaps && tiled_cnt <= 1 && !server->monocle_fullscreen) {
    uw = aw > 240 ? aw : 240;
    uh = ah > 180 ? ah : 180;
  }

  if (server->monocle_fullscreen ||
      server->tiling_layout == MODERNWM_LAYOUT_MONOCLE ||
      tiled_cnt <= 1) {
    *out_w = uw;
    *out_h = uh;
    return;
  }

  if (server->tiling_layout == MODERNWM_LAYOUT_MASTER) {
    int mw = (int)llround((double)(uw - g_in) * server->master_ratio);
    if (mw < 200) mw = 200;
    if (mw > uw - g_in - 180) mw = uw - g_in - 180;
    int sw = uw - mw - g_in;
    int stack_n = tiled_cnt - 1;
    int each_h = (uh - g_in * (stack_n - 1)) / stack_n;
    int last_h = uh - (each_h + g_in) * (stack_n - 1);
    *out_w = sw > 160 ? sw : 160;
    *out_h = last_h > 120 ? last_h : 120;
    return;
  }

  if (server->tiling_layout == MODERNWM_LAYOUT_CENTERED_MASTER) {
    if (tiled_cnt == 2) {
      int mw = (int)llround((double)(uw - g_in) * server->master_ratio);
      if (mw < 200) mw = 200;
      if (mw > uw - g_in - 180) mw = uw - g_in - 180;
      int sw = uw - mw - g_in;
      *out_w = sw > 160 ? sw : 160;
      *out_h = uh > 120 ? uh : 120;
      return;
    }
    int mw = (int)llround((double)(uw - g_in * 2) * server->master_ratio);
    if (mw < 220) mw = 220;
    if (mw > uw - g_in * 2 - 320) mw = uw - g_in * 2 - 320;
    int side_total = uw - mw - g_in * 2;
    int lw = side_total / 2;
    int rw_side = side_total - lw;
    int idx = tiled_cnt - 1;
    bool on_right = (idx % 2 == 1);
    int side_cnt = 0;
    for (int i = 1; i < tiled_cnt; i++) {
      if ((i % 2 == 1) == on_right) side_cnt++;
    }
    int each_h = side_cnt > 0 ? (uh - g_in * (side_cnt - 1)) / side_cnt : uh;
    int last_h = side_cnt > 0 ? (uh - (each_h + g_in) * (side_cnt - 1)) : uh;
    int sw = on_right ? rw_side : lw;
    *out_w = sw > 160 ? sw : 160;
    *out_h = last_h > 120 ? last_h : 120;
    return;
  }

  if (server->tiling_layout == MODERNWM_LAYOUT_COLUMNS) {
    int avail_w = uw - g_in * (tiled_cnt - 1);
    int each_w = avail_w / tiled_cnt;
    int last_w = uw - (each_w + g_in) * (tiled_cnt - 1);
    *out_w = last_w > 160 ? last_w : 160;
    *out_h = uh > 120 ? uh : 120;
    return;
  }

  if (server->tiling_layout == MODERNWM_LAYOUT_FIBONACCI) {
    double ratio = (server->spiral_ratio >= 0.35 && server->spiral_ratio <= 0.75)
                       ? server->spiral_ratio : 0.618;
    int rw = uw, rh = uh;
    for (int i = 0; i < tiled_cnt - 1; i++) {
      int dir = i % 4;
      if (dir == 0 || dir == 2) {
        int w1 = (int)llround((double)(rw - g_in) * ratio);
        if (w1 < 160) w1 = (rw - g_in) / 2;
        rw -= w1 + g_in;
      } else {
        int h1 = (int)llround((double)(rh - g_in) * ratio);
        if (h1 < 120) h1 = (rh - g_in) / 2;
        rh -= h1 + g_in;
      }
    }
    *out_w = rw > 160 ? rw : 160;
    *out_h = rh > 120 ? rh : 120;
    return;
  }

  /* Dwindle last slot */
  int rw = uw, rh = uh;
  for (int i = 0; i < tiled_cnt - 1; i++) {
    if (rw >= rh) {
      rw -= (rw - g_in) / 2 + g_in;
    } else {
      rh -= (rh - g_in) / 2 + g_in;
    }
  }
  *out_w = rw > 160 ? rw : 160;
  *out_h = rh > 120 ? rh : 120;
}

static void apply_scene_tree_opacity(struct wlr_scene_node *node, float opacity) {
  if (!node) return;
  if (node->type == WLR_SCENE_NODE_BUFFER) {
    struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
    if (sb) {
      wlr_scene_buffer_set_opacity(sb, opacity);
    }
  } else if (node->type == WLR_SCENE_NODE_TREE) {
    struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
    struct wlr_scene_node *child;
    wl_list_for_each(child, &tree->children, link) {
      apply_scene_tree_opacity(child, opacity);
    }
  }
}

static float compute_window_surface_opacity(const struct modernwm_server *server,
                                            const struct modernwm_tile_rect *r) {
  double op = r->opacity;
  bool transient = r->window && window_is_transient(r->window);
  if (!transient && r->glass_enabled && op >= 0.95) {
    op = 0.80;
  } else if (!transient && r->blur_enabled && op >= 0.99) {
    op = 0.88;
  }
  if (!transient && !r->focused && !r->hovered && server->deco_dim_inactive) {
    op -= 0.04;
  }
  if (op < 0.32) op = 0.32;
  if (op > 1.0) op = 1.0;
  return (float)op;
}

void sync_window_surface_opacity(const struct modernwm_server *server,
                                        struct modernwm_window *window) {
  if (!server || !window || !window->scene_tree) return;
  struct modernwm_tile_rect fx = {0};
  fx.window = window;
  fx.focused = (window == server->focused_window);
  fx.hovered = (window == server->hovered_window);
  resolve_window_fx(server, window, &fx);
  apply_scene_tree_opacity(&window->scene_tree->node,
                           compute_window_surface_opacity(server, &fx));
}

static void apply_window_box_now(struct modernwm_server *server,
                                 struct modernwm_window *window,
                                 int x, int y, int w, int h,
                                 bool focused, bool floating) {
  if (w < 160) w = 160;
  if (h < 120) h = 120;
  window->tile_x = x;
  window->tile_y = y;
  window->tile_w = w;
  window->tile_h = h;
  window->has_tile_rect = true;

  wlr_scene_node_set_enabled(&window->scene_tree->node, true);
  wlr_scene_node_set_position(&window->scene_tree->node, x, y);
  window_update_clip(window);

  int fx_w = w;
  int fx_h = h;
  if (floating) {
    struct wlr_box geo = {0};
    window_get_box(window, &geo);
    if (geo.width >= 60 && geo.height >= 40) {
      fx_w = geo.width;
      fx_h = geo.height;
    }
  }

  struct modernwm_tile_rect local_fx = {0};
  struct modernwm_tile_rect *r = &local_fx;
  if (server->visible_tile_count < 64) {
    r = &server->visible_tiles[server->visible_tile_count++];
  }
  r->window = window;
  r->x = x;
  r->y = y;
  r->w = fx_w;
  r->h = fx_h;
  r->focused = focused;
  r->hovered = (window == server->hovered_window);
  r->floating = floating;
  /* Sandbox border indicator is for windows the user actually placed in a
   * ModernWM sandbox, not external sandboxes (Flatpak, unknown userns). */
  r->sandboxed = window->sandbox_managed;
  if (window->sandbox_managed) {
    if (window->workspace_idx >= 0 && window->workspace_idx < server->workspace_count &&
        server->workspaces[window->workspace_idx].sandbox.mode != MWM_SANDBOX_OFF) {
      r->sandbox_mode = server->workspaces[window->workspace_idx].sandbox.mode;
    } else {
      r->sandbox_mode = MWM_SANDBOX_EPHEMERAL;
    }
  } else {
    r->sandbox_mode = MWM_SANDBOX_OFF;
  }
  resolve_window_fx(server, window, r);
  apply_scene_tree_opacity(&window->scene_tree->node,
                           compute_window_surface_opacity(server, r));
}

static bool stage_window_box(struct modernwm_server *server,
                             struct modernwm_window *window,
                             int x, int y, int w, int h,
                             bool focused, bool floating) {
  if (w < 160) w = 160;
  if (h < 120) h = 120;
  bool tiled = server->autotile_enabled && !floating;
  bool prev_waiting = server->layout_tx_active && window->tx_waiting_ack;
  uint32_t prev_serial = window->tx_configure_serial;
#ifdef MODERNWM_HAS_XWAYLAND
  int prev_orig_w = window->tx_orig_w;
  int prev_orig_h = window->tx_orig_h;
#endif
  bool same_cfg = (window->has_cfg && window->last_cfg_w == w &&
                   window->last_cfg_h == h && window->last_cfg_tiled == tiled);

  window->tx_has_pending = true;
  window->tx_pending_enabled = true;
  window->tx_x = x;
  window->tx_y = y;
  window->tx_w = w;
  window->tx_h = h;
  window->tx_focused = focused;
  window->tx_floating = floating;
  window->tx_waiting_ack = false;
  window->tx_configure_serial = 0;

  if (!window->is_xwayland && window->xdg_toplevel) {
    if (prev_waiting && same_cfg && prev_serial != 0 &&
        tiled && server->drag_mode == MODERNWM_DRAG_NONE) {
      struct wlr_box cur_geo = {0};
      modernwm_xdg_surface_get_geometry(window->xdg_toplevel->base, &cur_geo);
      if (cur_geo.width != w || cur_geo.height != h) {
        window->tx_configure_serial = prev_serial;
        window->tx_waiting_ack = true;
        return true;
      }
      window->tx_frame_done_sent = false;
      return false;
    }

    uint32_t serial = window_configure_box(window, x, y, w, h, tiled);
    if (serial != 0 && tiled && server->drag_mode == MODERNWM_DRAG_NONE) {
      struct wlr_box cur_geo = {0};
      modernwm_xdg_surface_get_geometry(window->xdg_toplevel->base, &cur_geo);
      if (cur_geo.width != w || cur_geo.height != h) {
        window->tx_configure_serial = serial;
        window->tx_waiting_ack = true;
        window->tx_frame_done_sent = false;
        return true;
      }
    }
    window->tx_frame_done_sent = false;
    return false;
  }

  window_configure_box(window, x, y, w, h, tiled);
#ifdef MODERNWM_HAS_XWAYLAND
  if (window->is_xwayland && window->xwayland_surface && tiled &&
      server->drag_mode == MODERNWM_DRAG_NONE) {
    bool fixed_size = false;
    if (window->xwayland_surface->size_hints) {
      int min_w = window->xwayland_surface->size_hints->min_width;
      int max_w = window->xwayland_surface->size_hints->max_width;
      int min_h = window->xwayland_surface->size_hints->min_height;
      int max_h = window->xwayland_surface->size_hints->max_height;
      bool has_minmax = true;
#ifdef MODERNWM_HAS_XCB_WM
      has_minmax = ((window->xwayland_surface->size_hints->flags &
                     (XCB_ICCCM_SIZE_HINT_P_MIN_SIZE | XCB_ICCCM_SIZE_HINT_P_MAX_SIZE)) ==
                    (XCB_ICCCM_SIZE_HINT_P_MIN_SIZE | XCB_ICCCM_SIZE_HINT_P_MAX_SIZE));
#endif
      if (has_minmax && min_w > 0 && min_w == max_w && min_h > 0 && min_h == max_h) {
        fixed_size = true;
      }
    }
    if (!fixed_size) {
      struct wlr_box cur_geo = {0};
      window_get_box(window, &cur_geo);
      if (cur_geo.width > 0 && cur_geo.height > 0 &&
          (cur_geo.width != w || cur_geo.height != h)) {
        if (prev_waiting && same_cfg) {
          window->tx_orig_w = prev_orig_w;
          window->tx_orig_h = prev_orig_h;
        } else {
          window->tx_orig_w = cur_geo.width;
          window->tx_orig_h = cur_geo.height;
        }
        window->tx_waiting_ack = true;
        window->tx_frame_done_sent = false;
        return true;
      }
    }
  }
#endif
  window->tx_frame_done_sent = false;
  return false;
}

void commit_layout_transaction(struct modernwm_server *server) {
  if (!server) return;
  server->layout_tx_active = false;
  server->layout_tx_start_ms = 0;
  server->layout_tx_deadline_ms = 0;
  if (server->layout_tx_timer) {
    wl_event_source_timer_update(server->layout_tx_timer, 0);
  }

  server->visible_tile_count = 0;
  struct wlr_box out_box = {0};
  get_primary_output_box(server, &out_box, NULL);

  /* First apply non-floating tiled windows in stable list order, then floating on top */
  struct modernwm_window *p;
  wl_list_for_each(p, &server->windows, link) {
    p->tx_waiting_ack = false;
    p->tx_configure_serial = 0;
    p->tx_frame_done_sent = false;
    if (!p->tx_has_pending) continue;
    if (!p->mapped || !p->tx_pending_enabled) {
      if (!p->is_override_redirect && p->scene_tree) {
        wlr_scene_node_set_enabled(&p->scene_tree->node, false);
      }
      p->tx_has_pending = false;
      continue;
    }
    if (!p->tx_floating) {
      apply_window_box_now(server, p, p->tx_x, p->tx_y, p->tx_w, p->tx_h,
                           p->tx_focused, false);
      p->tx_has_pending = false;
    }
  }

  wl_list_for_each(p, &server->windows, link) {
    if (!p->tx_has_pending) continue;
    if (p->mapped && p->tx_pending_enabled && p->tx_floating) {
      apply_window_box_now(server, p, p->tx_x, p->tx_y, p->tx_w, p->tx_h,
                           p->tx_focused, true);
      wlr_scene_node_raise_to_top(&p->scene_tree->node);
    }
    p->tx_has_pending = false;
  }

  /* Only raise the focused window if it belongs to the floating tier.
   * A focused tiled window must stay below floating windows (which are
   * raised above it) and xdg popups (drawn above all window trees). */
  if (server->focused_window &&
      window_is_float_for_layout(server, server->focused_window) &&
      server->focused_window->mapped &&
      server->focused_window->scene_tree &&
      server->focused_window->scene_tree->node.enabled) {
    wlr_scene_node_raise_to_top(&server->focused_window->scene_tree->node);
  }

#ifdef MODERNWM_HAS_XWAYLAND
  wl_list_for_each(p, &server->windows, link) {
    if (p->mapped && p->is_override_redirect && p->xwayland_surface && p->scene_tree) {
      wlr_scene_node_set_enabled(&p->scene_tree->node, true);
      wlr_scene_node_set_position(&p->scene_tree->node,
                                  p->xwayland_surface->x,
                                  p->xwayland_surface->y);
      wlr_scene_node_raise_to_top(&p->scene_tree->node);
    }
  }
#endif

  if (server->win_fx_scene_buf) {
    if (server->monocle_fullscreen || server->visible_tile_count <= 0) {
      wlr_scene_node_set_enabled(&server->win_fx_scene_buf->node, false);
      if (server->win_border_scene_buf) {
        wlr_scene_node_set_enabled(&server->win_border_scene_buf->node, false);
      }
      server->win_fx_dirty = false;
    } else {
      wlr_scene_node_set_enabled(&server->win_fx_scene_buf->node, true);
      wlr_scene_node_set_position(&server->win_fx_scene_buf->node, out_box.x, out_box.y);
      wlr_scene_node_lower_to_bottom(&server->win_fx_scene_buf->node);
      if (server->win_border_scene_buf) {
        wlr_scene_node_set_enabled(&server->win_border_scene_buf->node, true);
        wlr_scene_node_set_position(&server->win_border_scene_buf->node, out_box.x, out_box.y);
      }
      /* Defer full FX + border buffer swap to next VBlank (output_frame) so client surfaces
       * and borders flip onto scanout in the exact same atomic frame. */
      server->win_fx_dirty = true;
    }
  }
  server->hud_dirty = true;
  schedule_all_outputs_frame(server);
}

void maybe_finish_layout_transaction(struct modernwm_server *server) {
  if (!server || !server->layout_tx_active) return;
  struct modernwm_window *p;
  wl_list_for_each(p, &server->windows, link) {
    if (p->tx_waiting_ack) {
      return;
    }
  }
  commit_layout_transaction(server);
}

int layout_tx_timer_cb(void *data) {
  struct modernwm_server *server = data;
  if (server && server->layout_tx_active) {
    commit_layout_transaction(server);
  }
  return 0;
}

void arrange_tiled_windows(struct modernwm_server *server) {
  struct wlr_box out_box = {0};
  get_primary_output_box(server, &out_box, NULL);
  int ax = 0, ay = 0, aw = 1600, ah = 960;
  get_usable_work_area(server, &ax, &ay, &aw, &ah, NULL, NULL);
  int top_y = ay;
  int usable_h = ah;

  int g_out = server->monocle_fullscreen ? 0 : server->gaps_out;
  int g_in = server->gaps_in;
  if (server->monocle_fullscreen && out_box.width > 0 && out_box.height > 0) {
    ax = out_box.x;
    ay = out_box.y;
    aw = out_box.width;
    ah = out_box.height;
  }
  int ux = ax + g_out;
  int uy = ay + g_out;
  int uw = aw - g_out * 2;
  int uh = ah - g_out * 2;
  if (uw < 240) uw = 240;
  if (uh < 180) uh = 180;

  struct modernwm_window *tiled[64];
  int tiled_cnt = 0;
  struct modernwm_window *floating[64];
  int float_cnt = 0;

  struct modernwm_window *p;
  wl_list_for_each(p, &server->windows, link) {
    p->tx_has_pending = false;
    p->tx_pending_enabled = false;
    if (!p->mapped) {
      p->tx_waiting_ack = false;
      p->tx_configure_serial = 0;
      p->tx_frame_done_sent = false;
      if (p->scene_tree) wlr_scene_node_set_enabled(&p->scene_tree->node, false);
      continue;
    }
    if (p->is_override_redirect) {
      p->tx_waiting_ack = false;
      p->tx_configure_serial = 0;
      p->tx_frame_done_sent = false;
      continue;
    }
    if (p->workspace_idx != server->active_workspace_idx) {
      p->tx_waiting_ack = false;
      p->tx_configure_serial = 0;
      p->tx_frame_done_sent = false;
      p->tx_has_pending = true;
      p->tx_pending_enabled = false;
      continue;
    }
    if (!server->autotile_enabled ||
        server->tiling_layout == MODERNWM_LAYOUT_FLOAT ||
        p->is_floating) {
      if (float_cnt < 64) floating[float_cnt++] = p;
    } else {
      if (tiled_cnt < 64) tiled[tiled_cnt++] = p;
    }
  }

  if (server->smart_gaps && tiled_cnt <= 1 && !server->monocle_fullscreen) {
    ux = ax;
    uy = ay;
    uw = aw > 240 ? aw : 240;
    uh = ah > 180 ? ah : 180;
  }

  bool any_waiting_ack = false;

  if (tiled_cnt > 0) {
    if (server->monocle_fullscreen || server->tiling_layout == MODERNWM_LAYOUT_MONOCLE) {
      struct modernwm_window *monocle_p = tiled[0];
      for (int i = 0; i < tiled_cnt; i++) {
        if (tiled[i] == server->focused_window) {
          monocle_p = tiled[i];
          break;
        }
      }
      for (int i = 0; i < tiled_cnt; i++) {
        if (tiled[i] == monocle_p) {
          if (stage_window_box(server, tiled[i], ux, uy, uw, uh,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
        } else {
          tiled[i]->tx_has_pending = true;
          tiled[i]->tx_pending_enabled = false;
          tiled[i]->tx_waiting_ack = false;
          tiled[i]->tx_configure_serial = 0;
          tiled[i]->tx_frame_done_sent = false;
        }
      }
    } else if (server->tiling_layout == MODERNWM_LAYOUT_MASTER) {
      if (tiled_cnt == 1) {
        if (stage_window_box(server, tiled[0], ux, uy, uw, uh,
                             tiled[0] == server->focused_window, false)) {
          any_waiting_ack = true;
        }
      } else {
        int mw = (int)llround((double)(uw - g_in) * server->master_ratio);
        if (mw < 200) mw = 200;
        if (mw > uw - g_in - 180) mw = uw - g_in - 180;
        if (mw < 200) mw = 200;
        if (stage_window_box(server, tiled[0], ux, uy, mw, uh,
                             tiled[0] == server->focused_window, false)) {
          any_waiting_ack = true;
        }

        int stack_n = tiled_cnt - 1;
        int sx = ux + mw + g_in;
        int sw = uw - mw - g_in;
        if (sw < 160) sw = 160;
        int avail_h = uh - g_in * (stack_n - 1);
        int each_h = avail_h / stack_n;
        int sy = uy;
        for (int i = 1; i < tiled_cnt; i++) {
          int h = (i == tiled_cnt - 1) ? (uy + uh - sy) : each_h;
          if (stage_window_box(server, tiled[i], sx, sy, sw, h,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
          sy += h + g_in;
        }
      }
    } else if (server->tiling_layout == MODERNWM_LAYOUT_CENTERED_MASTER) {
      if (tiled_cnt == 1) {
        if (stage_window_box(server, tiled[0], ux, uy, uw, uh,
                             tiled[0] == server->focused_window, false)) {
          any_waiting_ack = true;
        }
      } else if (tiled_cnt == 2) {
        int mw = (int)llround((double)(uw - g_in) * server->master_ratio);
        if (mw < 200) mw = 200;
        if (mw > uw - g_in - 180) mw = uw - g_in - 180;
        if (mw < 200) mw = 200;
        if (stage_window_box(server, tiled[0], ux, uy, mw, uh,
                             tiled[0] == server->focused_window, false)) {
          any_waiting_ack = true;
        }
        int sw = uw - mw - g_in;
        if (sw < 160) sw = 160;
        if (stage_window_box(server, tiled[1], ux + mw + g_in, uy, sw, uh,
                             tiled[1] == server->focused_window, false)) {
          any_waiting_ack = true;
        }
      } else {
        int mw = (int)llround((double)(uw - g_in * 2) * server->master_ratio);
        if (mw < 220) mw = 220;
        if (mw > uw - g_in * 2 - 320) mw = uw - g_in * 2 - 320;
        if (mw < 220) mw = 220;
        int side_total = uw - mw - g_in * 2;
        if (side_total < 320) side_total = 320;
        int lw = side_total / 2;
        int rw_side = side_total - lw;
        int mx = ux + lw + g_in;
        int rx_side = mx + mw + g_in;
        if (stage_window_box(server, tiled[0], mx, uy, mw, uh,
                             tiled[0] == server->focused_window, false)) {
          any_waiting_ack = true;
        }

        int left_cnt = 0, right_cnt = 0;
        for (int i = 1; i < tiled_cnt; i++) {
          if (i % 2 == 1) right_cnt++;
          else left_cnt++;
        }
        int li = 0, ri = 0;
        int ly = uy, ry_s = uy;
        int l_each = left_cnt > 0 ? (uh - g_in * (left_cnt - 1)) / left_cnt : uh;
        int r_each = right_cnt > 0 ? (uh - g_in * (right_cnt - 1)) / right_cnt : uh;
        for (int i = 1; i < tiled_cnt; i++) {
          if (i % 2 == 1) {
            int h = (ri == right_cnt - 1) ? (uy + uh - ry_s) : r_each;
            if (stage_window_box(server, tiled[i], rx_side, ry_s, rw_side, h,
                                 tiled[i] == server->focused_window, false)) {
              any_waiting_ack = true;
            }
            ry_s += h + g_in;
            ri++;
          } else {
            int h = (li == left_cnt - 1) ? (uy + uh - ly) : l_each;
            if (stage_window_box(server, tiled[i], ux, ly, lw, h,
                                 tiled[i] == server->focused_window, false)) {
              any_waiting_ack = true;
            }
            ly += h + g_in;
            li++;
          }
        }
      }
    } else if (server->tiling_layout == MODERNWM_LAYOUT_COLUMNS) {
      int avail_w = uw - g_in * (tiled_cnt - 1);
      /* Stop splitting when remaining width can't fit a minimum-width tile. */
      int ncols = tiled_cnt;
      if (avail_w < ncols * 160) ncols = avail_w > 0 ? avail_w / 160 : 1;
      if (ncols < 1) ncols = 1;
      int each_w = avail_w / ncols;
      if (each_w < 160) each_w = 160;
      int cx = ux;
      for (int i = 0; i < tiled_cnt; i++) {
        int w = (i == tiled_cnt - 1) ? (ux + uw - cx) : each_w;
        if (w < 160) w = 160;
        if (stage_window_box(server, tiled[i], cx, uy, w, uh,
                             tiled[i] == server->focused_window, false)) {
          any_waiting_ack = true;
        }
        cx += w + g_in;
      }
    } else if (server->tiling_layout == MODERNWM_LAYOUT_FIBONACCI) {
      /* True clockwise Fibonacci / Golden-Ratio Spiral (L -> T -> R -> B) */
      double ratio = (server->spiral_ratio >= 0.35 && server->spiral_ratio <= 0.75)
                         ? server->spiral_ratio : 0.618;
      int rx = ux, ry = uy, rw = uw, rh = uh;
      for (int i = 0; i < tiled_cnt; i++) {
        if (i == tiled_cnt - 1) {
          if (stage_window_box(server, tiled[i], rx, ry, rw, rh,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
          break;
        }
        int dir = i % 4;
        if (dir == 0) {
          int w1 = (int)llround((double)(rw - g_in) * ratio);
          if (w1 < 160) w1 = (rw - g_in) / 2;
          if (stage_window_box(server, tiled[i], rx, ry, w1, rh,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
          rx += w1 + g_in;
          rw -= w1 + g_in;
          if (rw < 160) rw = 160;
        } else if (dir == 1) {
          int h1 = (int)llround((double)(rh - g_in) * ratio);
          if (h1 < 120) h1 = (rh - g_in) / 2;
          if (stage_window_box(server, tiled[i], rx, ry, rw, h1,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
          ry += h1 + g_in;
          rh -= h1 + g_in;
          if (rh < 120) rh = 120;
        } else if (dir == 2) {
          int w1 = (int)llround((double)(rw - g_in) * ratio);
          if (w1 < 160) w1 = (rw - g_in) / 2;
          int rem_w = rw - w1 - g_in;
          if (stage_window_box(server, tiled[i], rx + rem_w + g_in, ry, w1, rh,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
          rw = rem_w;
          if (rw < 160) rw = 160;
        } else {
          int h1 = (int)llround((double)(rh - g_in) * ratio);
          if (h1 < 120) h1 = (rh - g_in) / 2;
          int rem_h = rh - h1 - g_in;
          if (stage_window_box(server, tiled[i], rx, ry + rem_h + g_in, rw, h1,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
          rh = rem_h;
          if (rh < 120) rh = 120;
        }
      }
    } else {
      /* Built-in Dwindle binary space partitioning */
      int rx = ux, ry = uy, rw = uw, rh = uh;
      for (int i = 0; i < tiled_cnt; i++) {
        if (i == tiled_cnt - 1) {
          if (stage_window_box(server, tiled[i], rx, ry, rw, rh,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
        } else if (rw >= rh) {
          int w1 = (rw - g_in) / 2;
          if (stage_window_box(server, tiled[i], rx, ry, w1, rh,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
          rx += w1 + g_in;
          rw -= w1 + g_in;
          if (rw < 160) rw = 160;
        } else {
          int h1 = (rh - g_in) / 2;
          if (stage_window_box(server, tiled[i], rx, ry, rw, h1,
                               tiled[i] == server->focused_window, false)) {
            any_waiting_ack = true;
          }
          ry += h1 + g_in;
          rh -= h1 + g_in;
          if (rh < 120) rh = 120;
        }
      }
    }
  }

  for (int i = 0; i < float_cnt; i++) {
    struct modernwm_window *fp = floating[i];
    if (fp->float_box.width <= 0 || fp->float_box.height <= 0) {
      int fw = (int)(aw * 0.68);
      int fh = (int)(usable_h * 0.72);
      if (fw > aw - 48) fw = aw - 48;
      if (fh > usable_h - 48) fh = usable_h - 48;
      fp->float_box.x = ax + (aw - fw) / 2 + (i * 22) % 88;
      fp->float_box.y = top_y + (usable_h - fh) / 2 + (i * 18) % 72;
      fp->float_box.width = fw;
      fp->float_box.height = fh;
    }
    stage_window_box(server, fp,
                     fp->float_box.x, fp->float_box.y,
                     fp->float_box.width, fp->float_box.height,
                     fp == server->focused_window, true);
  }

  if (any_waiting_ack && server->layout_tx_timer) {
    /* Wait briefly (up to 50ms, coalesced up to 100ms hard cap across rapid consecutive
     * closes/spawns) while holding the last coherent frame on scanout so surviving surfaces,
     * clips, blur, and borders flip together in a single atomic VBlank. */
    long long now_ms = get_monotonic_ms();
    long long next_start_ms = server->layout_tx_start_ms;
    long long target_deadline = 0;
    int remaining_ms = 0;
    bool keep_tx = mwm_tx_coalesce_deadline(
        server->layout_tx_active, server->layout_tx_start_ms, now_ms,
        50LL, 40LL, 100LL,
        &next_start_ms, &target_deadline, &remaining_ms);
    if (!keep_tx || remaining_ms <= 0) {
      commit_layout_transaction(server);
      return;
    }
    server->layout_tx_active = true;
    server->layout_tx_start_ms = next_start_ms;
    server->layout_tx_deadline_ms = target_deadline;
    wl_event_source_timer_update(server->layout_tx_timer, remaining_ms);

    struct timespec now_ts;
    clock_gettime(CLOCK_MONOTONIC, &now_ts);
    wl_list_for_each(p, &server->windows, link) {
      if (p->tx_waiting_ack) {
        struct wlr_surface *s = window_surface(p);
        if (s) {
          wlr_surface_send_frame_done(s, &now_ts);
        }
      }
    }
    return;
  }

  commit_layout_transaction(server);
}

void focus_window(struct modernwm_server *server, struct modernwm_window *window) {
  if (window && window->is_override_redirect) {
    struct wlr_surface *ors = window_surface(window);
    if (ors && !server->session_locked && !server->sys_menu_open && !server->launcher_open) {
      struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
      if (kb) {
        wlr_seat_keyboard_notify_enter(server->seat, ors,
                                       kb->keycodes, kb->num_keycodes, &kb->modifiers);
      }
    }
    return;
  }

  struct modernwm_window *prev = server->focused_window;
  if (window && window == prev) {
    if (window_is_float_for_layout(server, window) && window->scene_tree) {
      wlr_scene_node_raise_to_top(&window->scene_tree->node);
    }
    struct wlr_surface *surf = window_surface(window);
    if (surf && !server->session_locked && !server->sys_menu_open && !server->launcher_open &&
        server->seat->keyboard_state.focused_surface != surf) {
      struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
      if (kb) {
        wlr_seat_keyboard_notify_enter(server->seat, surf,
                                       kb->keycodes, kb->num_keycodes, &kb->modifiers);
      }
    }
    return;
  }

  if (prev && prev != window) {
    window_set_activated(prev, false);
  }

  server->focused_window = window;

  if (!window) {
    arrange_tiled_windows(server);
    mwm_clipboard_sync_for_focus(server, NULL);
    if (!server->session_locked) {
      wlr_seat_keyboard_notify_clear_focus(server->seat);
    }
    if (!server->layout_tx_active) {
      wake_compositor_loop(server);
    }
    return;
  }

  if (window->workspace_idx >= 0 &&
      window->workspace_idx < server->workspace_count) {
    server->active_workspace_idx = window->workspace_idx;
  }

  arrange_tiled_windows(server);

  window_set_activated(window, true);
  mwm_clipboard_sync_for_focus(server, window);
  struct wlr_surface *surf = window_surface(window);
  if (surf && !server->session_locked && !server->sys_menu_open && !server->launcher_open) {
    struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
    if (kb && server->seat->keyboard_state.focused_surface != surf) {
      wlr_seat_keyboard_notify_enter(server->seat, surf,
                                     kb->keycodes, kb->num_keycodes, &kb->modifiers);
    }
  }
  if (!server->layout_tx_active) {
    wake_compositor_loop(server);
  }
}

void cycle_workspace_windows(struct modernwm_server *server, int dir) {
  struct modernwm_window *candidates[64];
  int count = 0;
  struct modernwm_window *p;
  wl_list_for_each(p, &server->windows, link) {
    if (p->mapped && !p->is_override_redirect &&
        p->workspace_idx == server->active_workspace_idx) {
      if (count < 64) candidates[count++] = p;
    }
  }
  if (count == 0) return;

  int cur = 0;
  for (int i = 0; i < count; i++) {
    if (candidates[i] == server->focused_window) {
      cur = i;
      break;
    }
  }
  int next_idx = (cur + (dir >= 0 ? 1 : -1) + count) % count;
  focus_window(server, candidates[next_idx]);
}

void switch_to_workspace(struct modernwm_server *server, int ws_idx) {
  if (!server || ws_idx < 0 || ws_idx >= server->workspace_count) {
    return;
  }
  if (ws_idx == server->active_workspace_idx) {
    return;
  }
  server->active_workspace_idx = ws_idx;
  server->monocle_fullscreen = false;
  server->hud_dirty = true;

  struct modernwm_window *p;
  wl_list_for_each(p, &server->windows, link) {
    if (p->mapped && !p->is_override_redirect && p->workspace_idx == ws_idx) {
      focus_window(server, p);
      return;
    }
  }
  focus_window(server, NULL);
}

void move_focused_to_workspace(struct modernwm_server *server, int ws_idx) {
  if (!server || ws_idx < 0 || ws_idx >= server->workspace_count) return;
  struct modernwm_window *p = server->focused_window;
  if (!p || !p->mapped || p->is_override_redirect) return;
  if (p->workspace_idx == ws_idx) return;

  /* Security boundary: pin windows in a ModernWM msandbox domain strictly to
   * their originating sandbox workspace. Externally sandboxed clients
   * (Flatpak, unknown user namespaces) are untrusted but not ours to pin. */
  if (p->sandbox_managed) {
    mwm_notify_send("Sandbox Boundary", "Sandboxed windows are pinned to their assigned workspace.");
    return;
  }

  int old_ws = p->workspace_idx;
  p->workspace_idx = ws_idx;
  server->monocle_fullscreen = false;
  server->hud_dirty = true;

  struct modernwm_window *next = NULL;
  struct modernwm_window *it;
  wl_list_for_each(it, &server->windows, link) {
    if (it != p && it->mapped && !it->is_override_redirect && it->workspace_idx == old_ws) {
      next = it;
      break;
    }
  }
  focus_window(server, next);
}

bool mwm_pid_in_foreign_user_ns(pid_t pid) {
  /* Fail closed (audit F4 minor): an unestablished pid (0/negative, e.g.
   * SO_PEERCRED yielding 0) must be treated as foreign/untrusted, not as
   * "not in a foreign namespace". Callers that pass window pids already
   * guard pid > 0 where 0 means "unknown", so they are unaffected. */
  if (pid <= 0) return true;
  struct stat self_st, peer_st;
  if (stat("/proc/self/ns/user", &self_st) != 0) return false;
  char peer_path[64];
  snprintf(peer_path, sizeof(peer_path), "/proc/%d/ns/user", (int)pid);
  if (stat(peer_path, &peer_st) != 0) return false;
  return (self_st.st_dev != peer_st.st_dev || self_st.st_ino != peer_st.st_ino);
}

bool mwm_client_is_sandboxed(const struct modernwm_server *server,
                             const struct wl_client *client,
                             int *out_ws_idx) {
  if (out_ws_idx) *out_ws_idx = -1;
  if (!server || !client) return false;

  const struct modernwm_sandbox_client *sc;
  wl_list_for_each(sc, &server->sandbox_clients, link) {
    if (sc->client == client) {
      if (out_ws_idx) *out_ws_idx = sc->ws_idx;
      return true;
    }
  }

#ifdef MODERNWM_HAS_SECURITY_CONTEXT
  if (server->security_context_mgr) {
    const struct wlr_security_context_v1_state *sec =
        wlr_security_context_manager_v1_lookup_client(
            server->security_context_mgr, (struct wl_client *)client);
    if (sec) {
      if (out_ws_idx && sec->instance_id && strncmp(sec->instance_id, "ws-", 3) == 0) {
        int wnum = atoi(sec->instance_id + 3);
        if (wnum >= 1 && wnum <= server->workspace_count) {
          *out_ws_idx = wnum - 1;
        }
      }
      return true;
    }
  }
#endif

  /* Main-socket clients in a foreign user namespace (e.g. a bwrap-style
   * sandbox with the host socket bind-mounted, no security-context proxy)
   * are untrusted too. Without this check they bypassed the privileged
   * global filter. Same kernel check as window classification in
   * mwm_shell.c. Trusted same-user clients outside any sandbox (e.g.
   * mlock) have the compositor's own user namespace and are unaffected. */
  pid_t client_pid = 0;
  wl_client_get_credentials((struct wl_client *)client, &client_pid, NULL, NULL);
  if (client_pid > 0 && mwm_pid_in_foreign_user_ns(client_pid)) {
    return true;
  }
  return false;
}

void mwm_workspace_register_sandbox_pid(struct modernwm_server *server,
                                        int ws_idx, pid_t pid) {
  if (!server || ws_idx < 0 || ws_idx >= server->workspace_count || pid <= 0) return;
  struct modernwm_workspace *ws = &server->workspaces[ws_idx];

  /* Compact dead PIDs first */
  int dst = 0;
  for (int i = 0; i < ws->sandbox_pid_count; i++) {
    pid_t p = ws->sandbox_pids[i];
    if (p > 0) {
      int st = 0;
      pid_t r = waitpid(p, &st, WNOHANG);
      if (r == 0 || (r < 0 && errno == ECHILD && kill(p, 0) == 0)) {
        ws->sandbox_pids[dst++] = p;
      }
    }
  }
  ws->sandbox_pid_count = dst;
  if (ws->sandbox_pid_count < MODERNWM_MAX_SANDBOX_PIDS) {
    ws->sandbox_pids[ws->sandbox_pid_count++] = pid;
  }
}

static void sandbox_client_handle_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_sandbox_client *sc = wl_container_of(listener, sc, destroy);
  wl_list_remove(&sc->destroy.link);
  wl_list_remove(&sc->link);
  free(sc);
}

static int sandbox_socket_accept_cb(int fd, uint32_t mask, void *data) {
  struct modernwm_workspace *ws = data;
  if (!ws || !ws->sandbox.wayland_socket[0]) return 0;
  if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) return 0;

  struct modernwm_server *server = ws->server;
  if (!server || !server->wl_display) return 0;

  for (int iter = 0; iter < 16; iter++) {
    int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (cfd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    /* Only accept same-UID clients on the isolated sandbox socket. */
#ifdef SO_PEERCRED
    struct ucred cred;
    socklen_t cred_len = sizeof(cred);
    if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &cred_len) != 0 ||
        cred_len != sizeof(cred) || cred.uid != geteuid()) {
      close(cfd);
      continue;
    }
#endif
    struct wl_client *client = wl_client_create(server->wl_display, cfd);
    if (!client) {
      close(cfd);
      continue;
    }
    struct modernwm_sandbox_client *sc = calloc(1, sizeof(*sc));
    if (!sc) {
      wl_client_destroy(client);
      continue;
    }
    sc->server = server;
    sc->client = client;
    sc->ws_idx = ws->index;
    sc->destroy.notify = sandbox_client_handle_destroy;
    wl_client_add_destroy_listener(client, &sc->destroy);
    wl_list_insert(&server->sandbox_clients, &sc->link);
  }
  return 0;
}

static void sandbox_close_workspace_socket(struct modernwm_server *server, int ws_idx) {
  if (!server || ws_idx < 0 || ws_idx >= server->workspace_count) return;
  struct modernwm_workspace *ws = &server->workspaces[ws_idx];

  if (ws->sandbox_listen_src) {
    wl_event_source_remove(ws->sandbox_listen_src);
    ws->sandbox_listen_src = NULL;
  }
  if (ws->sandbox_listen_fd >= 0) {
    close(ws->sandbox_listen_fd);
    ws->sandbox_listen_fd = -1;
  }
  if (ws->sandbox_close_fd >= 0) {
    close(ws->sandbox_close_fd);
    ws->sandbox_close_fd = -1;
  }
  if (ws->sandbox_sock_path[0]) {
    unlink(ws->sandbox_sock_path);
    ws->sandbox_sock_path[0] = '\0';
  }
  ws->sandbox.wayland_socket[0] = '\0';

  /* Disconnect all active Wayland clients bound to this sandbox workspace */
  struct modernwm_sandbox_client *sc, *tmp;
  wl_list_for_each_safe(sc, tmp, &server->sandbox_clients, link) {
    if (sc->ws_idx == ws_idx && sc->client) {
      wl_client_destroy(sc->client);
    }
  }
}

static bool sandbox_bind_workspace_socket(struct modernwm_server *server, int ws_idx) {
  if (!server || ws_idx < 0 || ws_idx >= server->workspace_count) return false;
  struct modernwm_workspace *ws = &server->workspaces[ws_idx];
  if (!server->event_loop || !server->wl_display) return false;
  if (ws->sandbox_listen_fd >= 0 && ws->sandbox_sock_path[0]) return true;

  const char *xrd = getenv("XDG_RUNTIME_DIR");
  char sock_path[256];
  if (xrd && xrd[0] == '/') {
    snprintf(sock_path, sizeof(sock_path), "%.180s/modernwm-sb-ws%d-%d.sock",
             xrd, ws_idx + 1, (int)getpid());
  } else if (ws->sandbox.vault_dir[0]) {
    snprintf(sock_path, sizeof(sock_path), "%.190s/wayland-0", ws->sandbox.vault_dir);
  } else {
    return false;
  }

  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(sock_path) >= sizeof(addr.sun_path)) {
    close(fd);
    return false;
  }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
  unlink(sock_path);

  mode_t old_umask = umask(0177);
  int brc = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
  umask(old_umask);
  if (brc != 0) {
    close(fd);
    return false;
  }
  chmod(sock_path, 0600);
  if (listen(fd, 32) != 0) {
    close(fd);
    unlink(sock_path);
    return false;
  }

  ws->sandbox_listen_src = wl_event_loop_add_fd(
      server->event_loop, fd, WL_EVENT_READABLE, sandbox_socket_accept_cb, ws);
  if (!ws->sandbox_listen_src) {
    close(fd);
    unlink(sock_path);
    return false;
  }
  ws->sandbox_listen_fd = fd;
  ws->server = server;
  snprintf(ws->sandbox_sock_path, sizeof(ws->sandbox_sock_path), "%s", sock_path);
  snprintf(ws->sandbox.wayland_socket, sizeof(ws->sandbox.wayland_socket), "%s", sock_path);
  wlr_log(WLR_INFO, "Bound isolated sandbox Wayland socket for ws %d: %s",
          ws_idx + 1, ws->sandbox_sock_path);
  return true;
}

void mwm_workspaces_bind_sandbox_sockets(struct modernwm_server *server) {
  if (!server || !server->event_loop) return;
  for (int i = 0; i < server->workspace_count; i++) {
    server->workspaces[i].server = server;
    if (server->workspaces[i].sandbox.mode != MWM_SANDBOX_OFF &&
        server->workspaces[i].sandbox_listen_fd < 0) {
      (void)sandbox_bind_workspace_socket(server, i);
    }
  }
}

static void sandbox_terminate_workspace_procs(struct modernwm_server *server, int ws_idx) {
  if (!server || ws_idx < 0 || ws_idx >= server->workspace_count) return;
  struct modernwm_workspace *ws = &server->workspaces[ws_idx];

  /* Close both mapped and unmapped windows owned by this sandbox workspace */
  struct modernwm_window *p;
  wl_list_for_each(p, &server->windows, link) {
    if (p->sandbox_managed && (p->sandbox_ws_idx == ws_idx || p->workspace_idx == ws_idx)) {
      window_send_close(p);
    }
  }

  /* Disconnect sandboxed Wayland clients on this workspace */
  struct modernwm_sandbox_client *sc, *tmp;
  wl_list_for_each_safe(sc, tmp, &server->sandbox_clients, link) {
    if (sc->ws_idx == ws_idx && sc->client) {
      wl_client_destroy(sc->client);
    }
  }

  /* Gracefully SIGTERM then escalate to SIGKILL on tracked msandbox supervisors.
   * Use pidfds (no PID-recycling risk) and schedule escalation on the
   * Wayland event loop instead of blocking with nanosleep(). */
  int *pidfds = calloc((size_t)(ws->sandbox_pid_count > 0 ? ws->sandbox_pid_count : 1),
                       sizeof(int));
  int nfds = 0;
  if (pidfds) {
    for (int i = 0; i < ws->sandbox_pid_count; i++) {
      pid_t pid = ws->sandbox_pids[i];
      if (pid <= 0) continue;
      int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
      if (pfd < 0) continue; /* process already gone */
      /* SIGTERM the exact process via its pidfd. */
      (void)syscall(SYS_pidfd_send_signal, pfd, SIGTERM, NULL, 0);
      pidfds[nfds++] = pfd;
    }
  }
  ws->sandbox_pid_count = 0;

  if (nfds > 0 && server->event_loop) {
    struct sandbox_kill_job *job = calloc(1, sizeof(*job));
    if (job) {
      job->pidfds = pidfds;
      job->count = nfds;
      job->timer = wl_event_loop_add_timer(server->event_loop, sandbox_kill_timer_cb, job);
      if (job->timer) {
        wl_event_source_timer_update(job->timer, 50);
        return; /* job owns pidfds; freed in timer callback */
      }
      free(job);
    }
    /* Fallback: escalate immediately if no timer could be scheduled. */
    for (int i = 0; i < nfds; i++) {
      (void)syscall(SYS_pidfd_send_signal, pidfds[i], SIGKILL, NULL, 0);
      close(pidfds[i]);
    }
    free(pidfds);
  } else if (nfds > 0) {
    for (int i = 0; i < nfds; i++) {
      (void)syscall(SYS_pidfd_send_signal, pidfds[i], SIGKILL, NULL, 0);
      close(pidfds[i]);
    }
    free(pidfds);
  } else {
    free(pidfds);
  }
}

/* Create parents, then create the leaf directory directly with 0700. */
static bool mwm_mkdir_p_0700(const char *path) {
  if (!path || !path[0]) return false;
  char tmp[768];
  size_t len = strnlen(path, sizeof(tmp));
  if (len == 0 || len >= sizeof(tmp)) return false;
  memcpy(tmp, path, len);
  tmp[len] = '\0';
  while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';

  /* Create parent directories first. */
  char *slash = strrchr(tmp, '/');
  if (slash && slash != tmp) {
    *slash = '\0';
    if (!modernwm_mkdir_p(tmp)) return false;
    *slash = '/';
  } else if (slash == tmp) {
    /* parent is root */
  }

  if (mkdir(tmp, 0700) == 0) return true;
  if (errno == EEXIST) {
    struct stat st;
    return (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode));
  }
  return false;
}

bool mwm_workspace_set_sandbox(struct modernwm_server *server, int ws_idx,
                               MwmSandboxMode mode, bool net_en, bool gpu_en,
                               bool audio_en, MwmSandboxClipboard clip) {
  if (!server || ws_idx < 0 || ws_idx >= server->workspace_count) return false;
  struct modernwm_workspace *ws = &server->workspaces[ws_idx];

  /* If disabling a sandbox, revoke its Wayland socket, terminate procs, and wipe ephemeral vault */
  if (mode == MWM_SANDBOX_OFF) {
    sandbox_terminate_workspace_procs(server, ws_idx);
    sandbox_close_workspace_socket(server, ws_idx);
    if (ws->sandbox.mode == MWM_SANDBOX_EPHEMERAL && ws->sandbox.vault_dir[0]) {
      (void)mwm_sandbox_wipe_vault_dir(ws->sandbox.vault_dir);
    }
    mwm_sandbox_policy_init(&ws->sandbox, ws_idx, MWM_SANDBOX_OFF);
    if (server->clip_owner_ws == ws_idx) server->clip_owner_ws = -1;
    if (server->primary_owner_ws == ws_idx) server->primary_owner_ws = -1;
    server->hud_dirty = true;
    server->win_fx_dirty = true;
    wake_compositor_loop(server);
    return true;
  }

  MwmSandboxPolicy pol;
  mwm_sandbox_policy_init(&pol, ws_idx, mode);
  pol.net_enabled = net_en;
  pol.gpu_enabled = gpu_en;
  pol.audio_enabled = audio_en;
  pol.clipboard = clip;

  if (mwm_sandbox_resolve_vault_dir(NULL, ws_idx, mode, pol.vault_dir, sizeof(pol.vault_dir)) != MWM_OK) {
    return false;
  }
  if (mwm_sandbox_policy_validate(&pol) != MWM_OK) {
    return false;
  }

  if (!mwm_mkdir_p_0700(pol.vault_dir)) {
    return false;
  }
  ws->sandbox = pol;
  if (server->event_loop) {
    (void)sandbox_bind_workspace_socket(server, ws_idx);
  }
  server->hud_dirty = true;
  server->win_fx_dirty = true;
  wake_compositor_loop(server);
  return true;
}

bool mwm_workspace_wipe_sandbox(struct modernwm_server *server, int ws_idx) {
  if (!server || ws_idx < 0 || ws_idx >= server->workspace_count) return false;
  struct modernwm_workspace *ws = &server->workspaces[ws_idx];

  sandbox_terminate_workspace_procs(server, ws_idx);

  bool ok = true;
  if (ws->sandbox.vault_dir[0]) {
    ok = (mwm_sandbox_wipe_vault_dir(ws->sandbox.vault_dir) == MWM_OK);
    if (ws->sandbox.mode != MWM_SANDBOX_OFF) {
      if (!mwm_mkdir_p_0700(ws->sandbox.vault_dir)) {
        ok = false;
      }
    }
  }
  server->hud_dirty = true;
  wake_compositor_loop(server);
  return ok;
}

void mwm_workspace_cleanup_all_sandboxes(struct modernwm_server *server) {
  if (!server) return;
  for (int i = 0; i < server->workspace_count; i++) {
    struct modernwm_workspace *ws = &server->workspaces[i];
    if (ws->sandbox.mode != MWM_SANDBOX_OFF || ws->sandbox_listen_fd >= 0 || ws->sandbox_pid_count > 0) {
      sandbox_terminate_workspace_procs(server, i);
      sandbox_close_workspace_socket(server, i);
    }
    if (ws->sandbox.mode == MWM_SANDBOX_EPHEMERAL && ws->sandbox.vault_dir[0]) {
      (void)mwm_sandbox_wipe_vault_dir(ws->sandbox.vault_dir);
    }
  }
}

void refresh_window_title(struct modernwm_window *window) {
  const char *t = window_title_str(window);
  const char *aid = window_app_id(window);
  const char *src = (t && t[0]) ? t : ((aid && aid[0]) ? aid : "window");
  snprintf(window->title, sizeof(window->title), "%.24s", src);
}

void update_desktop_scene(struct modernwm_server *server) {
  struct wlr_box out_box = {0};
  get_primary_output_box(server, &out_box, NULL);
  int out_x = out_box.x;
  int out_y = out_box.y;
  int out_w = out_box.width > 0 ? out_box.width : 1600;
  int out_h = out_box.height > 0 ? out_box.height : 960;
  long long now_ms = get_monotonic_ms();

  /* Popup anchors mirror their windows so popups follow moves/hides while
   * staying in the dedicated layer above all toplevels. */
  struct modernwm_window *pw;
  wl_list_for_each(pw, &server->windows, link) {
    if (!pw->popup_anchor || !pw->scene_tree) continue;
    if (pw->popup_anchor->node.enabled != pw->scene_tree->node.enabled) {
      wlr_scene_node_set_enabled(&pw->popup_anchor->node,
                                 pw->scene_tree->node.enabled);
    }
    if (pw->popup_anchor->node.x != pw->scene_tree->node.x ||
        pw->popup_anchor->node.y != pw->scene_tree->node.y) {
      wlr_scene_node_set_position(&pw->popup_anchor->node,
                                  pw->scene_tree->node.x,
                                  pw->scene_tree->node.y);
    }
  }

  poll_system_metrics(server);
  if (server->backdrop_rect) {
    struct wlr_box bg = server->layout_box;
    if (bg.width <= 0 || bg.height <= 0) {
      bg = (struct wlr_box){.x = out_x, .y = out_y, .width = out_w, .height = out_h};
    }
    if (bg.x != server->last_backdrop_box.x || bg.y != server->last_backdrop_box.y ||
        bg.width != server->last_backdrop_box.width || bg.height != server->last_backdrop_box.height) {
      server->last_backdrop_box = bg;
      wlr_scene_node_set_position(&server->backdrop_rect->node, bg.x, bg.y);
      wlr_scene_rect_set_size(server->backdrop_rect, bg.width, bg.height);
    }
  }

  /* Built-in Wallpaper Buffer (renders before window FX so blur samples updated pixels) */
  if (server->wallpaper_scene_buf) {
    if (!server->wallpaper_scene_buf->node.enabled) {
      wlr_scene_node_set_enabled(&server->wallpaper_scene_buf->node, true);
      server->wallpaper_dirty = true;
    }
    if (server->wallpaper_scene_buf->node.x != out_x ||
        server->wallpaper_scene_buf->node.y != out_y) {
      wlr_scene_node_set_position(&server->wallpaper_scene_buf->node, out_x, out_y);
    }
    if (server->wallpaper_dirty ||
        out_w != server->wallpaper_last_w || out_h != server->wallpaper_last_h) {
      modernwm_render_wallpaper_frame(server, out_w, out_h);
      server->wallpaper_dirty = false;
      server->wallpaper_last_w = out_w;
      server->wallpaper_last_h = out_h;
      if (server->win_fx_scene_buf && server->win_fx_scene_buf->node.enabled) {
        server->win_fx_dirty = true;
      }
    }
  }

  if (server->win_fx_scene_buf && server->win_fx_scene_buf->node.enabled) {
    if (server->win_fx_scene_buf->node.x != out_x || server->win_fx_scene_buf->node.y != out_y) {
      wlr_scene_node_set_position(&server->win_fx_scene_buf->node, out_x, out_y);
    }
    if (server->win_border_scene_buf && server->win_border_scene_buf->node.enabled &&
        (server->win_border_scene_buf->node.x != out_x ||
         server->win_border_scene_buf->node.y != out_y)) {
      wlr_scene_node_set_position(&server->win_border_scene_buf->node, out_x, out_y);
    }
    if (server->win_fx_dirty ||
        out_w != server->win_fx_last_w || out_h != server->win_fx_last_h) {
      modernwm_render_window_fx(server, out_x, out_y, out_w, out_h);
      server->win_fx_dirty = false;
      server->win_fx_last_w = out_w;
      server->win_fx_last_h = out_h;
      server->last_win_fx_render_ms = now_ms;
    }
  }

  bool show_hud = server->status_bar_enabled && !server->external_mbar_mapped &&
                  (!server->monocle_fullscreen ||
                   server->sys_menu_open || server->launcher_open);
  if (server->hud_scene_buf && server->hud_scene_buf->node.enabled != show_hud) {
    wlr_scene_node_set_enabled(&server->hud_scene_buf->node, show_hud);
    if (show_hud) server->hud_dirty = true;
  }
  if (server->hud_scene_buf && show_hud) {
    int hud_margin_y = modernwm_hud_margin_y(server);
    int hud_x = out_x + modernwm_hud_bar_x(server, out_w);
    int hud_y = server->status_bar_bottom
                    ? (out_y + out_h - hud_margin_y - MODERNWM_HUD_HEIGHT)
                    : (out_y + hud_margin_y);
    if (hud_y < out_y) hud_y = out_y;
    if (server->hud_scene_buf->node.x != hud_x || server->hud_scene_buf->node.y != hud_y) {
      wlr_scene_node_set_position(&server->hud_scene_buf->node, hud_x, hud_y);
    }
    long long now_sec = (long long)time(NULL);
    if (server->hud_dirty || now_sec != server->hud_last_render_sec) {
      server->hud_dirty = false;
      server->hud_last_render_sec = now_sec;
      modernwm_render_hud_frame(server, out_w);
    }
  }

  /* System Menu Tray */
  if (server->menu_scene_buf) {
    bool was_enabled = server->menu_scene_buf->node.enabled;
    if (was_enabled != server->sys_menu_open) {
      wlr_scene_node_set_enabled(&server->menu_scene_buf->node, server->sys_menu_open);
    }
    if (server->sys_menu_open) {
      int hud_my = modernwm_hud_margin_y(server);
      int menu_gap = server->status_bar_floating ? 6 : 2;
      int mx = out_x + (server->status_bar_floating ? MODERNWM_HUD_MARGIN_X : 8);
      bool reserve_bar = server->status_bar_enabled && !server->external_mbar_mapped;
      int my = server->status_bar_bottom
                   ? (out_y + out_h -
                      (reserve_bar ? (hud_my + MODERNWM_HUD_HEIGHT + menu_gap) : 8) -
                      MODERNWM_XP_MENU_H)
                   : (out_y + (reserve_bar ? (hud_my + MODERNWM_HUD_HEIGHT + menu_gap) : 8));
      if (my < out_y + 8) my = out_y + 8;
      if (server->menu_scene_buf->node.x != mx || server->menu_scene_buf->node.y != my) {
        wlr_scene_node_set_position(&server->menu_scene_buf->node, mx, my);
      }
      if (!was_enabled || server->menu_dirty) {
        wlr_scene_node_raise_to_top(&server->menu_scene_buf->node);
      }
      if (server->menu_dirty) {
        server->menu_dirty = false;
        modernwm_render_xp_menu(server);
      }
    }
  }

  /* Built-in Application Launcher Modal */
  if (server->launcher_scene_buf) {
    bool was_enabled = server->launcher_scene_buf->node.enabled;
    if (was_enabled != server->launcher_open) {
      wlr_scene_node_set_enabled(&server->launcher_scene_buf->node, server->launcher_open);
    }
    if (server->launcher_open) {
      int lx = out_x + (out_w - MODERNWM_LAUNCHER_W) / 2;
      int ly = out_y + (out_h - MODERNWM_LAUNCHER_H) / 2;
      if (lx < out_x + 8) lx = out_x + 8;
      if (ly < out_y + 8) ly = out_y + 8;
      if (server->launcher_scene_buf->node.x != lx || server->launcher_scene_buf->node.y != ly) {
        wlr_scene_node_set_position(&server->launcher_scene_buf->node, lx, ly);
      }
      if (!was_enabled || server->launcher_dirty) {
        wlr_scene_node_raise_to_top(&server->launcher_scene_buf->node);
      }
      if (server->launcher_dirty) {
        server->launcher_dirty = false;
        int filtered[MODERNWM_MAX_APPS];
        int fcount = filter_launcher_apps(server, filtered, MODERNWM_MAX_APPS);
        modernwm_render_launcher(server, filtered, fcount);
      }
    }
  }

  /* Status Bar Hover Tooltip / Pinned Calendar Popover */
  if (server->tooltip_scene_buf) {
    bool want_tip = show_hud && !server->sys_menu_open && !server->launcher_open &&
                    (server->hud_hover_action != MODERNWM_HUD_ACT_NONE ||
                     server->clock_popup_pinned);
    if (server->tooltip_scene_buf->node.enabled != want_tip) {
      wlr_scene_node_set_enabled(&server->tooltip_scene_buf->node, want_tip);
    }
    if (want_tip) {
      if (server->tooltip_dirty ||
          (now_ms - server->tooltip_last_render_ms) >= 950) {
        server->tooltip_dirty = false;
        server->tooltip_last_render_ms = now_ms;
        int tip_x = 0, tip_y = 0;
        modernwm_render_hud_tooltip(server, out_w, out_h, &tip_x, &tip_y);
        wlr_scene_node_set_position(&server->tooltip_scene_buf->node,
                                    out_x + tip_x, out_y + tip_y);
        wlr_scene_node_raise_to_top(&server->tooltip_scene_buf->node);
      }
    }
  }
}

void lock_session_now(struct modernwm_server *server) {
  if (!server || server->active_session_lock) return;
  long long now_ms = get_monotonic_ms();
  if (server->last_lock_spawn_ms > 0 && (now_ms - server->last_lock_spawn_ms) < 750LL) {
    return;
  }
  close_overlays(server);
  server->last_lock_spawn_ms = now_ms;
  server->idle_lock_triggered = true;

  const char *cmd = server->lock_command;
  char bin_path[640];
  if (!cmd[0] || strcasecmp(cmd, "mlock") == 0) {
    if (resolve_sibling_or_path_bin("mlock", bin_path, sizeof(bin_path))) {
      wlr_log(WLR_INFO, "Locking session via %s", bin_path);
      char *argv[] = {bin_path, NULL};
      spawn_exec_argv(bin_path, argv);
    } else if (resolve_sibling_or_path_bin("swaylock", bin_path, sizeof(bin_path))) {
      wlr_log(WLR_INFO, "mlock not found; locking session via %s -f", bin_path);
      char flag_f[] = "-f";
      char *argv[] = {bin_path, flag_f, NULL};
      spawn_exec_argv(bin_path, argv);
    } else {
      server->idle_lock_triggered = false;
      wlr_log(WLR_ERROR,
              "Cannot lock session: neither 'mlock' nor 'swaylock' found (run 'make mlock' or set [idle] lock_command)");
    }
  } else if (strcasecmp(cmd, "swaylock") == 0) {
    if (resolve_sibling_or_path_bin("swaylock", bin_path, sizeof(bin_path))) {
      wlr_log(WLR_INFO, "Locking session via %s -f", bin_path);
      char flag_f[] = "-f";
      char *argv[] = {bin_path, flag_f, NULL};
      spawn_exec_argv(bin_path, argv);
    } else if (resolve_sibling_or_path_bin("mlock", bin_path, sizeof(bin_path))) {
      wlr_log(WLR_INFO, "swaylock not found; locking session via %s", bin_path);
      char *argv[] = {bin_path, NULL};
      spawn_exec_argv(bin_path, argv);
    } else {
      server->idle_lock_triggered = false;
      wlr_log(WLR_ERROR,
              "Cannot lock session: neither 'swaylock' nor 'mlock' found");
    }
  } else {
    wlr_log(WLR_INFO, "Locking session via custom command: %s", cmd);
    spawn_command(cmd);
  }
}

int anim_timer_cb(void *data) {
  struct modernwm_server *server = data;
  long long now_ms = get_monotonic_ms();
  if (server->last_polkit_poll_ms == 0 || (now_ms - server->last_polkit_poll_ms) >= 2000LL) {
    server->last_polkit_poll_ms = now_ms;
    poll_polkit_agent(server);
  }
  if (server->idle_lock_timeout_sec > 0 && !server->session_locked &&
      !server->idle_lock_triggered &&
      (!server->idle_respect_inhibitors || server->idle_inhibitor_count == 0) &&
      server->last_activity_ms > 0 &&
      (now_ms - server->last_activity_ms) >= (long long)server->idle_lock_timeout_sec * 1000LL) {
    lock_session_now(server);
  }
  server->last_anim_ms = now_ms;

  if (!server->layout_tx_active) {
    if (!schedule_all_outputs_frame(server)) {
      update_desktop_scene(server);
    }
  }

  wl_event_source_timer_update(server->anim_timer, 500);
  return 0;
}

