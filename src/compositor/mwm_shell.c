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
  struct modernwm_planet *planet;
  struct wl_listener request_mode;
  struct wl_listener destroy;
};

/* ---------------- Scene Hit Testing & XDG / Layer Shell Lifecycle ---------------- */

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
                             struct modernwm_planet **planet_out,
                             struct modernwm_layer_surface **layer_out,
                             int *layer_idx_out,
                             double *sx, double *sy) {
  *surface_out = NULL;
  if (planet_out) *planet_out = NULL;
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
        scene_surface_from_tree_at(server->windows_tree, lx, ly, &d, sx, sy);
    if (s) {
      *surface_out = s;
      if (planet_out) *planet_out = (struct modernwm_planet *)d;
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
  struct modernwm_planet *planet = wl_container_of(listener, planet, map);
  planet->mapped = true;
  if (planet->xdg_toplevel->parent != NULL ||
      is_auth_or_dialog_app(planet->xdg_toplevel->app_id, planet->xdg_toplevel->title)) {
    planet->is_floating = true;
  }
  if (planet->is_floating && planet->float_box.width <= 0) {
    struct wlr_box geo = {0};
    planet_get_box(planet, &geo);
    if (geo.width >= 80 && geo.height >= 60) {
      int ow = 1600, oh = 960, ax = 0, ay = 0, aw = 1600, ah = 960;
      get_usable_work_area(planet->server, &ax, &ay, &aw, &ah, &ow, &oh);
      (void)ow;
      (void)oh;
      int fw = geo.width > aw - 32 ? aw - 32 : geo.width;
      int fh = geo.height > ah - 32 ? ah - 32 : geo.height;
      planet->float_box.width = fw;
      planet->float_box.height = fh;
      planet->float_box.x = ax + (aw - fw) / 2;
      planet->float_box.y = ay + (ah - fh) / 2;
    }
  }
  refresh_planet_title(planet);
  if (planet->workspace_idx == planet->server->active_workspace_idx) {
    focus_planet(planet->server, planet);
  } else {
    arrange_tiled_planets(planet->server);
  }
}

static void xdg_toplevel_unmap(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, unmap);
  planet->mapped = false;
  planet->has_tile_rect = false;
  planet->has_cfg = false;
  planet->deco_mode_sent = false;
  planet->tx_waiting_ack = false;
  planet->tx_has_pending = false;
  planet->tx_configure_serial = 0;
  planet->tx_frame_done_sent = false;
  planet_update_clip(planet);
  if (planet->server->grabbed_planet == planet) {
    planet->server->drag_mode = MODERNWM_DRAG_NONE;
    planet->server->grabbed_planet = NULL;
  }
  if (planet->server->hovered_planet == planet) {
    planet->server->hovered_planet = NULL;
  }
  if (planet->server->focused_planet == planet) {
    planet->server->focused_planet = NULL;
    struct modernwm_planet *next = NULL;
    struct modernwm_planet *it;
    wl_list_for_each(it, &planet->server->planets, link) {
      if (it != planet && it->mapped && !it->is_override_redirect &&
          it->workspace_idx == planet->server->active_workspace_idx) {
        next = it;
        break;
      }
    }
    if (!next) {
      planet->server->monocle_fullscreen = false;
    }
    focus_planet(planet->server, next);
  } else {
    arrange_tiled_planets(planet->server);
  }
}

