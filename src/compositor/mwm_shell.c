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

struct modernwm_decoration {
  struct wlr_xdg_toplevel_decoration_v1 *wlr_deco;
  struct modernwm_window *window;
  struct wl_listener request_mode;
  struct wl_listener destroy;
};

/* ---------------- Scene Hit Testing & XDG / Layer Shell Lifecycle ---------------- */

/* Client-object caps (audit F6). Counting by list scan is O(n) per creation
 * with n bounded by the caps themselves (<=1024 windows), so no separate
 * accounting state can drift out of sync. Per-client counts are by pid;
 * pid <= 0 (identity unavailable) skips the per-client cap but never the
 * global one. */
static int count_windows_for_pid(const struct modernwm_server *server, pid_t pid) {
  if (pid <= 0) return 0;
  int cnt = 0;
  const struct modernwm_window *w;
  wl_list_for_each(w, &server->windows, link) {
    if (w->pid == pid) cnt++;
  }
  return cnt;
}

static int count_all_windows(const struct modernwm_server *server) {
  int cnt = 0;
  const struct modernwm_window *w;
  wl_list_for_each(w, &server->windows, link) cnt++;
  return cnt;
}

static bool window_cap_reached(const struct modernwm_server *server, pid_t pid) {
  if (count_all_windows(server) >= MODERNWM_MAX_WINDOWS_GLOBAL) return true;
  if (pid > 0 && count_windows_for_pid(server, pid) >= MODERNWM_MAX_TOPLEVELS_PER_CLIENT) {
    return true;
  }
  return false;
}

static int count_layer_surfaces_for_pid(const struct modernwm_server *server, pid_t pid) {
  if (pid <= 0) return 0;
  int cnt = 0;
  const struct modernwm_layer_surface *ls;
  wl_list_for_each(ls, &server->layer_surfaces, link) {
    if (ls->pid == pid) cnt++;
  }
  return cnt;
}

static int count_all_layer_surfaces(const struct modernwm_server *server) {
  int cnt = 0;
  const struct modernwm_layer_surface *ls;
  wl_list_for_each(ls, &server->layer_surfaces, link) cnt++;
  return cnt;
}

static struct wlr_surface *scene_surface_from_tree_at(
    struct wlr_scene_tree *root, double lx, double ly,
    void **data_out, double *sx, double *sy) {
  if (!root) return NULL;
  struct wlr_scene_node *node = wlr_scene_node_at(&root->node, lx, ly, sx, sy);
  if (!node || node->type != WLR_SCENE_NODE_BUFFER) {
    return NULL;
  }
  struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
  struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);
  if (!scene_surface) {
    return NULL;
  }
  if (data_out) {
    struct wlr_scene_tree *tree = node->parent;
    while (tree && tree->node.data == NULL) {
      tree = tree->node.parent;
    }
    *data_out = tree ? tree->node.data : NULL;
  }
  return scene_surface->surface;
}

bool scene_surface_at(struct modernwm_server *server, double lx, double ly,
                             struct wlr_surface **surface_out,
                             struct modernwm_window **window_out,
                             struct modernwm_layer_surface **layer_out,
                             int *layer_idx_out,
                             double *sx, double *sy) {
  *surface_out = NULL;
  if (window_out) *window_out = NULL;
  if (layer_out) *layer_out = NULL;
  if (layer_idx_out) *layer_idx_out = -1;

  static const int top_layers[2] = {
      ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
      ZWLR_LAYER_SHELL_V1_LAYER_TOP,
  };
  for (int i = 0; i < 2; i++) {
    int lyr = top_layers[i];
    void *d = NULL;
    struct wlr_surface *s =
        scene_surface_from_tree_at(server->layer_trees[lyr], lx, ly, &d, sx, sy);
    if (s) {
      *surface_out = s;
      if (layer_out) *layer_out = (struct modernwm_layer_surface *)d;
      if (layer_idx_out) *layer_idx_out = lyr;
      return true;
    }
  }

  {
    void *d = NULL;
    struct wlr_surface *s =
        scene_surface_from_tree_at(server->popup_tree, lx, ly, &d, sx, sy);
    if (s) {
      *surface_out = s;
      if (window_out) *window_out = (struct modernwm_window *)d;
      return true;
    }
  }

  {
    void *d = NULL;
    struct wlr_surface *s =
        scene_surface_from_tree_at(server->windows_tree, lx, ly, &d, sx, sy);
    if (s) {
      *surface_out = s;
      if (window_out) *window_out = (struct modernwm_window *)d;
      return true;
    }
  }

  static const int bot_layers[2] = {
      ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
      ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
  };
  for (int i = 0; i < 2; i++) {
    int lyr = bot_layers[i];
    void *d = NULL;
    struct wlr_surface *s =
        scene_surface_from_tree_at(server->layer_trees[lyr], lx, ly, &d, sx, sy);
    if (s) {
      *surface_out = s;
      if (layer_out) *layer_out = (struct modernwm_layer_surface *)d;
      if (layer_idx_out) *layer_idx_out = lyr;
      return true;
    }
  }
  return false;
}

static void xdg_toplevel_map(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, map);
  window->mapped = true;
  if (window->xdg_toplevel->parent != NULL ||
      is_auth_or_dialog_app(window->xdg_toplevel->app_id, window->xdg_toplevel->title)) {
    window->is_floating = true;
  }
  if (window->is_floating && window->float_box.width <= 0) {
    struct wlr_box geo = {0};
    window_get_box(window, &geo);
    if (geo.width >= 80 && geo.height >= 60) {
      int ow = 1600, oh = 960, ax = 0, ay = 0, aw = 1600, ah = 960;
      get_usable_work_area(window->server, &ax, &ay, &aw, &ah, &ow, &oh);
      (void)ow;
      (void)oh;
      int fw = geo.width > aw - 32 ? aw - 32 : geo.width;
      int fh = geo.height > ah - 32 ? ah - 32 : geo.height;
      window->float_box.width = fw;
      window->float_box.height = fh;
      window->float_box.x = ax + (aw - fw) / 2;
      window->float_box.y = ay + (ah - fh) / 2;
    }
  }
  refresh_window_title(window);
  if (window->workspace_idx == window->server->active_workspace_idx) {
    focus_window(window->server, window);
  } else {
    arrange_tiled_windows(window->server);
  }
}

static void xdg_toplevel_unmap(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, unmap);
  window->mapped = false;
  window->has_tile_rect = false;
  window->has_cfg = false;
  window->deco_mode_sent = false;
  window->tx_waiting_ack = false;
  window->tx_has_pending = false;
  window->tx_configure_serial = 0;
  window->tx_frame_done_sent = false;
  window_update_clip(window);
  if (window->server->grabbed_window == window) {
    window->server->drag_mode = MODERNWM_DRAG_NONE;
    window->server->grabbed_window = NULL;
  }
  if (window->server->hovered_window == window) {
    window->server->hovered_window = NULL;
  }
  if (window->server->focused_window == window) {
    window->server->focused_window = NULL;
    struct modernwm_window *next = NULL;
    struct modernwm_window *it;
    wl_list_for_each(it, &window->server->windows, link) {
      if (it != window && it->mapped && !it->is_override_redirect &&
          it->workspace_idx == window->server->active_workspace_idx) {
        next = it;
        break;
      }
    }
    if (!next) {
      window->server->monocle_fullscreen = false;
    }
    focus_window(window->server, next);
  } else {
    arrange_tiled_windows(window->server);
  }
}