static void xdg_toplevel_commit(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, commit);
  if (planet->xdg_toplevel->base->initial_commit) {
    if (planet->xdg_toplevel->parent != NULL ||
        is_auth_or_dialog_app(planet->xdg_toplevel->app_id, planet->xdg_toplevel->title)) {
      planet->is_floating = true;
    }
    if (planet->xdg_deco && planet->xdg_toplevel->base->initialized &&
        !planet->deco_mode_sent) {
      wlr_xdg_toplevel_decoration_v1_set_mode(
          planet->xdg_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
      planet->deco_mode_sent = true;
    }
    bool tiled = (planet->server->autotile_enabled && !planet->is_floating);
    int iw = 0, ih = 0;
    if (tiled) {
      compute_initial_tile_box(planet->server, planet, &iw, &ih);
    }
    wlr_xdg_toplevel_set_tiled(planet->xdg_toplevel,
                               tiled ? (WLR_EDGE_TOP | WLR_EDGE_BOTTOM |
                                        WLR_EDGE_LEFT | WLR_EDGE_RIGHT)
                                     : WLR_EDGE_NONE);
    if (tiled) {
      wlr_xdg_toplevel_set_maximized(planet->xdg_toplevel, false);
    }
    if (iw > 0 && ih > 0) {
      wlr_xdg_toplevel_set_bounds(planet->xdg_toplevel, iw, ih);
    }
    wlr_xdg_toplevel_set_size(planet->xdg_toplevel, iw, ih);
    planet->last_cfg_w = iw;
    planet->last_cfg_h = ih;
    planet->last_cfg_tiled = tiled;
    planet->has_cfg = true;
    return;
  }

  if (planet->xdg_deco && planet->xdg_toplevel->base->initialized &&
      !planet->deco_mode_sent) {
    wlr_xdg_toplevel_decoration_v1_set_mode(
        planet->xdg_deco, WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
    planet->deco_mode_sent = true;
  }

  if (planet->server->layout_tx_active && planet->tx_waiting_ack) {
    uint32_t cur_serial = planet->xdg_toplevel->base->current.configure_serial;
    struct wlr_box cur_geo = {0};
    modernwm_xdg_surface_get_geometry(planet->xdg_toplevel->base, &cur_geo);
    bool size_ready = (cur_geo.width == planet->tx_w && cur_geo.height == planet->tx_h);
    if ((int32_t)(cur_serial - planet->tx_configure_serial) >= 0 || size_ready) {
      planet->tx_waiting_ack = false;
      planet->tx_frame_done_sent = false;
      maybe_finish_layout_transaction(planet->server);
    } else if (!planet->tx_frame_done_sent && planet->xdg_toplevel->base->surface) {
      planet->tx_frame_done_sent = true;
      struct timespec now_ts;
      clock_gettime(CLOCK_MONOTONIC, &now_ts);
      wlr_surface_send_frame_done(planet->xdg_toplevel->base->surface, &now_ts);
    }
  }

  if (planet->server->layout_tx_active) {
    /* Defer clip/position/floating re-layout until commit_layout_transaction()
     * so partially-resized siblings never mutate scene state mid-transaction. */
    return;
  }

  if (planet->mapped && planet->has_tile_rect &&
      planet->scene_tree && planet->scene_tree->node.enabled) {
    if (planet->scene_tree->node.x != planet->tile_x ||
        planet->scene_tree->node.y != planet->tile_y) {
      wlr_scene_node_set_position(&planet->scene_tree->node,
                                  planet->tile_x, planet->tile_y);
    }
    planet_update_clip(planet);
    sync_planet_surface_opacity(planet->server, planet);
    if (planet->is_floating) {
      struct wlr_box geo = {0};
      modernwm_xdg_surface_get_geometry(planet->xdg_toplevel->base, &geo);
      if (geo.width >= 60 && geo.height >= 40 &&
          (geo.width != planet->float_box.width || geo.height != planet->float_box.height)) {
        planet->float_box.width = geo.width;
        planet->float_box.height = geo.height;
        arrange_tiled_planets(planet->server);
      }
    }
  }
}

static void xdg_toplevel_request_maximize(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, xdg_request_maximize);
  if (!planet->xdg_toplevel || !planet->xdg_toplevel->base->initialized) return;
  bool tiled = (planet->server->autotile_enabled && !planet->is_floating);
  wlr_xdg_toplevel_set_maximized(planet->xdg_toplevel,
                                 tiled ? false : planet->xdg_toplevel->requested.maximized);
  wlr_xdg_surface_schedule_configure(planet->xdg_toplevel->base);
}

static void xdg_toplevel_request_fullscreen(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, xdg_request_fullscreen);
  if (!planet->xdg_toplevel || !planet->xdg_toplevel->base->initialized) return;
  bool fs = planet->xdg_toplevel->requested.fullscreen;
  wlr_xdg_toplevel_set_fullscreen(planet->xdg_toplevel, fs);
  if (planet->mapped) {
    planet->server->monocle_fullscreen = fs;
    arrange_tiled_planets(planet->server);
  } else {
    wlr_xdg_surface_schedule_configure(planet->xdg_toplevel->base);
  }
}

static void xdg_toplevel_set_title(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, xdg_set_title);
  refresh_planet_title(planet);
}

static void xdg_toplevel_set_app_id(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, xdg_set_app_id);
  refresh_planet_title(planet);
}

/* Focus fallback + monocle reset shared by unmap and destroy paths.
 * Caller must have removed `planet` from server->planets already. */
static void planet_focus_fallback(struct modernwm_server *server,
                                  struct modernwm_planet *planet) {
  struct modernwm_planet *next = NULL;
  struct modernwm_planet *it;
  wl_list_for_each(it, &server->planets, link) {
    if (it != planet && it->mapped && !it->is_override_redirect &&
        it->workspace_idx == server->active_workspace_idx) {
      next = it;
      break;
    }
  }
  if (!next) {
    server->monocle_fullscreen = false;
  }
  focus_planet(server, next);
}

static void xdg_toplevel_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, destroy);
  if (planet->server->grabbed_planet == planet) {
    planet->server->drag_mode = MODERNWM_DRAG_NONE;
    planet->server->grabbed_planet = NULL;
  }
  if (planet->server->hovered_planet == planet) {
    planet->server->hovered_planet = NULL;
  }
  bool was_focused = (planet->server->focused_planet == planet);
  if (was_focused) {
    planet->server->focused_planet = NULL;
  }
  if (planet->tx_waiting_ack) {
    planet->tx_waiting_ack = false;
    planet->tx_has_pending = false;
    maybe_finish_layout_transaction(planet->server);
  }
  if (planet->deco) {
    planet->deco->planet = NULL;
    planet->deco = NULL;
  }
  planet->xdg_deco = NULL;
  wl_list_remove(&planet->map.link);
  wl_list_remove(&planet->unmap.link);
  wl_list_remove(&planet->commit.link);
  wl_list_remove(&planet->destroy.link);
  wl_list_remove(&planet->request_move.link);
  wl_list_remove(&planet->request_resize.link);
  wl_list_remove(&planet->xdg_request_maximize.link);
  wl_list_remove(&planet->xdg_request_fullscreen.link);
  wl_list_remove(&planet->xdg_set_title.link);
  wl_list_remove(&planet->xdg_set_app_id.link);
  wl_list_remove(&planet->link);
  if (was_focused) {
    planet_focus_fallback(planet->server, planet);
  } else {
    arrange_tiled_planets(planet->server);
  }
  planet->xdg_scene_tree = NULL;
  if (planet->scene_tree) {
    wlr_scene_node_destroy(&planet->scene_tree->node);
    planet->scene_tree = NULL;
  }
  free(planet);
}

void begin_interactive_window_drag(struct modernwm_planet *planet,
                                          enum modernwm_drag_mode mode, uint32_t edges) {
  if (!planet || !planet->mapped || !planet->scene_tree || !planet->server) return;
  struct modernwm_server *server = planet->server;
  server->grabbed_planet = planet;
  server->drag_mode = mode;
  if (mode == MODERNWM_DRAG_MOVE_WINDOW) {
    server->grab_x = server->cursor->x - planet->scene_tree->node.x;
    server->grab_y = server->cursor->y - planet->scene_tree->node.y;
  } else {
    struct wlr_box geo = {0};
    planet_get_box(planet, &geo);
    int w = geo.width > 0 ? geo.width : planet->tile_w;
    int h = geo.height > 0 ? geo.height : planet->tile_h;
    double border_x = planet->scene_tree->node.x + ((edges & WLR_EDGE_RIGHT) ? w : 0);
    double border_y = planet->scene_tree->node.y + ((edges & WLR_EDGE_BOTTOM) ? h : 0);
    server->grab_x = server->cursor->x - border_x;
    server->grab_y = server->cursor->y - border_y;
    server->grab_geobox.x = planet->scene_tree->node.x;
    server->grab_geobox.y = planet->scene_tree->node.y;
    server->grab_geobox.width = w;
    server->grab_geobox.height = h;
    server->resize_edges = edges;
  }
}

static void xdg_toplevel_request_move(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, request_move);
  if (planet->server->autotile_enabled && !planet->is_floating) {
    return;
  }
  begin_interactive_window_drag(planet, MODERNWM_DRAG_MOVE_WINDOW, 0);
}

static void xdg_toplevel_request_resize(struct wl_listener *listener, void *data) {
  struct modernwm_planet *planet = wl_container_of(listener, planet, request_resize);
  if (planet->server->autotile_enabled && !planet->is_floating) {
    return;
  }
  struct wlr_xdg_toplevel_resize_event *event = data;
  begin_interactive_window_drag(planet, MODERNWM_DRAG_RESIZE_WINDOW, event->edges);
}

static void assign_new_planet_workspace(struct modernwm_server *server,
                                        struct modernwm_planet *planet) {
  int ws_idx = server->active_workspace_idx;
  if (ws_idx < 0 || ws_idx >= server->workspace_count) ws_idx = 0;
  planet->workspace_idx = ws_idx;
}