static void xdg_toplevel_commit(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, commit);
  if (window->xdg_toplevel->base->initial_commit) {
    if (window->xdg_toplevel->parent != NULL ||
        is_auth_or_dialog_app(window->xdg_toplevel->app_id, window->xdg_toplevel->title)) {
      window->is_floating = true;
    }
    if (window->xdg_deco && window->xdg_toplevel->base->initialized &&
        !window->deco_mode_sent) {
      wlr_xdg_toplevel_decoration_v1_set_mode(
          window->xdg_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
      window->deco_mode_sent = true;
    }
    bool tiled = (window->server->autotile_enabled && !window->is_floating);
    int iw = 0, ih = 0;
    if (tiled) {
      compute_initial_tile_box(window->server, window, &iw, &ih);
    }
    wlr_xdg_toplevel_set_tiled(window->xdg_toplevel,
                               tiled ? (WLR_EDGE_TOP | WLR_EDGE_BOTTOM |
                                        WLR_EDGE_LEFT | WLR_EDGE_RIGHT)
                                     : WLR_EDGE_NONE);
    if (tiled) {
      wlr_xdg_toplevel_set_maximized(window->xdg_toplevel, false);
    }
    if (iw > 0 && ih > 0) {
      wlr_xdg_toplevel_set_bounds(window->xdg_toplevel, iw, ih);
    }
    wlr_xdg_toplevel_set_size(window->xdg_toplevel, iw, ih);
    window->last_cfg_w = iw;
    window->last_cfg_h = ih;
    window->last_cfg_tiled = tiled;
    window->has_cfg = true;
    return;
  }

  if (window->xdg_deco && window->xdg_toplevel->base->initialized &&
      !window->deco_mode_sent) {
    wlr_xdg_toplevel_decoration_v1_set_mode(
        window->xdg_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    window->deco_mode_sent = true;
  }

  if (window->server->layout_tx_active && window->tx_waiting_ack) {
    uint32_t cur_serial = window->xdg_toplevel->base->current.configure_serial;
    struct wlr_box cur_geo = {0};
    modernwm_xdg_surface_get_geometry(window->xdg_toplevel->base, &cur_geo);
    bool size_ready = (cur_geo.width == window->tx_w && cur_geo.height == window->tx_h);
    if ((int32_t)(cur_serial - window->tx_configure_serial) >= 0 || size_ready) {
      window->tx_waiting_ack = false;
      window->tx_frame_done_sent = false;
      maybe_finish_layout_transaction(window->server);
    } else if (!window->tx_frame_done_sent && window->xdg_toplevel->base->surface) {
      window->tx_frame_done_sent = true;
      struct timespec now_ts;
      clock_gettime(CLOCK_MONOTONIC, &now_ts);
      wlr_surface_send_frame_done(window->xdg_toplevel->base->surface, &now_ts);
    }
  }

  if (window->server->layout_tx_active) {
    /* Defer clip/position/floating re-layout until commit_layout_transaction()
     * so partially-resized siblings never mutate scene state mid-transaction. */
    return;
  }

  if (window->mapped && window->has_tile_rect &&
      window->scene_tree && window->scene_tree->node.enabled) {
    if (window->scene_tree->node.x != window->tile_x ||
        window->scene_tree->node.y != window->tile_y) {
      wlr_scene_node_set_position(&window->scene_tree->node,
                                  window->tile_x, window->tile_y);
    }
    window_update_clip(window);
    sync_window_surface_opacity(window->server, window);
    if (window->is_floating) {
      struct wlr_box geo = {0};
      modernwm_xdg_surface_get_geometry(window->xdg_toplevel->base, &geo);
      if (geo.width >= 60 && geo.height >= 40) {
        /* Clamp client-supplied geometry to the usable output area so a
         * near-INT_MAX set_window_geometry cannot overflow downstream
         * tx+tw / clip arithmetic (the map path at xdg_toplevel_map
         * already clamps; this commit path did not). */
        int aw = 1600, ah = 960;
        get_usable_work_area(window->server, NULL, NULL, &aw, &ah, NULL, NULL);
        if (aw < 60) aw = 60;
        if (ah < 40) ah = 40;
        int fw = geo.width > aw ? aw : geo.width;
        int fh = geo.height > ah ? ah : geo.height;
        if (fw != window->float_box.width || fh != window->float_box.height) {
          window->float_box.width = fw;
          window->float_box.height = fh;
          arrange_tiled_windows(window->server);
        }
      }
    }
  }
}

static void xdg_toplevel_request_maximize(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, xdg_request_maximize);
  if (!window->xdg_toplevel || !window->xdg_toplevel->base->initialized) return;
  bool tiled = (window->server->autotile_enabled && !window->is_floating);
  wlr_xdg_toplevel_set_maximized(window->xdg_toplevel,
                                 tiled ? false : window->xdg_toplevel->requested.maximized);
  wlr_xdg_surface_schedule_configure(window->xdg_toplevel->base);
}

static void xdg_toplevel_request_fullscreen(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, xdg_request_fullscreen);
  if (!window->xdg_toplevel || !window->xdg_toplevel->base->initialized) return;
  bool fs = window->xdg_toplevel->requested.fullscreen;
  wlr_xdg_toplevel_set_fullscreen(window->xdg_toplevel, fs);
  if (window->mapped) {
    window->server->monocle_fullscreen = fs;
    arrange_tiled_windows(window->server);
  } else {
    wlr_xdg_surface_schedule_configure(window->xdg_toplevel->base);
  }
}

static void xdg_toplevel_set_title(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, xdg_set_title);
  refresh_window_title(window);
}

static void xdg_toplevel_set_app_id(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, xdg_set_app_id);
  refresh_window_title(window);
}

/* Focus fallback + monocle reset shared by unmap and destroy paths.
 * Caller must have removed `window` from server->windows already. */
static void window_focus_fallback(struct modernwm_server *server,
                                  struct modernwm_window *window) {
  struct modernwm_window *next = NULL;
  struct modernwm_window *it;
  wl_list_for_each(it, &server->windows, link) {
    if (it != window && it->mapped && !it->is_override_redirect &&
        it->workspace_idx == server->active_workspace_idx) {
      next = it;
      break;
    }
  }
  if (!next) {
    server->monocle_fullscreen = false;
  }
  focus_window(server, next);
}

static void xdg_toplevel_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, destroy);
  if (window->server->grabbed_window == window) {
    window->server->drag_mode = MODERNWM_DRAG_NONE;
    window->server->grabbed_window = NULL;
  }
  if (window->server->hovered_window == window) {
    window->server->hovered_window = NULL;
  }
  bool was_focused = (window->server->focused_window == window);
  if (was_focused) {
    window->server->focused_window = NULL;
  }
  if (window->tx_waiting_ack) {
    window->tx_waiting_ack = false;
    window->tx_has_pending = false;
    maybe_finish_layout_transaction(window->server);
  }
  if (window->deco) {
    window->deco->window = NULL;
    window->deco = NULL;
  }
  window->xdg_deco = NULL;
  wl_list_remove(&window->map.link);
  wl_list_remove(&window->unmap.link);
  wl_list_remove(&window->commit.link);
  wl_list_remove(&window->destroy.link);
  wl_list_remove(&window->request_move.link);
  wl_list_remove(&window->request_resize.link);
  wl_list_remove(&window->xdg_request_maximize.link);
  wl_list_remove(&window->xdg_request_fullscreen.link);
  wl_list_remove(&window->xdg_set_title.link);
  wl_list_remove(&window->xdg_set_app_id.link);
  wl_list_remove(&window->link);
  if (was_focused) {
    window_focus_fallback(window->server, window);
  } else {
    arrange_tiled_windows(window->server);
  }
  window->xdg_scene_tree = NULL;
  if (window->popup_anchor) {
    wlr_scene_node_destroy(&window->popup_anchor->node);
    window->popup_anchor = NULL;
  }
  if (window->scene_tree) {
    wlr_scene_node_destroy(&window->scene_tree->node);
    window->scene_tree = NULL;
  }
  free(window);
}

void begin_interactive_window_drag(struct modernwm_window *window,
                                          enum modernwm_drag_mode mode, uint32_t edges) {
  if (!window || !window->mapped || !window->scene_tree || !window->server) return;
  struct modernwm_server *server = window->server;
  server->grabbed_window = window;
  server->drag_mode = mode;
  if (mode == MODERNWM_DRAG_MOVE_WINDOW) {
    server->grab_x = server->cursor->x - window->scene_tree->node.x;
    server->grab_y = server->cursor->y - window->scene_tree->node.y;
  } else {
    struct wlr_box geo = {0};
    window_get_box(window, &geo);
    int w = geo.width > 0 ? geo.width : window->tile_w;
    int h = geo.height > 0 ? geo.height : window->tile_h;
    double border_x = window->scene_tree->node.x + ((edges & WLR_EDGE_RIGHT) ? w : 0);
    double border_y = window->scene_tree->node.y + ((edges & WLR_EDGE_BOTTOM) ? h : 0);
    server->grab_x = server->cursor->x - border_x;
    server->grab_y = server->cursor->y - border_y;
    server->grab_geobox.x = window->scene_tree->node.x;
    server->grab_geobox.y = window->scene_tree->node.y;
    server->grab_geobox.width = w;
    server->grab_geobox.height = h;
    server->resize_edges = edges;
  }
}