static void detect_planet_sandbox_context(struct modernwm_server *server,
                                          struct modernwm_planet *planet,
                                          struct wl_client *client) {
  if (!server || !planet) return;
  planet->is_sandboxed = false;
  planet->sandbox_ws_idx = -1;
  planet->sandbox_engine[0] = '\0';
  planet->sandbox_instance[0] = '\0';

  /* 1. Kernel-authenticated socket / security-context attribution (unspoofable) */
  int sb_ws = -1;
  if (client && mwm_client_is_sandboxed(server, client, &sb_ws)) {
    planet->is_sandboxed = true;
    snprintf(planet->sandbox_engine, sizeof(planet->sandbox_engine), "modernwm-msandbox");
    if (sb_ws >= 0 && sb_ws < server->workspace_count) {
      planet->workspace_idx = sb_ws;
      planet->sandbox_ws_idx = sb_ws;
      snprintf(planet->sandbox_instance, sizeof(planet->sandbox_instance), "ws-%d", sb_ws + 1);
    } else {
      planet->sandbox_ws_idx = planet->workspace_idx;
    }
#ifdef MODERNWM_HAS_SECURITY_CONTEXT
    if (server->security_context_mgr) {
      const struct wlr_security_context_v1_state *sec =
          wlr_security_context_manager_v1_lookup_client(server->security_context_mgr, client);
      if (sec) {
        if (sec->sandbox_engine && sec->sandbox_engine[0]) {
          snprintf(planet->sandbox_engine, sizeof(planet->sandbox_engine), "%s", sec->sandbox_engine);
        }
        if (sec->instance_id && sec->instance_id[0]) {
          snprintf(planet->sandbox_instance, sizeof(planet->sandbox_instance), "%s", sec->instance_id);
        }
      }
    }
#endif
    return;
  }

  /* 2. Kernel user-namespace check (unspoofable, unlike /proc/<pid>/environ) */
  if (planet->pid > 0 && mwm_pid_in_foreign_user_ns(planet->pid)) {
    planet->is_sandboxed = true;
    planet->sandbox_ws_idx = planet->workspace_idx;
    snprintf(planet->sandbox_engine, sizeof(planet->sandbox_engine), "user-ns");
    snprintf(planet->sandbox_instance, sizeof(planet->sandbox_instance), "ws-%d",
             planet->workspace_idx + 1);
  }
}

void server_new_xdg_toplevel(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_xdg_toplevel);
  struct wlr_xdg_toplevel *xdg_toplevel = data;

  struct modernwm_planet *planet = calloc(1, sizeof(*planet));
  if (!planet) return;
  planet->server = server;
  planet->xdg_toplevel = xdg_toplevel;
  planet->is_floating = (xdg_toplevel->parent != NULL);
  planet->scene_tree = wlr_scene_tree_create(server->windows_tree);
  if (!planet->scene_tree) {
    wlr_log(WLR_ERROR, "failed to create scene tree for XDG toplevel; aborting surface setup");
    free(planet);
    return;
  }
  planet->scene_tree->node.data = planet;
  wlr_scene_node_set_enabled(&planet->scene_tree->node, false);
  planet->xdg_scene_tree =
      wlr_scene_xdg_surface_create(planet->scene_tree, xdg_toplevel->base);
  xdg_toplevel->base->data = planet->scene_tree;

  assign_new_planet_workspace(server, planet);
  refresh_planet_title(planet);

  struct wl_client *client = wl_resource_get_client(xdg_toplevel->base->resource);
  if (client) {
    wl_client_get_credentials(client, &planet->pid, NULL, NULL);
    detect_planet_sandbox_context(server, planet, client);
  }

  planet->map.notify = xdg_toplevel_map;
  wl_signal_add(&xdg_toplevel->base->surface->events.map, &planet->map);
  planet->unmap.notify = xdg_toplevel_unmap;
  wl_signal_add(&xdg_toplevel->base->surface->events.unmap, &planet->unmap);
  planet->commit.notify = xdg_toplevel_commit;
  wl_signal_add(&xdg_toplevel->base->surface->events.commit, &planet->commit);
  planet->destroy.notify = xdg_toplevel_destroy;
  wl_signal_add(&xdg_toplevel->events.destroy, &planet->destroy);
  planet->request_move.notify = xdg_toplevel_request_move;
  wl_signal_add(&xdg_toplevel->events.request_move, &planet->request_move);
  planet->request_resize.notify = xdg_toplevel_request_resize;
  wl_signal_add(&xdg_toplevel->events.request_resize, &planet->request_resize);
  planet->xdg_request_maximize.notify = xdg_toplevel_request_maximize;
  wl_signal_add(&xdg_toplevel->events.request_maximize, &planet->xdg_request_maximize);
  planet->xdg_request_fullscreen.notify = xdg_toplevel_request_fullscreen;
  wl_signal_add(&xdg_toplevel->events.request_fullscreen, &planet->xdg_request_fullscreen);
  planet->xdg_set_title.notify = xdg_toplevel_set_title;
  wl_signal_add(&xdg_toplevel->events.set_title, &planet->xdg_set_title);
  planet->xdg_set_app_id.notify = xdg_toplevel_set_app_id;
  wl_signal_add(&xdg_toplevel->events.set_app_id, &planet->xdg_set_app_id);

  /* Append to tail so existing windows keep stable layout slots and initial tile size matches */
  wl_list_insert(server->planets.prev, &planet->link);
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

void server_new_xdg_popup(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_xdg_popup);
  struct wlr_xdg_popup *xdg_popup = data;
  struct modernwm_popup *popup = calloc(1, sizeof(*popup));
  if (!popup) return;
  popup->server = server;
  popup->xdg_popup = xdg_popup;

  struct wlr_xdg_surface *parent =
      xdg_popup->parent ? wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent) : NULL;
  if (parent && parent->data) {
    struct wlr_scene_tree *parent_tree = parent->data;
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
  struct modernwm_planet *planet = tree->node.data;
  if (planet) {
    planet->is_floating = true;
    if (planet->mapped) {
      arrange_tiled_planets(server);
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
    if (deco->planet) deco->planet->deco_mode_sent = true;
  }
}

static void xdg_decoration_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_decoration *deco = wl_container_of(listener, deco, destroy);
  if (deco->planet) {
    if (deco->planet->xdg_deco == deco->wlr_deco) {
      deco->planet->xdg_deco = NULL;
      deco->planet->deco_mode_sent = false;
    }
    if (deco->planet->deco == deco) {
      deco->planet->deco = NULL;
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
    struct modernwm_planet *planet = tree->node.data;
    if (planet) {
      deco->planet = planet;
      planet->xdg_deco = wlr_deco;
      planet->deco = deco;
      planet->deco_mode_sent = false;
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
    if (deco->planet) deco->planet->deco_mode_sent = true;
  }
}

#ifdef MODERNWM_HAS_XWAYLAND
static void xwayland_surface_map(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, map);
  struct wlr_xwayland_surface *xsurface = planet->xwayland_surface;
  if (!xsurface) return;

  planet->mapped = true;
  planet->is_override_redirect = xsurface->override_redirect;
  refresh_planet_title(planet);

  if (planet->is_override_redirect) {
    wlr_scene_node_set_enabled(&planet->scene_tree->node, true);
    wlr_scene_node_set_position(&planet->scene_tree->node, xsurface->x, xsurface->y);
    wlr_scene_node_raise_to_top(&planet->scene_tree->node);
#if (WLR_VERSION_MAJOR > 0) || (WLR_VERSION_MINOR >= 20)
    bool wants_focus = wlr_xwayland_surface_override_redirect_wants_focus(xsurface);
#else
    bool wants_focus = wlr_xwayland_or_surface_wants_focus(xsurface);
#endif
    if (wants_focus) {
      focus_planet(planet->server, planet);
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
  if (!ewmh_float && planet->server->ewmh_ready &&
      xsurface->window_type && xsurface->window_type_len > 0) {
    const xcb_ewmh_connection_t *ewmh = &planet->server->ewmh;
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
    planet->is_floating = true;
    if (xsurface->width > 0 && xsurface->height > 0 && planet->float_box.width <= 0) {
      int ax = 0, ay = 0, aw = 1600, ah = 960;
      get_usable_work_area(planet->server, &ax, &ay, &aw, &ah, NULL, NULL);
      planet->float_box.width = xsurface->width;
      planet->float_box.height = xsurface->height;
      planet->float_box.x = ax + (aw - xsurface->width) / 2;
      planet->float_box.y = ay + (ah - xsurface->height) / 2;
    }
  }
  if (planet->workspace_idx == planet->server->active_workspace_idx) {
    if (xsurface->fullscreen) {
      planet->server->monocle_fullscreen = true;
    }
    focus_planet(planet->server, planet);
  } else {
    arrange_tiled_planets(planet->server);
  }
}

static void xwayland_surface_unmap(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, unmap);
  planet->mapped = false;
  planet->has_tile_rect = false;
  planet->has_cfg = false;
  planet->tx_waiting_ack = false;
  planet->tx_has_pending = false;
  planet->tx_configure_serial = 0;
  planet->tx_frame_done_sent = false;
  planet_update_clip(planet);
  if (planet->scene_tree) {
    wlr_scene_node_set_enabled(&planet->scene_tree->node, false);
  }

  if (planet->is_override_redirect) {
    if (planet->server->focused_planet) {
      focus_planet(planet->server, planet->server->focused_planet);
    }
    return;
  }

  if (planet->server->grabbed_planet == planet) {
    planet->server->drag_mode = MODERNWM_DRAG_NONE;
    planet->server->grabbed_planet = NULL;
  }
  if (planet->server->hovered_planet == planet) {
    planet->server->hovered_planet = NULL;
  }
  if (planet->server->focused_planet == planet) {
    planet->server->focused_planet = NULL;
    struct modernwm_planet *next = NULL;
    struct modernwm_planet *it;
    wl_list_for_each(it, &planet->server->planets, link) {
      if (it != planet && it->mapped && !it->is_override_redirect &&
          it->workspace_idx == planet->server->active_workspace_idx) {
        next = it;
        break;
      }
    }
    if (!next) {
      planet->server->monocle_fullscreen = false;
    }
    focus_planet(planet->server, next);
  } else {
    arrange_tiled_planets(planet->server);
  }
}

static void xsurface_scene_tree_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, xsurface_tree_destroy);
  if (planet->xsurface_tree_listener_attached) {
    wl_list_remove(&planet->xsurface_tree_destroy.link);
    planet->xsurface_tree_listener_attached = false;
  }
  planet->xsurface_scene_tree = NULL;
}