static void xdg_toplevel_request_move(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, request_move);
  if (window->server->autotile_enabled && !window->is_floating) {
    return;
  }
  begin_interactive_window_drag(window, MODERNWM_DRAG_MOVE_WINDOW, 0);
}

static void xdg_toplevel_request_resize(struct wl_listener *listener, void *data) {
  struct modernwm_window *window = wl_container_of(listener, window, request_resize);
  if (window->server->autotile_enabled && !window->is_floating) {
    return;
  }
  struct wlr_xdg_toplevel_resize_event *event = data;
  begin_interactive_window_drag(window, MODERNWM_DRAG_RESIZE_WINDOW, event->edges);
}

static void assign_new_window_workspace(struct modernwm_server *server,
                                        struct modernwm_window *window) {
  int ws_idx = server->active_workspace_idx;
  if (ws_idx < 0 || ws_idx >= server->workspace_count) ws_idx = 0;
  window->workspace_idx = ws_idx;
}

static void detect_window_sandbox_context(struct modernwm_server *server,
                                          struct modernwm_window *window,
                                          struct wl_client *client) {
  if (!server || !window) return;
  window->is_sandboxed = false;
  window->sandbox_managed = false;
  window->sandbox_ws_idx = -1;
  window->sandbox_engine[0] = '\0';
  window->sandbox_instance[0] = '\0';

  /* 1. Kernel-authenticated socket / security-context attribution (unspoofable) */
  int sb_ws = -1;
  if (client && mwm_client_is_sandboxed(server, client, &sb_ws)) {
    /* sb_ws is only set for clients in a ModernWM msandbox domain (our own
     * sandbox socket, or a security-context instance_id of "ws-N"). */
    bool modernwm_domain = (sb_ws >= 0 && sb_ws < server->workspace_count);
    bool has_sec_ctx = false;
#ifdef MODERNWM_HAS_SECURITY_CONTEXT
    const struct wlr_security_context_v1_state *sec = NULL;
    if (server->security_context_mgr) {
      sec = wlr_security_context_manager_v1_lookup_client(server->security_context_mgr, client);
    }
    has_sec_ctx = (sec != NULL);
    /* Clients confined by an external sandbox manager (Flatpak) also present
     * a security context (sandbox_engine "org.flatpak"), but they are not in
     * a ModernWM domain: don't pin/classify their windows as sandboxed, and
     * return early so the user-ns fallback below doesn't re-flag Flatpak's
     * namespace. They remain untrusted for global filtering, which keys off
     * mwm_client_is_sandboxed(), not window->is_sandboxed. */
    if (sec && !modernwm_domain && sec->sandbox_engine &&
        strcmp(sec->sandbox_engine, "org.flatpak") == 0) {
      snprintf(window->sandbox_engine, sizeof(window->sandbox_engine), "%s", sec->sandbox_engine);
      if (sec->instance_id && sec->instance_id[0]) {
        snprintf(window->sandbox_instance, sizeof(window->sandbox_instance), "%s", sec->instance_id);
      }
      return;
    }
#endif
    window->is_sandboxed = true;
    /* mwm_client_is_sandboxed() now also matches foreign-userns clients,
     * which previously only reached the step-2 fallback below and were
     * labelled "user-ns". Preserve that label for this case (no ModernWM
     * domain, no security context) instead of calling it msandbox. */
    bool userns_only = (!modernwm_domain && !has_sec_ctx);
    snprintf(window->sandbox_engine, sizeof(window->sandbox_engine), "%s",
             userns_only ? "user-ns" : "modernwm-msandbox");
    if (modernwm_domain) {
      window->sandbox_managed = true;
      window->workspace_idx = sb_ws;
      window->sandbox_ws_idx = sb_ws;
      snprintf(window->sandbox_instance, sizeof(window->sandbox_instance), "ws-%d", sb_ws + 1);
    } else {
      window->sandbox_ws_idx = window->workspace_idx;
      if (userns_only) {
        snprintf(window->sandbox_instance, sizeof(window->sandbox_instance), "ws-%d",
                 window->workspace_idx + 1);
      }
    }
#ifdef MODERNWM_HAS_SECURITY_CONTEXT
    if (sec) {
      if (sec->sandbox_engine && sec->sandbox_engine[0]) {
        snprintf(window->sandbox_engine, sizeof(window->sandbox_engine), "%s", sec->sandbox_engine);
      }
      if (sec->instance_id && sec->instance_id[0]) {
        snprintf(window->sandbox_instance, sizeof(window->sandbox_instance), "%s", sec->instance_id);
      }
    }
#endif
    return;
  }

  /* 2. Kernel user-namespace check (unspoofable, unlike /proc/<pid>/environ).
   * This can only prove "externally confined", never "ModernWM domain": for
   * XWayland there is no wl_client to attribute, and an unknown userns may be
   * Flatpak or any other bwrap-style sandbox. Keep is_sandboxed for trust and
   * clipboard isolation, but leave sandbox_managed false so these windows are
   * not pinned to a workspace or reaped with a workspace sandbox. */
  if (window->pid > 0 && mwm_pid_in_foreign_user_ns(window->pid)) {
    window->is_sandboxed = true;
    window->sandbox_ws_idx = window->workspace_idx;
    snprintf(window->sandbox_engine, sizeof(window->sandbox_engine), "user-ns");
    snprintf(window->sandbox_instance, sizeof(window->sandbox_instance), "ws-%d",
             window->workspace_idx + 1);
  }
}

void server_new_xdg_toplevel(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_xdg_toplevel);
  struct wlr_xdg_toplevel *xdg_toplevel = data;

  /* Audit F6 cap: refuse (destroy the xdg_surface resource, which tears
   * down the toplevel in wlroots) rather than growing server state without
   * bound for a single client or overall. */
  {
    pid_t pid = 0;
    struct wl_client *client = wl_resource_get_client(xdg_toplevel->base->resource);
    if (client) wl_client_get_credentials(client, &pid, NULL, NULL);
    if (window_cap_reached(server, pid)) {
      wlr_log(WLR_ERROR,
              "Refusing XDG toplevel: client window cap reached (pid=%ld)",
              (long)pid);
      wl_resource_destroy(xdg_toplevel->base->resource);
      return;
    }
  }

  struct modernwm_window *window = calloc(1, sizeof(*window));
  if (!window) return;
  window->server = server;
  window->xdg_toplevel = xdg_toplevel;
  window->is_floating = (xdg_toplevel->parent != NULL);
  window->scene_tree = wlr_scene_tree_create(server->windows_tree);
  if (!window->scene_tree) {
    wlr_log(WLR_ERROR, "failed to create scene tree for XDG toplevel; aborting surface setup");
    free(window);
    return;
  }
  window->scene_tree->node.data = window;
  wlr_scene_node_set_enabled(&window->scene_tree->node, false);
  window->xdg_scene_tree =
      wlr_scene_xdg_surface_create(window->scene_tree, xdg_toplevel->base);
  xdg_toplevel->base->data = window->scene_tree;

  assign_new_window_workspace(server, window);
  refresh_window_title(window);

  struct wl_client *client = wl_resource_get_client(xdg_toplevel->base->resource);
  if (client) {
    wl_client_get_credentials(client, &window->pid, NULL, NULL);
    detect_window_sandbox_context(server, window, client);
  }

  window->map.notify = xdg_toplevel_map;
  wl_signal_add(&xdg_toplevel->base->surface->events.map, &window->map);
  window->unmap.notify = xdg_toplevel_unmap;
  wl_signal_add(&xdg_toplevel->base->surface->events.unmap, &window->unmap);
  window->commit.notify = xdg_toplevel_commit;
  wl_signal_add(&xdg_toplevel->base->surface->events.commit, &window->commit);
  window->destroy.notify = xdg_toplevel_destroy;
  wl_signal_add(&xdg_toplevel->events.destroy, &window->destroy);
  window->request_move.notify = xdg_toplevel_request_move;
  wl_signal_add(&xdg_toplevel->events.request_move, &window->request_move);
  window->request_resize.notify = xdg_toplevel_request_resize;
  wl_signal_add(&xdg_toplevel->events.request_resize, &window->request_resize);
  window->xdg_request_maximize.notify = xdg_toplevel_request_maximize;
  wl_signal_add(&xdg_toplevel->events.request_maximize, &window->xdg_request_maximize);
  window->xdg_request_fullscreen.notify = xdg_toplevel_request_fullscreen;
  wl_signal_add(&xdg_toplevel->events.request_fullscreen, &window->xdg_request_fullscreen);
  window->xdg_set_title.notify = xdg_toplevel_set_title;
  wl_signal_add(&xdg_toplevel->events.set_title, &window->xdg_set_title);
  window->xdg_set_app_id.notify = xdg_toplevel_set_app_id;
  wl_signal_add(&xdg_toplevel->events.set_app_id, &window->xdg_set_app_id);

  /* Append to tail so existing windows keep stable layout slots and initial tile size matches */
  wl_list_insert(server->windows.prev, &window->link);
}

static void xdg_popup_commit(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_popup *popup = wl_container_of(listener, popup, commit);
  if (!popup->xdg_popup || !popup->xdg_popup->base->initial_commit) return;
  struct modernwm_server *server = popup->server;
  if (server && server->output_layout && popup->xdg_popup->parent) {
    struct wlr_surface *root_surf = popup->xdg_popup->parent;
    struct wlr_xdg_surface *xdg_parent = NULL;
    int guard = 0;
    while (root_surf && guard++ < 16) {
      struct wlr_xdg_surface *xs = wlr_xdg_surface_try_from_wlr_surface(root_surf);
      if (!xs) break;
      xdg_parent = xs;
      if (xs->role == WLR_XDG_SURFACE_ROLE_POPUP && xs->popup && xs->popup->parent) {
        root_surf = xs->popup->parent;
      } else {
        break;
      }
    }
    struct wlr_scene_tree *root_tree = NULL;
    if (xdg_parent && xdg_parent->data) {
      root_tree = xdg_parent->data;
    } else if (root_surf) {
      struct wlr_layer_surface_v1 *ls = wlr_layer_surface_v1_try_from_wlr_surface(root_surf);
      if (ls && ls->data) {
        struct modernwm_layer_surface *mls = ls->data;
        if (mls->scene_layer && mls->scene_layer->tree) {
          root_tree = mls->scene_layer->tree;
        }
      }
    }
    if (root_tree) {
      int root_lx = 0, root_ly = 0;
      if (wlr_scene_node_coords(&root_tree->node, &root_lx, &root_ly)) {
        struct wlr_output *out =
            wlr_output_layout_output_at(server->output_layout, root_lx, root_ly);
        if (!out) {
          out = wlr_output_layout_get_center_output(server->output_layout);
        }
        if (out) {
          struct wlr_box out_box = {0};
          wlr_output_layout_get_box(server->output_layout, out, &out_box);
          if (out_box.width > 0 && out_box.height > 0) {
            struct wlr_box toplevel_box = {
                .x = out_box.x - root_lx,
                .y = out_box.y - root_ly,
                .width = out_box.width,
                .height = out_box.height,
            };
            wlr_xdg_popup_unconstrain_from_box(popup->xdg_popup, &toplevel_box);
          }
        }
      }
    }
  }
  wlr_xdg_surface_schedule_configure(popup->xdg_popup->base);
}

static void xdg_popup_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_popup *popup = wl_container_of(listener, popup, destroy);
  wl_list_remove(&popup->commit.link);
  wl_list_remove(&popup->destroy.link);
  free(popup);
}

/* Toplevel popups go into popup_tree (above all windows) via a per-window anchor
 * tree that mirrors the window position; nested popups stay under their parent
 * popup tree so surface-relative offsets keep working. Layer-shell popups keep
 * their existing parent tree. */
static struct wlr_scene_tree *popup_parent_tree(struct modernwm_server *server,
                                               struct wlr_xdg_surface *parent) {
  if (!parent || !parent->data) return NULL;
  struct wlr_scene_tree *parent_tree = parent->data;
  if (parent->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL) return parent_tree;
  struct modernwm_window *window;
  wl_list_for_each(window, &server->windows, link) {
    if (window->scene_tree != parent_tree) continue;
    if (!window->popup_anchor) {
      window->popup_anchor = wlr_scene_tree_create(server->popup_tree);
      if (!window->popup_anchor) return parent_tree;
      window->popup_anchor->node.data = window;
      wlr_scene_node_set_position(&window->popup_anchor->node,
                                  window->scene_tree->node.x, window->scene_tree->node.y);
      wlr_scene_node_set_enabled(&window->popup_anchor->node,
                                 window->scene_tree->node.enabled);
    }
    return window->popup_anchor;
  }
  return parent_tree;
}

void server_new_xdg_popup(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_xdg_popup);
  struct wlr_xdg_popup *xdg_popup = data;
  struct modernwm_popup *popup = calloc(1, sizeof(*popup));
  if (!popup) return;
  popup->server = server;
  popup->xdg_popup = xdg_popup;

  struct wlr_xdg_surface *parent =
      xdg_popup->parent ? wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent) : NULL;
  struct wlr_scene_tree *parent_tree = popup_parent_tree(server, parent);
  if (parent_tree) {
    xdg_popup->base->data = wlr_scene_xdg_surface_create(parent_tree, xdg_popup->base);
  }

  popup->commit.notify = xdg_popup_commit;
  wl_signal_add(&xdg_popup->base->surface->events.commit, &popup->commit);
  popup->destroy.notify = xdg_popup_destroy;
  wl_signal_add(&xdg_popup->events.destroy, &popup->destroy);
}

#ifdef MODERNWM_HAS_IDLE_INHIBIT
struct modernwm_idle_inhibitor {
  struct modernwm_server *server;
  struct wl_listener destroy;
};

static void idle_inhibitor_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_idle_inhibitor *inh = wl_container_of(listener, inh, destroy);
  struct modernwm_server *server = inh->server;
  wl_list_remove(&inh->destroy.link);
  free(inh);
  if (server) {
    if (server->idle_inhibitor_count > 0) server->idle_inhibitor_count--;
    if (server->idle_notifier) {
      wlr_idle_notifier_v1_set_inhibited(server->idle_notifier,
                                         server->idle_inhibitor_count > 0);
    }
  }
}

void server_new_idle_inhibitor(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_idle_inhibitor);
  struct wlr_idle_inhibitor_v1 *wlr_inh = data;
  if (!wlr_inh) return;
  struct modernwm_idle_inhibitor *inh = calloc(1, sizeof(*inh));
  if (!inh) return;
  inh->server = server;
  inh->destroy.notify = idle_inhibitor_destroy;
  wl_signal_add(&wlr_inh->events.destroy, &inh->destroy);
  server->idle_inhibitor_count++;
  if (server->idle_notifier) {
    wlr_idle_notifier_v1_set_inhibited(server->idle_notifier, true);
  }
}
#endif

#ifdef MODERNWM_HAS_XDG_DIALOG
void server_new_xdg_dialog(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_xdg_dialog);
  struct wlr_xdg_dialog_v1 *dialog = data;
  if (!dialog || !dialog->xdg_toplevel || !dialog->xdg_toplevel->base ||
      !dialog->xdg_toplevel->base->data) {
    return;
  }
  struct wlr_scene_tree *tree = dialog->xdg_toplevel->base->data;
  struct modernwm_window *window = tree->node.data;
  if (window) {
    window->is_floating = true;
    if (window->mapped) {
      arrange_tiled_windows(server);
    }
  }
}
#endif

static void xdg_decoration_request_mode(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_decoration *deco = wl_container_of(listener, deco, request_mode);
  if (deco->wlr_deco && deco->wlr_deco->toplevel && deco->wlr_deco->toplevel->base &&
      deco->wlr_deco->toplevel->base->initialized) {
    wlr_xdg_toplevel_decoration_v1_set_mode(
        deco->wlr_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    if (deco->window) deco->window->deco_mode_sent = true;
  }
}

static void xdg_decoration_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_decoration *deco = wl_container_of(listener, deco, destroy);
  if (deco->window) {
    if (deco->window->xdg_deco == deco->wlr_deco) {
      deco->window->xdg_deco = NULL;
      deco->window->deco_mode_sent = false;
    }
    if (deco->window->deco == deco) {
      deco->window->deco = NULL;
    }
  }
  wl_list_remove(&deco->request_mode.link);
  wl_list_remove(&deco->destroy.link);
  free(deco);
}