static void xwayland_surface_commit(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, commit);
  if (planet->server->layout_tx_active && planet->tx_waiting_ack) {
    struct wlr_box cur_geo = {0};
    planet_get_box(planet, &cur_geo);
    bool resized = (cur_geo.width == planet->tx_w && cur_geo.height == planet->tx_h) ||
                   (cur_geo.width > 0 && cur_geo.height > 0 &&
                    (cur_geo.width != planet->tx_orig_w || cur_geo.height != planet->tx_orig_h));
    if (resized) {
      planet->tx_waiting_ack = false;
      planet->tx_frame_done_sent = false;
      maybe_finish_layout_transaction(planet->server);
    } else if (!planet->tx_frame_done_sent && planet->xwayland_surface &&
               planet->xwayland_surface->surface) {
      planet->tx_frame_done_sent = true;
      struct timespec now_ts;
      clock_gettime(CLOCK_MONOTONIC, &now_ts);
      wlr_surface_send_frame_done(planet->xwayland_surface->surface, &now_ts);
    }
  }
  if (planet->server->layout_tx_active) {
    return;
  }
  if (!planet->mapped || !planet->scene_tree || !planet->scene_tree->node.enabled) {
    return;
  }
  if (planet->is_override_redirect && planet->xwayland_surface) {
    wlr_scene_node_set_position(&planet->scene_tree->node,
                                planet->xwayland_surface->x,
                                planet->xwayland_surface->y);
    return;
  }
  if (planet->has_tile_rect) {
    if (planet->scene_tree->node.x != planet->tile_x ||
        planet->scene_tree->node.y != planet->tile_y) {
      wlr_scene_node_set_position(&planet->scene_tree->node,
                                  planet->tile_x, planet->tile_y);
    }
    planet_update_clip(planet);
    sync_planet_surface_opacity(planet->server, planet);
  }
}

static void xwayland_surface_associate(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, associate);
  struct wlr_xwayland_surface *xsurface = planet->xwayland_surface;
  if (!xsurface || !xsurface->surface) return;

  if (planet->xsurface_scene_tree) {
    if (planet->xsurface_tree_listener_attached) {
      wl_list_remove(&planet->xsurface_tree_destroy.link);
      planet->xsurface_tree_listener_attached = false;
    }
    wlr_scene_node_destroy(&planet->xsurface_scene_tree->node);
    planet->xsurface_scene_tree = NULL;
  }

  planet->xsurface_scene_tree =
      wlr_scene_subsurface_tree_create(planet->scene_tree, xsurface->surface);
  if (planet->xsurface_scene_tree) {
    planet->xsurface_tree_destroy.notify = xsurface_scene_tree_destroy;
    wl_signal_add(&planet->xsurface_scene_tree->node.events.destroy,
                  &planet->xsurface_tree_destroy);
    planet->xsurface_tree_listener_attached = true;
  }

  if (planet->xsurface_listeners_attached) {
    wl_list_remove(&planet->map.link);
    wl_list_remove(&planet->unmap.link);
    wl_list_remove(&planet->commit.link);
    planet->xsurface_listeners_attached = false;
  }
  planet->map.notify = xwayland_surface_map;
  wl_signal_add(&xsurface->surface->events.map, &planet->map);
  planet->unmap.notify = xwayland_surface_unmap;
  wl_signal_add(&xsurface->surface->events.unmap, &planet->unmap);
  planet->commit.notify = xwayland_surface_commit;
  wl_signal_add(&xsurface->surface->events.commit, &planet->commit);
  planet->xsurface_listeners_attached = true;
  if (xsurface->surface->mapped) {
    xwayland_surface_map(&planet->map, NULL);
  }
}