void server_new_xdg_decoration(struct wl_listener *listener, void *data) {
  (void)listener;
  struct wlr_xdg_toplevel_decoration_v1 *wlr_deco = data;
  if (!wlr_deco) return;
  struct modernwm_decoration *deco = calloc(1, sizeof(*deco));
  if (!deco) return;
  deco->wlr_deco = wlr_deco;
  if (wlr_deco->toplevel && wlr_deco->toplevel->base && wlr_deco->toplevel->base->data) {
    struct wlr_scene_tree *tree = wlr_deco->toplevel->base->data;
    struct modernwm_window *window = tree->node.data;
    if (window) {
      deco->window = window;
      window->xdg_deco = wlr_deco;
      window->deco = deco;
      window->deco_mode_sent = false;
    }
  }
  deco->request_mode.notify = xdg_decoration_request_mode;
  wl_signal_add(&wlr_deco->events.request_mode, &deco->request_mode);
  deco->destroy.notify = xdg_decoration_destroy;
  wl_signal_add(&wlr_deco->events.destroy, &deco->destroy);
  if (wlr_deco->toplevel && wlr_deco->toplevel->base &&
      wlr_deco->toplevel->base->initialized) {
    wlr_xdg_toplevel_decoration_v1_set_mode(
        wlr_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    if (deco->window) deco->window->deco_mode_sent = true;
  }
}

#ifdef MODERNWM_HAS_XWAYLAND
static void xwayland_surface_map(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, map);
  struct wlr_xwayland_surface *xsurface = window->xwayland_surface;
  if (!xsurface) return;

  window->mapped = true;
  window->is_override_redirect = xsurface->override_redirect;
  refresh_window_title(window);

  if (window->is_override_redirect) {
    wlr_scene_node_set_enabled(&window->scene_tree->node, true);
    wlr_scene_node_set_position(&window->scene_tree->node, xsurface->x, xsurface->y);
    wlr_scene_node_raise_to_top(&window->scene_tree->node);
#if (WLR_VERSION_MAJOR > 0) || (WLR_VERSION_MINOR >= 20)
    bool wants_focus = wlr_xwayland_surface_override_redirect_wants_focus(xsurface);
#else
    bool wants_focus = wlr_xwayland_or_surface_wants_focus(xsurface);
#endif
    if (wants_focus) {
      focus_window(window->server, window);
    }
    return;
  }

  bool fixed_size = false;
  if (xsurface->size_hints) {
    bool has_minmax = true;
#ifdef MODERNWM_HAS_XCB_WM
    has_minmax = ((xsurface->size_hints->flags &
                   (XCB_ICCCM_SIZE_HINT_P_MIN_SIZE | XCB_ICCCM_SIZE_HINT_P_MAX_SIZE)) ==
                  (XCB_ICCCM_SIZE_HINT_P_MIN_SIZE | XCB_ICCCM_SIZE_HINT_P_MAX_SIZE));
#endif
    fixed_size = (has_minmax &&
                  xsurface->size_hints->min_width > 0 &&
                  xsurface->size_hints->min_width == xsurface->size_hints->max_width &&
                  xsurface->size_hints->min_height > 0 &&
                  xsurface->size_hints->min_height == xsurface->size_hints->max_height);
  }

  bool ewmh_float = xsurface->modal;
#ifdef MODERNWM_HAS_XCB_WM
  if (!ewmh_float && window->server->ewmh_ready &&
      xsurface->window_type && xsurface->window_type_len > 0) {
    const xcb_ewmh_connection_t *ewmh = &window->server->ewmh;
    for (size_t i = 0; i < xsurface->window_type_len; i++) {
      xcb_atom_t wt = xsurface->window_type[i];
      if (wt == ewmh->_NET_WM_WINDOW_TYPE_DIALOG ||
          wt == ewmh->_NET_WM_WINDOW_TYPE_UTILITY ||
          wt == ewmh->_NET_WM_WINDOW_TYPE_SPLASH ||
          wt == ewmh->_NET_WM_WINDOW_TYPE_TOOLBAR ||
          wt == ewmh->_NET_WM_WINDOW_TYPE_MENU ||
          wt == ewmh->_NET_WM_WINDOW_TYPE_DROPDOWN_MENU ||
          wt == ewmh->_NET_WM_WINDOW_TYPE_POPUP_MENU ||
          wt == ewmh->_NET_WM_WINDOW_TYPE_TOOLTIP ||
          wt == ewmh->_NET_WM_WINDOW_TYPE_NOTIFICATION) {
        ewmh_float = true;
        break;
      }
    }
  }
#endif

  if (xsurface->parent != NULL || fixed_size || ewmh_float ||
      is_auth_or_dialog_app(xsurface->class, xsurface->title)) {
    window->is_floating = true;
    if (xsurface->width > 0 && xsurface->height > 0 && window->float_box.width <= 0) {
      int ax = 0, ay = 0, aw = 1600, ah = 960;
      get_usable_work_area(window->server, &ax, &ay, &aw, &ah, NULL, NULL);
      window->float_box.width = xsurface->width;
      window->float_box.height = xsurface->height;
      window->float_box.x = ax + (aw - xsurface->width) / 2;
      window->float_box.y = ay + (ah - xsurface->height) / 2;
    }
  }
  if (window->workspace_idx == window->server->active_workspace_idx) {
    if (xsurface->fullscreen) {
      window->server->monocle_fullscreen = true;
    }
    focus_window(window->server, window);
  } else {
    arrange_tiled_windows(window->server);
  }
}

static void xwayland_surface_unmap(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, unmap);
  window->mapped = false;
  window->has_tile_rect = false;
  window->has_cfg = false;
  window->tx_waiting_ack = false;
  window->tx_has_pending = false;
  window->tx_configure_serial = 0;
  window->tx_frame_done_sent = false;
  window_update_clip(window);
  if (window->scene_tree) {
    wlr_scene_node_set_enabled(&window->scene_tree->node, false);
  }

  if (window->is_override_redirect) {
    if (window->server->focused_window) {
      focus_window(window->server, window->server->focused_window);
    }
    return;
  }

  if (window->server->grabbed_window == window) {
    window->server->drag_mode = MODERNWM_DRAG_NONE;
    window->server->grabbed_window = NULL;
  }
  if (window->server->hovered_window == window) {
    window->server->hovered_window = NULL;
  }
  if (window->server->focused_window == window) {
    window->server->focused_window = NULL;
    struct modernwm_window *next = NULL;
    struct modernwm_window *it;
    wl_list_for_each(it, &window->server->windows, link) {
      if (it != window && it->mapped && !it->is_override_redirect &&
          it->workspace_idx == window->server->active_workspace_idx) {
        next = it;
        break;
      }
    }
    if (!next) {
      window->server->monocle_fullscreen = false;
    }
    focus_window(window->server, next);
  } else {
    arrange_tiled_windows(window->server);
  }
}

static void xsurface_scene_tree_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, xsurface_tree_destroy);
  if (window->xsurface_tree_listener_attached) {
    wl_list_remove(&window->xsurface_tree_destroy.link);
    window->xsurface_tree_listener_attached = false;
  }
  window->xsurface_scene_tree = NULL;
}

static void xwayland_surface_commit(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, commit);
  if (window->server->layout_tx_active && window->tx_waiting_ack) {
    struct wlr_box cur_geo = {0};
    window_get_box(window, &cur_geo);
    bool resized = (cur_geo.width == window->tx_w && cur_geo.height == window->tx_h) ||
                   (cur_geo.width > 0 && cur_geo.height > 0 &&
                    (cur_geo.width != window->tx_orig_w || cur_geo.height != window->tx_orig_h));
    if (resized) {
      window->tx_waiting_ack = false;
      window->tx_frame_done_sent = false;
      maybe_finish_layout_transaction(window->server);
    } else if (!window->tx_frame_done_sent && window->xwayland_surface &&
               window->xwayland_surface->surface) {
      window->tx_frame_done_sent = true;
      struct timespec now_ts;
      clock_gettime(CLOCK_MONOTONIC, &now_ts);
      wlr_surface_send_frame_done(window->xwayland_surface->surface, &now_ts);
    }
  }
  if (window->server->layout_tx_active) {
    return;
  }
  if (!window->mapped || !window->scene_tree || !window->scene_tree->node.enabled) {
    return;
  }
  if (window->is_override_redirect && window->xwayland_surface) {
    wlr_scene_node_set_position(&window->scene_tree->node,
                                window->xwayland_surface->x,
                                window->xwayland_surface->y);
    return;
  }
  if (window->has_tile_rect) {
    if (window->scene_tree->node.x != window->tile_x ||
        window->scene_tree->node.y != window->tile_y) {
      wlr_scene_node_set_position(&window->scene_tree->node,
                                  window->tile_x, window->tile_y);
    }
    window_update_clip(window);
    sync_window_surface_opacity(window->server, window);
  }
}

static void xwayland_surface_associate(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, associate);
  struct wlr_xwayland_surface *xsurface = window->xwayland_surface;
  if (!xsurface || !xsurface->surface) return;

  if (window->xsurface_scene_tree) {
    if (window->xsurface_tree_listener_attached) {
      wl_list_remove(&window->xsurface_tree_destroy.link);
      window->xsurface_tree_listener_attached = false;
    }
    wlr_scene_node_destroy(&window->xsurface_scene_tree->node);
    window->xsurface_scene_tree = NULL;
  }

  window->xsurface_scene_tree =
      wlr_scene_subsurface_tree_create(window->scene_tree, xsurface->surface);
  if (window->xsurface_scene_tree) {
    window->xsurface_tree_destroy.notify = xsurface_scene_tree_destroy;
    wl_signal_add(&window->xsurface_scene_tree->node.events.destroy,
                  &window->xsurface_tree_destroy);
    window->xsurface_tree_listener_attached = true;
  }

  if (window->xsurface_listeners_attached) {
    wl_list_remove(&window->map.link);
    wl_list_remove(&window->unmap.link);
    wl_list_remove(&window->commit.link);
    window->xsurface_listeners_attached = false;
  }
  window->map.notify = xwayland_surface_map;
  wl_signal_add(&xsurface->surface->events.map, &window->map);
  window->unmap.notify = xwayland_surface_unmap;
  wl_signal_add(&xsurface->surface->events.unmap, &window->unmap);
  window->commit.notify = xwayland_surface_commit;
  wl_signal_add(&xsurface->surface->events.commit, &window->commit);
  window->xsurface_listeners_attached = true;
  if (xsurface->surface->mapped) {
    xwayland_surface_map(&window->map, NULL);
  }
}

static void xwayland_surface_dissociate(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, dissociate);
  if (window->mapped) {
    xwayland_surface_unmap(&window->unmap, NULL);
  }
  if (window->xsurface_listeners_attached) {
    wl_list_remove(&window->map.link);
    wl_list_remove(&window->unmap.link);
    wl_list_remove(&window->commit.link);
    wl_list_init(&window->map.link);
    wl_list_init(&window->unmap.link);
    wl_list_init(&window->commit.link);
    window->xsurface_listeners_attached = false;
  }
  if (window->xsurface_tree_listener_attached) {
    wl_list_remove(&window->xsurface_tree_destroy.link);
    window->xsurface_tree_listener_attached = false;
  }
  if (window->xsurface_scene_tree) {
    wlr_scene_node_destroy(&window->xsurface_scene_tree->node);
    window->xsurface_scene_tree = NULL;
  }
  if (window->scene_tree) {
    wlr_scene_node_set_enabled(&window->scene_tree->node, false);
  }
}

static void xwayland_surface_request_configure(struct wl_listener *listener, void *data) {
  struct modernwm_window *window = wl_container_of(listener, window, request_configure);
  struct wlr_xwayland_surface_configure_event *ev = data;
  struct wlr_xwayland_surface *xsurface = window->xwayland_surface;
  if (!xsurface) return;

  if (xsurface->override_redirect || !window->mapped || window->is_floating ||
      !window->server->autotile_enabled) {
    wlr_xwayland_surface_configure(xsurface, ev->x, ev->y, ev->width, ev->height);
    if (xsurface->override_redirect && window->mapped) {
      wlr_scene_node_set_position(&window->scene_tree->node, ev->x, ev->y);
    } else if (window->is_floating && window->mapped && ev->width > 0 && ev->height > 0) {
      window->float_box.x = ev->x;
      window->float_box.y = ev->y;
      window->float_box.width = ev->width;
      window->float_box.height = ev->height;
      arrange_tiled_windows(window->server);
    }
  } else if (window->has_tile_rect) {
    wlr_xwayland_surface_configure(xsurface,
                                   (int16_t)window->tile_x, (int16_t)window->tile_y,
                                   (uint16_t)window->tile_w, (uint16_t)window->tile_h);
  }
}

static void xwayland_surface_request_fullscreen(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, request_fullscreen);
  struct wlr_xwayland_surface *xsurface = window->xwayland_surface;
  if (!xsurface) return;
  wlr_xwayland_surface_set_fullscreen(xsurface, xsurface->fullscreen);
  if (!window->is_override_redirect && window->mapped) {
    window->server->monocle_fullscreen = xsurface->fullscreen;
    arrange_tiled_windows(window->server);
  }
}

static void xwayland_surface_request_activate(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, request_activate);
  if (window->mapped && !window->is_override_redirect &&
      window->workspace_idx == window->server->active_workspace_idx) {
    focus_window(window->server, window);
  }
}

static void xwayland_surface_set_title(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, set_title);
  refresh_window_title(window);
}

static void xwayland_surface_set_class(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, set_class);
  refresh_window_title(window);
}

static void xwayland_surface_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_window *window = wl_container_of(listener, window, destroy);
  if (window->server->grabbed_window == window) {
    window->server->drag_mode = MODERNWM_DRAG_NONE;
    window->server->grabbed_window = NULL;
  }
  if (window->server->hovered_window == window) {
    window->server->hovered_window = NULL;
  }
  bool was_focused = (window->server->focused_window == window);
  if (was_focused) {
    window->server->focused_window = NULL;
  }
  if (window->tx_waiting_ack) {
    window->tx_waiting_ack = false;
    window->tx_has_pending = false;
    window->tx_frame_done_sent = false;
    maybe_finish_layout_transaction(window->server);
  }
  if (window->xsurface_listeners_attached) {
    wl_list_remove(&window->map.link);
    wl_list_remove(&window->unmap.link);
    wl_list_remove(&window->commit.link);
    window->xsurface_listeners_attached = false;
  }
  if (window->xsurface_tree_listener_attached) {
    wl_list_remove(&window->xsurface_tree_destroy.link);
    window->xsurface_tree_listener_attached = false;
  }
  window->xsurface_scene_tree = NULL;
  wl_list_remove(&window->associate.link);
  wl_list_remove(&window->dissociate.link);
  wl_list_remove(&window->request_configure.link);
  wl_list_remove(&window->request_fullscreen.link);
  wl_list_remove(&window->request_activate.link);
  wl_list_remove(&window->set_title.link);
  wl_list_remove(&window->set_class.link);
  wl_list_remove(&window->destroy.link);
  wl_list_remove(&window->link);
  if (was_focused) {
    window_focus_fallback(window->server, window);
  } else {
    arrange_tiled_windows(window->server);
  }
  if (window->popup_anchor) {
    wlr_scene_node_destroy(&window->popup_anchor->node);
    window->popup_anchor = NULL;
  }
  if (window->scene_tree) {
    wlr_scene_node_destroy(&window->scene_tree->node);
    window->scene_tree = NULL;
  }
  free(window);
}

void server_new_xwayland_surface(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_xwayland_surface);
  struct wlr_xwayland_surface *xsurface = data;

  /* Audit F6 cap, same limits as XDG toplevels. wlroots exposes no
   * per-surface destroy for XWayland surfaces, so refuse by not creating
   * (or associating) a window; the surface stays unmanaged and invisible
   * and server-side state remains bounded. */
  if (window_cap_reached(server, xsurface->pid)) {
    wlr_log(WLR_ERROR,
            "Refusing XWayland surface: client window cap reached (pid=%ld)",
            (long)xsurface->pid);
    return;
  }

  struct modernwm_window *window = calloc(1, sizeof(*window));
  if (!window) return;
  window->server = server;
  window->is_xwayland = true;
  window->is_override_redirect = xsurface->override_redirect;
  window->xwayland_surface = xsurface;
  window->pid = xsurface->pid;
  window->scene_tree = wlr_scene_tree_create(server->windows_tree);
  if (!window->scene_tree) {
    wlr_log(WLR_ERROR, "failed to create scene tree for XWayland surface; aborting surface setup");
    free(window);
    return;
  }
  window->scene_tree->node.data = window;
  wlr_scene_node_set_enabled(&window->scene_tree->node, false);

  wl_list_init(&window->map.link);
  wl_list_init(&window->unmap.link);
  wl_list_init(&window->commit.link);
  wl_list_init(&window->xsurface_tree_destroy.link);

  assign_new_window_workspace(server, window);
  detect_window_sandbox_context(server, window, NULL);
  refresh_window_title(window);

  window->associate.notify = xwayland_surface_associate;
  wl_signal_add(&xsurface->events.associate, &window->associate);
  window->dissociate.notify = xwayland_surface_dissociate;
  wl_signal_add(&xsurface->events.dissociate, &window->dissociate);
  window->request_configure.notify = xwayland_surface_request_configure;
  wl_signal_add(&xsurface->events.request_configure, &window->request_configure);
  window->request_fullscreen.notify = xwayland_surface_request_fullscreen;
  wl_signal_add(&xsurface->events.request_fullscreen, &window->request_fullscreen);
  window->request_activate.notify = xwayland_surface_request_activate;
  wl_signal_add(&xsurface->events.request_activate, &window->request_activate);
  window->set_title.notify = xwayland_surface_set_title;
  wl_signal_add(&xsurface->events.set_title, &window->set_title);
  window->set_class.notify = xwayland_surface_set_class;
  wl_signal_add(&xsurface->events.set_class, &window->set_class);
  window->destroy.notify = xwayland_surface_destroy;
  wl_signal_add(&xsurface->events.destroy, &window->destroy);

  wl_list_insert(server->windows.prev, &window->link);

  if (xsurface->surface) {
    xwayland_surface_associate(&window->associate, NULL);
  }
}