static void xwayland_surface_dissociate(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, dissociate);
  if (planet->mapped) {
    xwayland_surface_unmap(&planet->unmap, NULL);
  }
  if (planet->xsurface_listeners_attached) {
    wl_list_remove(&planet->map.link);
    wl_list_remove(&planet->unmap.link);
    wl_list_remove(&planet->commit.link);
    wl_list_init(&planet->map.link);
    wl_list_init(&planet->unmap.link);
    wl_list_init(&planet->commit.link);
    planet->xsurface_listeners_attached = false;
  }
  if (planet->xsurface_tree_listener_attached) {
    wl_list_remove(&planet->xsurface_tree_destroy.link);
    planet->xsurface_tree_listener_attached = false;
  }
  if (planet->xsurface_scene_tree) {
    wlr_scene_node_destroy(&planet->xsurface_scene_tree->node);
    planet->xsurface_scene_tree = NULL;
  }
  if (planet->scene_tree) {
    wlr_scene_node_set_enabled(&planet->scene_tree->node, false);
  }
}

static void xwayland_surface_request_configure(struct wl_listener *listener, void *data) {
  struct modernwm_planet *planet = wl_container_of(listener, planet, request_configure);
  struct wlr_xwayland_surface_configure_event *ev = data;
  struct wlr_xwayland_surface *xsurface = planet->xwayland_surface;
  if (!xsurface) return;

  if (xsurface->override_redirect || !planet->mapped || planet->is_floating ||
      !planet->server->autotile_enabled) {
    wlr_xwayland_surface_configure(xsurface, ev->x, ev->y, ev->width, ev->height);
    if (xsurface->override_redirect && planet->mapped) {
      wlr_scene_node_set_position(&planet->scene_tree->node, ev->x, ev->y);
    } else if (planet->is_floating && planet->mapped && ev->width > 0 && ev->height > 0) {
      planet->float_box.x = ev->x;
      planet->float_box.y = ev->y;
      planet->float_box.width = ev->width;
      planet->float_box.height = ev->height;
      arrange_tiled_planets(planet->server);
    }
  } else if (planet->has_tile_rect) {
    wlr_xwayland_surface_configure(xsurface,
                                   (int16_t)planet->tile_x, (int16_t)planet->tile_y,
                                   (uint16_t)planet->tile_w, (uint16_t)planet->tile_h);
  }
}

static void xwayland_surface_request_fullscreen(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, request_fullscreen);
  struct wlr_xwayland_surface *xsurface = planet->xwayland_surface;
  if (!xsurface) return;
  wlr_xwayland_surface_set_fullscreen(xsurface, xsurface->fullscreen);
  if (!planet->is_override_redirect && planet->mapped) {
    planet->server->monocle_fullscreen = xsurface->fullscreen;
    arrange_tiled_planets(planet->server);
  }
}

static void xwayland_surface_request_activate(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, request_activate);
  if (planet->mapped && !planet->is_override_redirect &&
      planet->workspace_idx == planet->server->active_workspace_idx) {
    focus_planet(planet->server, planet);
  }
}

static void xwayland_surface_set_title(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, set_title);
  refresh_planet_title(planet);
}

static void xwayland_surface_set_class(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, set_class);
  refresh_planet_title(planet);
}

static void xwayland_surface_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_planet *planet = wl_container_of(listener, planet, destroy);
  if (planet->server->grabbed_planet == planet) {
    planet->server->drag_mode = MODERNWM_DRAG_NONE;
    planet->server->grabbed_planet = NULL;
  }
  if (planet->server->hovered_planet == planet) {
    planet->server->hovered_planet = NULL;
  }
  bool was_focused = (planet->server->focused_planet == planet);
  if (was_focused) {
    planet->server->focused_planet = NULL;
  }
  if (planet->tx_waiting_ack) {
    planet->tx_waiting_ack = false;
    planet->tx_has_pending = false;
    planet->tx_frame_done_sent = false;
    maybe_finish_layout_transaction(planet->server);
  }
  if (planet->xsurface_listeners_attached) {
    wl_list_remove(&planet->map.link);
    wl_list_remove(&planet->unmap.link);
    wl_list_remove(&planet->commit.link);
    planet->xsurface_listeners_attached = false;
  }
  if (planet->xsurface_tree_listener_attached) {
    wl_list_remove(&planet->xsurface_tree_destroy.link);
    planet->xsurface_tree_listener_attached = false;
  }
  planet->xsurface_scene_tree = NULL;
  wl_list_remove(&planet->associate.link);
  wl_list_remove(&planet->dissociate.link);
  wl_list_remove(&planet->request_configure.link);
  wl_list_remove(&planet->request_fullscreen.link);
  wl_list_remove(&planet->request_activate.link);
  wl_list_remove(&planet->set_title.link);
  wl_list_remove(&planet->set_class.link);
  wl_list_remove(&planet->destroy.link);
  wl_list_remove(&planet->link);
  if (was_focused) {
    planet_focus_fallback(planet->server, planet);
  } else {
    arrange_tiled_planets(planet->server);
  }
  if (planet->scene_tree) {
    wlr_scene_node_destroy(&planet->scene_tree->node);
    planet->scene_tree = NULL;
  }
  free(planet);
}