void server_xwayland_ready(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_server *server = wl_container_of(listener, server, xwayland_ready);
  if (!server->xwayland) return;
  if (server->xwayland->display_name && server->xwayland->display_name[0]) {
    setenv("DISPLAY", server->xwayland->display_name, true);
    wlr_log(WLR_INFO, "XWayland ready on DISPLAY=%s", server->xwayland->display_name);
#ifdef MODERNWM_HAS_XCB_WM
    if (server->ewmh_ready) {
      xcb_ewmh_connection_wipe(&server->ewmh);
      server->ewmh_ready = false;
    }
    if (server->xcb_conn) {
      xcb_disconnect(server->xcb_conn);
      server->xcb_conn = NULL;
    }
    server->xcb_conn = xcb_connect(server->xwayland->display_name, NULL);
    if (server->xcb_conn && !xcb_connection_has_error(server->xcb_conn)) {
      xcb_intern_atom_cookie_t *cookies =
          xcb_ewmh_init_atoms(server->xcb_conn, &server->ewmh);
      if (cookies && xcb_ewmh_init_atoms_replies(&server->ewmh, cookies, NULL)) {
        server->ewmh_ready = true;
        wlr_log(WLR_INFO, "XWayland EWMH/ICCCM atoms initialized (xcb-util-wm)");
      } else {
        wlr_log(WLR_ERROR, "Failed to initialize XWayland EWMH atoms");
      }
    } else if (server->xcb_conn) {
      xcb_disconnect(server->xcb_conn);
      server->xcb_conn = NULL;
    }
#endif
    sync_session_environment(server->standalone_session || server->session != NULL);
    float max_scale = 1.0f;
    struct modernwm_output *out;
    wl_list_for_each(out, &server->outputs, link) {
      if (out->wlr_output && out->wlr_output->enabled && out->scale > max_scale) {
        max_scale = out->scale;
      }
    }
    int dpi = (int)llround(96.0f * max_scale);
    if (dpi < 96) dpi = 96;
    if (dpi > 384) dpi = 384;
    server->last_xft_dpi = dpi;
    int csz = server->cursor_size > 0 ? server->cursor_size : 24;
    merge_xwayland_xrdb(dpi, "rgb", csz, server->cursor_theme, false);
    if ((server->session || server->standalone_session) && server->polkit_agent_pid <= 0) {
      start_polkit_agent(server);
    }
  }
  wlr_xwayland_set_seat(server->xwayland, server->seat);
  float root_scale = 1.0f;
  struct modernwm_output *out2;
  wl_list_for_each(out2, &server->outputs, link) {
    if (out2->wlr_output && out2->wlr_output->enabled && out2->scale > root_scale) {
      root_scale = out2->scale;
    }
  }
  struct wlr_xcursor *xc = wlr_xcursor_manager_get_xcursor(server->cursor_mgr, "default", root_scale);
  if (xc && xc->image_count > 0) {
    struct wlr_xcursor_image *img = xc->images[0];
#if (WLR_VERSION_MAJOR > 0) || (WLR_VERSION_MINOR >= 18)
    wlr_xwayland_set_cursor(server->xwayland, wlr_xcursor_image_get_buffer(img),
                            img->hotspot_x, img->hotspot_y);
#else
    wlr_xwayland_set_cursor(server->xwayland, img->buffer, img->width * 4,
                            img->width, img->height, img->hotspot_x, img->hotspot_y);
#endif
  }
}
#endif

/* ---------------- wlr-layer-shell-unstable-v1 Lifecycle ---------------- */

static void update_external_mbar_state(struct modernwm_server *server) {
  if (!server) return;
  bool found = false;
  struct modernwm_layer_surface *ls;
  wl_list_for_each(ls, &server->layer_surfaces, link) {
    if (ls->mapped && ls->layer_surface && ls->layer_surface->namespace &&
        strcmp(ls->layer_surface->namespace, "mbar") == 0) {
      found = true;
      break;
    }
  }
  server->external_mbar_mapped = found;
}

void focus_layer_surface(struct modernwm_server *server,
                                struct modernwm_layer_surface *ls) {
  if (!server || server->session_locked) return;
  if (ls && (!ls->layer_surface || !ls->layer_surface->surface || !ls->mapped ||
             ls->layer_surface->current.keyboard_interactive ==
                 ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE)) {
    return;
  }
  server->focused_layer = ls;
  if (!ls) {
    if (server->focused_window &&
        !server->sys_menu_open && !server->launcher_open) {
      focus_window(server, server->focused_window);
    } else {
      wlr_seat_keyboard_notify_clear_focus(server->seat);
    }
    return;
  }
  if (!server->sys_menu_open && !server->launcher_open) {
    struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
    if (kb) {
      wlr_seat_keyboard_notify_enter(server->seat, ls->layer_surface->surface,
                                     kb->keycodes, kb->num_keycodes, &kb->modifiers);
    }
  }
}

static void arrange_layer_pass(struct modernwm_server *server,
                               struct wlr_output *target_output,
                               const struct wlr_box *full_area,
                               struct wlr_box *usable_area,
                               bool exclusive) {
  static const enum zwlr_layer_shell_v1_layer order[4] = {
      ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
      ZWLR_LAYER_SHELL_V1_LAYER_TOP,
      ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM,
      ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND,
  };
  for (int i = 0; i < 4; i++) {
    struct modernwm_layer_surface *ls;
    wl_list_for_each(ls, &server->layer_surfaces, link) {
      if (!ls->layer_surface || !ls->scene_layer) continue;
      if (ls->layer_surface->output != target_output) continue;
      if (ls->layer_surface->current.layer != order[i]) continue;
      bool is_excl = (ls->layer_surface->current.exclusive_zone > 0);
      if (is_excl != exclusive) continue;
      wlr_scene_layer_surface_v1_configure(ls->scene_layer, full_area, usable_area);
    }
  }
}

void arrange_layers(struct modernwm_server *server) {
  struct modernwm_output *prim = get_primary_output(server);
  bool any_enabled = false;
  bool builtin_hud = server->status_bar_enabled && !server->external_mbar_mapped;
  struct modernwm_output *out;
  wl_list_for_each(out, &server->outputs, link) {
    if (!out->wlr_output || !out->wlr_output->enabled) continue;
    struct wlr_box full_area = {0};
    if (server->output_layout) {
      wlr_output_layout_get_box(server->output_layout, out->wlr_output, &full_area);
    }
    if (full_area.width <= 0 || full_area.height <= 0) continue;
    out->geometry = full_area;
    any_enabled = true;

    int hud_reserved = modernwm_hud_reserved_h(server);
    struct wlr_box usable_area = full_area;
    if (out == prim && builtin_hud) {
      if (server->status_bar_bottom) {
        usable_area.height -= hud_reserved;
      } else {
        usable_area.y += hud_reserved;
        usable_area.height -= hud_reserved;
      }
      if (usable_area.height < 120) usable_area.height = 120;
    }

    arrange_layer_pass(server, out->wlr_output, &full_area, &usable_area, true);
    arrange_layer_pass(server, out->wlr_output, &full_area, &usable_area, false);
    out->usable_area = usable_area;
    if (out == prim) {
      server->usable_area = usable_area;
    }
  }

  if (!any_enabled) {
    int hud_reserved = modernwm_hud_reserved_h(server);
    struct wlr_box usable_area = {.x = 0, .y = 0, .width = 1600, .height = 960};
    if (builtin_hud) {
      if (server->status_bar_bottom) {
        usable_area.height -= hud_reserved;
      } else {
        usable_area.y += hud_reserved;
        usable_area.height -= hud_reserved;
      }
      if (usable_area.height < 120) usable_area.height = 120;
    }
    server->usable_area = usable_area;
  } else if (prim && prim->usable_area.width > 0 && prim->usable_area.height > 0) {
    server->usable_area = prim->usable_area;
  }

  struct modernwm_layer_surface *excl = NULL;
  static const enum zwlr_layer_shell_v1_layer top_layers[2] = {
      ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY,
      ZWLR_LAYER_SHELL_V1_LAYER_TOP,
  };
  for (int i = 0; i < 2 && !excl; i++) {
    struct modernwm_layer_surface *ls;
    wl_list_for_each(ls, &server->layer_surfaces, link) {
      if (!ls->mapped || !ls->layer_surface) continue;
      if (ls->layer_surface->current.layer == top_layers[i] &&
          ls->layer_surface->current.keyboard_interactive ==
              ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
        excl = ls;
        break;
      }
    }
  }
  if (excl) {
    focus_layer_surface(server, excl);
  } else if (server->focused_layer &&
             (!server->focused_layer->mapped ||
              server->focused_layer->layer_surface->current.keyboard_interactive ==
                  ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE)) {
    focus_layer_surface(server, NULL);
  }
}