void server_new_xwayland_surface(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_xwayland_surface);
  struct wlr_xwayland_surface *xsurface = data;

  struct modernwm_planet *planet = calloc(1, sizeof(*planet));
  if (!planet) return;
  planet->server = server;
  planet->is_xwayland = true;
  planet->is_override_redirect = xsurface->override_redirect;
  planet->xwayland_surface = xsurface;
  planet->pid = xsurface->pid;
  planet->scene_tree = wlr_scene_tree_create(server->windows_tree);
  if (!planet->scene_tree) {
    wlr_log(WLR_ERROR, "failed to create scene tree for XWayland surface; aborting surface setup");
    free(planet);
    return;
  }
  planet->scene_tree->node.data = planet;
  wlr_scene_node_set_enabled(&planet->scene_tree->node, false);

  wl_list_init(&planet->map.link);
  wl_list_init(&planet->unmap.link);
  wl_list_init(&planet->commit.link);
  wl_list_init(&planet->xsurface_tree_destroy.link);

  assign_new_planet_workspace(server, planet);
  detect_planet_sandbox_context(server, planet, NULL);
  refresh_planet_title(planet);

  planet->associate.notify = xwayland_surface_associate;
  wl_signal_add(&xsurface->events.associate, &planet->associate);
  planet->dissociate.notify = xwayland_surface_dissociate;
  wl_signal_add(&xsurface->events.dissociate, &planet->dissociate);
  planet->request_configure.notify = xwayland_surface_request_configure;
  wl_signal_add(&xsurface->events.request_configure, &planet->request_configure);
  planet->request_fullscreen.notify = xwayland_surface_request_fullscreen;
  wl_signal_add(&xsurface->events.request_fullscreen, &planet->request_fullscreen);
  planet->request_activate.notify = xwayland_surface_request_activate;
  wl_signal_add(&xsurface->events.request_activate, &planet->request_activate);
  planet->set_title.notify = xwayland_surface_set_title;
  wl_signal_add(&xsurface->events.set_title, &planet->set_title);
  planet->set_class.notify = xwayland_surface_set_class;
  wl_signal_add(&xsurface->events.set_class, &planet->set_class);
  planet->destroy.notify = xwayland_surface_destroy;
  wl_signal_add(&xsurface->events.destroy, &planet->destroy);

  wl_list_insert(server->planets.prev, &planet->link);

  if (xsurface->surface) {
    xwayland_surface_associate(&planet->associate, NULL);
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
    if (server->focused_planet) {
      focus_planet(server, server->focused_planet);
    } else {
      wlr_seat_keyboard_notify_clear_focus(server->seat);
    }
    return;
  }
  struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
  if (kb) {
    wlr_seat_keyboard_notify_enter(server->seat, ls->layer_surface->surface,
                                   kb->keycodes, kb->num_keycodes, &kb->modifiers);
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

    struct wlr_box usable_area = full_area;
    arrange_layer_pass(server, out->wlr_output, &full_area, &usable_area, true);
    arrange_layer_pass(server, out->wlr_output, &full_area, &usable_area, false);
    out->usable_area = usable_area;
    if (out == prim) {
      server->usable_area = usable_area;
    }
  }

  if (!any_enabled) {
    server->usable_area = (struct wlr_box){.x = 0, .y = 0, .width = 1600, .height = 960};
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
  arrange_layers(ls->server);
  arrange_tiled_planets(ls->server);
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
  arrange_layers(ls->server);
  arrange_tiled_planets(ls->server);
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
      arrange_tiled_planets(ls->server);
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
  arrange_layers(server);
  arrange_tiled_planets(server);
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

  struct modernwm_layer_surface *ls = calloc(1, sizeof(*ls));
  if (!ls) {
    wlr_layer_surface_v1_destroy(layer_surface);
    return;
  }
  ls->server = server;
  ls->layer_surface = layer_surface;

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