static void layer_surface_map(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_layer_surface *ls = wl_container_of(listener, ls, map);
  ls->mapped = true;
  if (ls->scene_layer && ls->scene_layer->tree) {
    wlr_scene_node_set_enabled(&ls->scene_layer->tree->node, true);
  }
  update_external_mbar_state(ls->server);
  arrange_layers(ls->server);
  arrange_tiled_windows(ls->server);
  if (ls->layer_surface &&
      ls->layer_surface->current.keyboard_interactive !=
          ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
    focus_layer_surface(ls->server, ls);
  }
  process_cursor_motion(ls->server, (uint32_t)get_monotonic_ms());
}

static void layer_surface_unmap(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_layer_surface *ls = wl_container_of(listener, ls, unmap);
  ls->mapped = false;
  if (ls->scene_layer && ls->scene_layer->tree) {
    wlr_scene_node_set_enabled(&ls->scene_layer->tree->node, false);
  }
  if (ls->server->focused_layer == ls) {
    ls->server->focused_layer = NULL;
  }
  update_external_mbar_state(ls->server);
  arrange_layers(ls->server);
  arrange_tiled_windows(ls->server);
  if (!ls->server->focused_layer) {
    wlr_seat_pointer_clear_focus(ls->server->seat);
    focus_layer_surface(ls->server, NULL);
    process_cursor_motion(ls->server, (uint32_t)get_monotonic_ms());
  }
  wake_compositor_loop(ls->server);
}

static void layer_surface_commit(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_layer_surface *ls = wl_container_of(listener, ls, commit);
  struct wlr_layer_surface_v1 *layer_surface = ls->layer_surface;
  if (!layer_surface) return;

  if ((layer_surface->current.committed & WLR_LAYER_SURFACE_V1_STATE_LAYER) != 0) {
    enum zwlr_layer_shell_v1_layer lyr = layer_surface->current.layer;
    if ((unsigned)lyr <= ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY &&
        ls->server->layer_trees[lyr] && ls->scene_layer && ls->scene_layer->tree) {
      wlr_scene_node_reparent(&ls->scene_layer->tree->node,
                              ls->server->layer_trees[lyr]);
    }
  }
  if (layer_surface->initial_commit || layer_surface->current.committed != 0) {
    struct wlr_box prev_usable = ls->server->usable_area;
    arrange_layers(ls->server);
    if (prev_usable.x != ls->server->usable_area.x ||
        prev_usable.y != ls->server->usable_area.y ||
        prev_usable.width != ls->server->usable_area.width ||
        prev_usable.height != ls->server->usable_area.height) {
      arrange_tiled_windows(ls->server);
    }
  }
}

static void layer_surface_new_popup(struct wl_listener *listener, void *data) {
  struct modernwm_layer_surface *ls = wl_container_of(listener, ls, new_popup);
  struct wlr_xdg_popup *xdg_popup = data;
  if (ls && ls->scene_layer && ls->scene_layer->tree && xdg_popup && xdg_popup->base) {
    xdg_popup->base->data =
        wlr_scene_xdg_surface_create(ls->scene_layer->tree, xdg_popup->base);
  }
}

static void layer_surface_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_layer_surface *ls = wl_container_of(listener, ls, destroy);
  struct modernwm_server *server = ls->server;
  if (server->focused_layer == ls) {
    server->focused_layer = NULL;
  }
  wl_list_remove(&ls->map.link);
  wl_list_remove(&ls->unmap.link);
  wl_list_remove(&ls->commit.link);
  wl_list_remove(&ls->destroy.link);
  wl_list_remove(&ls->new_popup.link);
  wl_list_remove(&ls->link);
  free(ls);
  update_external_mbar_state(server);
  arrange_layers(server);
  arrange_tiled_windows(server);
  if (!server->focused_layer) {
    wlr_seat_pointer_clear_focus(server->seat);
    focus_layer_surface(server, NULL);
    process_cursor_motion(server, (uint32_t)get_monotonic_ms());
  }
  wake_compositor_loop(server);
}

void server_new_layer_surface(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_layer_surface);
  struct wlr_layer_surface_v1 *layer_surface = data;

  if (!layer_surface->output) {
    struct modernwm_output *prim = get_primary_output(server);
    if (prim && prim->wlr_output) {
      layer_surface->output = prim->wlr_output;
    } else if (!wl_list_empty(&server->outputs)) {
      struct modernwm_output *out = wl_container_of(server->outputs.next, out, link);
      layer_surface->output = out->wlr_output;
    }
  }
  if (!layer_surface->output) {
    wlr_layer_surface_v1_destroy(layer_surface);
    return;
  }

  /* Audit F6 cap: per-client and global layer-surface limits. */
  pid_t ls_pid = 0;
  {
    struct wl_client *client =
        wl_resource_get_client(layer_surface->surface->resource);
    if (client) wl_client_get_credentials(client, &ls_pid, NULL, NULL);
    if (count_all_layer_surfaces(server) >= MODERNWM_MAX_LAYER_SURFACES_GLOBAL ||
        (ls_pid > 0 && count_layer_surfaces_for_pid(server, ls_pid) >=
                           MODERNWM_MAX_LAYER_SURFACES_PER_CLIENT)) {
      wlr_log(WLR_ERROR,
              "Refusing layer surface: cap reached (pid=%ld)", (long)ls_pid);
      wlr_layer_surface_v1_destroy(layer_surface);
      return;
    }
  }

  struct modernwm_layer_surface *ls = calloc(1, sizeof(*ls));
  if (!ls) {
    wlr_layer_surface_v1_destroy(layer_surface);
    return;
  }
  ls->server = server;
  ls->layer_surface = layer_surface;
  ls->pid = ls_pid;

  enum zwlr_layer_shell_v1_layer lyr = layer_surface->pending.layer;
  if ((unsigned)lyr > ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
    lyr = ZWLR_LAYER_SHELL_V1_LAYER_TOP;
  }
  ls->scene_layer =
      wlr_scene_layer_surface_v1_create(server->layer_trees[lyr], layer_surface);
  if (!ls->scene_layer || !ls->scene_layer->tree) {
    free(ls);
    wlr_layer_surface_v1_destroy(layer_surface);
    return;
  }
  ls->scene_layer->tree->node.data = ls;
  layer_surface->data = ls;

  ls->map.notify = layer_surface_map;
  wl_signal_add(&layer_surface->surface->events.map, &ls->map);
  ls->unmap.notify = layer_surface_unmap;
  wl_signal_add(&layer_surface->surface->events.unmap, &ls->unmap);
  ls->commit.notify = layer_surface_commit;
  wl_signal_add(&layer_surface->surface->events.commit, &ls->commit);
  ls->destroy.notify = layer_surface_destroy;
  wl_signal_add(&layer_surface->events.destroy, &ls->destroy);
  ls->new_popup.notify = layer_surface_new_popup;
  wl_signal_add(&layer_surface->events.new_popup, &ls->new_popup);

  wl_list_insert(&server->layer_surfaces, &ls->link);
}

