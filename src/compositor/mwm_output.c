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

/* ---------------- Output Handling ---------------- */

static void apply_output_config_to_output(struct modernwm_server *server,
                                          struct modernwm_output *out) {
  if (!server || !out || !out->wlr_output) return;
  struct wlr_output *wlr_output = out->wlr_output;
  const struct modernwm_output_config *cfg =
      find_output_config(server, wlr_output->name);

  bool want_enabled = (cfg && cfg->has_enabled) ? cfg->enabled : true;
  struct wlr_output_state state;
  wlr_output_state_init(&state);
  wlr_output_state_set_enabled(&state, want_enabled);

  if (want_enabled) {
    if (cfg && cfg->has_mode) {
      struct wlr_output_mode *mode =
          find_matching_mode(wlr_output, cfg->width, cfg->height, cfg->refresh_mhz);
      if (mode) {
        wlr_output_state_set_mode(&state, mode);
      } else {
        wlr_output_state_set_custom_mode(&state, cfg->width, cfg->height,
                                         cfg->refresh_mhz);
        if (!wlr_output_test_state(wlr_output, &state)) {
          struct wlr_output_mode *pref = wlr_output_preferred_mode(wlr_output);
          if (pref) {
            wlr_output_state_set_mode(&state, pref);
          }
        }
      }
    } else if (!wlr_output->current_mode && wlr_output->width <= 0) {
      struct wlr_output_mode *pref = wlr_output_preferred_mode(wlr_output);
      if (pref) {
        wlr_output_state_set_mode(&state, pref);
      } else if (wlr_output_is_wl(wlr_output)) {
        wlr_output_state_set_custom_mode(&state, 1600, 960, 0);
      }
    }

    if (cfg && cfg->has_scale) {
      wlr_output_state_set_scale(&state, cfg->scale);
    }
    if (cfg && cfg->has_transform) {
      wlr_output_state_set_transform(&state, cfg->transform);
    }
    if (cfg && cfg->has_vrr) {
      wlr_output_state_set_adaptive_sync_enabled(&state, cfg->vrr);
    }
  }

  if (!wlr_output_commit_state(wlr_output, &state)) {
    wlr_output_state_finish(&state);
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, want_enabled);
    if (want_enabled) {
      struct wlr_output_mode *pref = wlr_output_preferred_mode(wlr_output);
      if (pref) {
        wlr_output_state_set_mode(&state, pref);
      } else if (wlr_output_is_wl(wlr_output)) {
        wlr_output_state_set_custom_mode(&state, 1600, 960, 0);
      }
      if (cfg && cfg->has_scale) {
        wlr_output_state_set_scale(&state, cfg->scale);
      }
      if (cfg && cfg->has_transform) {
        wlr_output_state_set_transform(&state, cfg->transform);
      }
      if (cfg && cfg->has_vrr) {
        wlr_output_state_set_adaptive_sync_enabled(&state, cfg->vrr);
      }
    }
    if (!wlr_output_commit_state(wlr_output, &state)) {
      wlr_log(WLR_ERROR, "output %s: fallback commit_state failed",
              wlr_output->name ? wlr_output->name : "?");
    }
  }
  wlr_output_state_finish(&state);

  if (server->output_layout) {
    bool was_in_layout =
        (wlr_output_layout_get(server->output_layout, wlr_output) != NULL);
    if (!want_enabled) {
      if (was_in_layout) {
        wlr_output_layout_remove(server->output_layout, wlr_output);
      }
    } else {
      struct wlr_output_layout_output *l_output = NULL;
      if (cfg && cfg->has_pos) {
        l_output = wlr_output_layout_add(server->output_layout, wlr_output,
                                         cfg->x, cfg->y);
      } else if (!was_in_layout) {
        l_output = wlr_output_layout_add_auto(server->output_layout, wlr_output);
      }
      if (!was_in_layout && l_output && out->scene_output && server->scene_layout) {
        wlr_scene_output_layout_add_output(server->scene_layout, l_output,
                                           out->scene_output);
      }
    }
  }
}

void apply_output_configs(struct modernwm_server *server) {
  if (!server) return;
  struct modernwm_output *out;
  wl_list_for_each(out, &server->outputs, link) {
    apply_output_config_to_output(server, out);
  }
}

#ifdef MODERNWM_HAS_GAMMA_CONTROL
static bool is_output_icc_active(struct modernwm_server *server,
                                  struct wlr_output *wlr_output) {
  if (!server) return false;
  if (server->icc_profile_path[0]) return true;
  if (wlr_output && wlr_output->name) {
    for (int i = 0; i < server->output_config_count; i++) {
      if (strcmp(server->output_configs[i].name, wlr_output->name) == 0 &&
          server->output_configs[i].icc_profile[0]) {
        return true;
      }
    }
  }
  return false;
}

void server_set_gamma(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, set_gamma);
  const struct wlr_gamma_control_manager_v1_set_gamma_event *event = data;
  if (!server || !event || !event->output) return;
  struct modernwm_output *out;
  wl_list_for_each(out, &server->outputs, link) {
    if (out->wlr_output == event->output) {
      out->gamma_lut_changed = true;
      break;
    }
  }
  wlr_output_schedule_frame(event->output);
}
#endif

static bool modernwm_should_tear_output(struct modernwm_server *server) {
#ifdef MODERNWM_HAS_TEARING_CONTROL
  if (!server || !server->tearing_control_mgr) return false;
  if (!server->monocle_fullscreen || server->layout_tx_active ||
      server->sys_menu_open || server->launcher_open || server->session_locked) {
    return false;
  }
  if (!server->focused_window || !server->focused_window->mapped) return false;
  struct wlr_surface *surf = window_surface(server->focused_window);
  if (!surf) return false;
  return wlr_tearing_control_manager_v1_surface_hint_from_surface(
             server->tearing_control_mgr, surf) == 1;
#else
  (void)server;
  return false;
#endif
}

void output_frame(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_output *output = wl_container_of(listener, output, frame);
  if (!output->scene_output || !output->wlr_output || !output->wlr_output->enabled) {
    return;
  }
  if (output->server && output->server->layout_tx_active) {
    /* Hold the previous coherent frame on scanout while a layout transaction waits for
     * resizing clients to commit new buffers; still send frame_done so clients redraw. */
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_scene_output_send_frame_done(output->scene_output, &now);
    return;
  }
  if (output->server) {
    update_desktop_scene(output->server);
  }
  struct wlr_gamma_control_v1 *gamma = NULL;
#ifdef MODERNWM_HAS_GAMMA_CONTROL
  if (output->gamma_lut_changed && output->server && output->server->gamma_control_mgr) {
    output->gamma_lut_changed = false;
    gamma = wlr_gamma_control_manager_v1_get_control(output->server->gamma_control_mgr,
                                                     output->wlr_output);
    if (gamma && is_output_icc_active(output->server, output->wlr_output)) {
      wlr_log(WLR_INFO,
              "lcms2 ICC profile active on '%s': wlr-gamma-control-v1 is mutually exclusive "
              "with ICC color transforms (disable icc_profile to use gammastep/wlsunset)",
              output->wlr_output->name ? output->wlr_output->name : "output");
      wlr_gamma_control_v1_send_failed_and_destroy(gamma);
      gamma = NULL;
    }
  }
#endif
  bool want_tear = modernwm_should_tear_output(output->server);
  if (gamma || want_tear) {
    struct wlr_output_state pending;
    wlr_output_state_init(&pending);
    if (wlr_scene_output_build_state(output->scene_output, &pending, NULL)) {
      bool gamma_ok = true;
#ifdef MODERNWM_HAS_GAMMA_CONTROL
      if (gamma && !wlr_gamma_control_v1_apply(gamma, &pending)) {
        wlr_gamma_control_v1_send_failed_and_destroy(gamma);
        gamma_ok = false;
      }
#endif
      if (want_tear) {
        pending.tearing_page_flip = true;
      }
      if (!wlr_output_commit_state(output->wlr_output, &pending)) {
        if (want_tear) {
          pending.tearing_page_flip = false;
          if (!wlr_output_commit_state(output->wlr_output, &pending)) {
#ifdef MODERNWM_HAS_GAMMA_CONTROL
            if (gamma && gamma_ok) wlr_gamma_control_v1_send_failed_and_destroy(gamma);
#endif
          }
        } else {
#ifdef MODERNWM_HAS_GAMMA_CONTROL
          if (gamma && gamma_ok) wlr_gamma_control_v1_send_failed_and_destroy(gamma);
#endif
        }
      }
      wlr_output_state_finish(&pending);
      struct timespec now;
      clock_gettime(CLOCK_MONOTONIC, &now);
      wlr_scene_output_send_frame_done(output->scene_output, &now);
      return;
    }
    wlr_output_state_finish(&pending);
  }
  wlr_scene_output_commit(output->scene_output, NULL);
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  wlr_scene_output_send_frame_done(output->scene_output, &now);
}

static void output_commit(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_output *output = wl_container_of(listener, output, commit);
  struct modernwm_server *server = output->server;
  if (!server || !output->wlr_output) return;

  float new_scale = (output->wlr_output->scale > 0.0f) ? output->wlr_output->scale : 1.0f;
  struct wlr_box cur_box = {0};
  if (output->wlr_output->enabled && server->output_layout) {
    wlr_output_layout_get_box(server->output_layout, output->wlr_output, &cur_box);
  }

  bool changed = (fabsf(new_scale - output->scale) > 0.001f) ||
                 (cur_box.x != output->geometry.x) ||
                 (cur_box.y != output->geometry.y) ||
                 (cur_box.width != output->geometry.width) ||
                 (cur_box.height != output->geometry.height);
  if (!changed) return;

  sync_all_outputs_geometry(server);
  arrange_layers(server);
  arrange_tiled_windows(server);
  wake_compositor_loop(server);
}

static void output_request_state(struct wl_listener *listener, void *data) {
  struct modernwm_output *output = wl_container_of(listener, output, request_state);
  const struct wlr_output_event_request_state *event = data;
  if (!wlr_output_commit_state(output->wlr_output, event->state)) {
    wlr_log(WLR_ERROR, "output %s: commit_state failed for requested state",
            output->wlr_output->name ? output->wlr_output->name : "?");
  }
  if (output->server) {
    sync_all_outputs_geometry(output->server);
    arrange_layers(output->server);
    arrange_tiled_windows(output->server);
    wake_compositor_loop(output->server);
  }
}

void server_output_layout_change(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_server *server =
      wl_container_of(listener, server, output_layout_change);
  sync_all_outputs_geometry(server);
  arrange_layers(server);
  arrange_tiled_windows(server);
  if (server->cursor && server->cursor_mgr) {
    wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
  }
  wake_compositor_loop(server);
}

static void output_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_output *output = wl_container_of(listener, output, destroy);
  struct modernwm_server *server = output->server;
  wl_list_remove(&output->frame.link);
  wl_list_remove(&output->request_state.link);
  wl_list_remove(&output->commit.link);
  wl_list_remove(&output->destroy.link);
  wl_list_remove(&output->link);
  if (server && server->output_layout && output->wlr_output) {
    wlr_output_layout_remove(server->output_layout, output->wlr_output);
  }
  free(output);
  if (server && !wl_list_empty(&server->outputs)) {
    sync_all_outputs_geometry(server);
    arrange_layers(server);
    arrange_tiled_windows(server);
    wake_compositor_loop(server);
  } else if (server && !server->session && wl_list_empty(&server->outputs)) {
    wl_display_terminate(server->wl_display);
  }
}

void server_new_output(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_output);
  struct wlr_output *wlr_output = data;

#ifdef MODERNWM_HAS_DRM_LEASE
  if (server->drm_lease_mgr
#ifdef MODERNWM_HAS_DRM_BACKEND
      && wlr_output_is_drm(wlr_output)
#endif
  ) {
    wlr_drm_lease_v1_manager_offer_output(server->drm_lease_mgr, wlr_output);
  }
#endif
  if (wlr_output->non_desktop) {
    wlr_log(WLR_INFO, "Non-desktop output '%s' reserved for DRM leasing (VR HMD)",
            wlr_output->name ? wlr_output->name : "unknown");
    return;
  }

  if (!wlr_output_init_render(wlr_output, server->allocator, server->renderer)) {
    wlr_log(WLR_ERROR, "output %s: wlr_output_init_render failed",
            wlr_output->name ? wlr_output->name : "?");
    return;
  }

  struct modernwm_output *output = calloc(1, sizeof(*output));
  if (!output) return;
  output->wlr_output = wlr_output;
  output->server = server;

  output->frame.notify = output_frame;
  wl_signal_add(&wlr_output->events.frame, &output->frame);
  output->request_state.notify = output_request_state;
  wl_signal_add(&wlr_output->events.request_state, &output->request_state);
  output->commit.notify = output_commit;
  wl_signal_add(&wlr_output->events.commit, &output->commit);
  output->destroy.notify = output_destroy;
  wl_signal_add(&wlr_output->events.destroy, &output->destroy);

  wl_list_insert(&server->outputs, &output->link);

  output->scene_output = wlr_scene_output_create(server->scene, wlr_output);
  if (!output->scene_output) {
    wlr_log(WLR_ERROR, "output %s: wlr_scene_output_create failed",
            wlr_output->name ? wlr_output->name : "?");
  }
  apply_output_config_to_output(server, output);
  sync_all_outputs_geometry(server);
  arrange_layers(server);
  arrange_tiled_windows(server);
  wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
  if (wlr_output->enabled) {
    wlr_output_schedule_frame(wlr_output);
  }
}

void sync_output_manager_config(struct modernwm_server *server) {
  if (!server || !server->output_manager || server->updating_output_mgr) return;
  struct wlr_output_configuration_v1 *config = wlr_output_configuration_v1_create();
  if (!config) return;
  struct modernwm_output *out;
  wl_list_for_each(out, &server->outputs, link) {
    if (!out->wlr_output) continue;
    struct wlr_output_configuration_head_v1 *head =
        wlr_output_configuration_head_v1_create(config, out->wlr_output);
    if (!head) {
      wlr_output_configuration_v1_destroy(config);
      return;
    }
    struct wlr_box box = {0};
    if (server->output_layout && out->wlr_output->enabled) {
      wlr_output_layout_get_box(server->output_layout, out->wlr_output, &box);
    }
    head->state.enabled = out->wlr_output->enabled;
    head->state.mode = out->wlr_output->current_mode;
    head->state.x = box.x;
    head->state.y = box.y;
    head->state.scale = (out->wlr_output->scale > 0.0f) ? out->wlr_output->scale : 1.0f;
    head->state.transform = out->wlr_output->transform;
    head->state.adaptive_sync_enabled =
        (out->wlr_output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED);
  }
  wlr_output_manager_v1_set_configuration(server->output_manager, config);
}

static void build_head_output_state(const struct wlr_output_configuration_head_v1 *head,
                                    struct wlr_output_state *st) {
  wlr_output_state_init(st);
  wlr_output_state_set_enabled(st, head->state.enabled);
  if (head->state.enabled) {
    if (head->state.mode) {
      wlr_output_state_set_mode(st, head->state.mode);
    } else if (head->state.custom_mode.width > 0 && head->state.custom_mode.height > 0) {
      wlr_output_state_set_custom_mode(st, head->state.custom_mode.width,
                                       head->state.custom_mode.height,
                                       head->state.custom_mode.refresh);
    }
    if (head->state.scale > 0.0f) {
      wlr_output_state_set_scale(st, head->state.scale);
    }
    wlr_output_state_set_transform(st, head->state.transform);
    wlr_output_state_set_adaptive_sync_enabled(st, head->state.adaptive_sync_enabled);
  }
}

struct output_rollback_snap {
  struct wlr_output *output;
  bool was_enabled;
  struct wlr_output_mode *prev_mode;
  int prev_w;
  int prev_h;
  int prev_refresh;
  float prev_scale;
  enum wl_output_transform prev_transform;
  bool prev_vrr;
  bool had_box;
  int prev_x;
  int prev_y;
};

static void restore_output_layout_entry(struct modernwm_server *server,
                                        struct wlr_output *wlr_output,
                                        bool enabled, bool had_box, int x, int y) {
  if (!server || !server->output_layout || !wlr_output) return;
  if (!enabled) {
    wlr_output_layout_remove(server->output_layout, wlr_output);
    return;
  }
  struct wlr_output_layout_output *lo = had_box
      ? wlr_output_layout_add(server->output_layout, wlr_output, x, y)
      : wlr_output_layout_add_auto(server->output_layout, wlr_output);
  struct modernwm_output *out;
  wl_list_for_each(out, &server->outputs, link) {
    if (out->wlr_output == wlr_output && lo && out->scene_output && server->scene_layout) {
      wlr_scene_output_layout_add_output(server->scene_layout, lo, out->scene_output);
      break;
    }
  }
}

static void handle_output_manager_cfg(struct modernwm_server *server,
                                      struct wlr_output_configuration_v1 *config,
                                      bool apply) {
  if (!server || !config) return;
  bool ok = true;

  /* Phase 1: Pure test pre-pass across ALL heads before mutating any output */
  struct wlr_output_configuration_head_v1 *head;
  wl_list_for_each(head, &config->heads, link) {
    struct wlr_output *wlr_output = head->state.output;
    if (!wlr_output) continue;
    struct wlr_output_state st;
    build_head_output_state(head, &st);
    bool head_ok = wlr_output_test_state(wlr_output, &st);
    wlr_output_state_finish(&st);
    if (!head_ok) {
      ok = false;
      break;
    }
  }

  if (!ok || !apply) {
    if (ok) {
      wlr_output_configuration_v1_send_succeeded(config);
    } else {
      wlr_output_configuration_v1_send_failed(config);
    }
    wlr_output_configuration_v1_destroy(config);
    return;
  }

  /* Phase 2: Snapshot current states and commit with rollback on partial failure */
  server->updating_output_mgr = true;
  int head_total = wl_list_length(&config->heads);
  struct output_rollback_snap *snaps =
      calloc((size_t)(head_total > 0 ? head_total : 1), sizeof(*snaps));
  if (!snaps) {
    wlr_output_configuration_v1_send_failed(config);
    wlr_output_configuration_v1_destroy(config);
    server->updating_output_mgr = false;
    return;
  }
  int snap_count = 0;

  wl_list_for_each(head, &config->heads, link) {
    struct wlr_output *wlr_output = head->state.output;
    if (!wlr_output) continue;
    if (snap_count < head_total) {
      struct output_rollback_snap *s = &snaps[snap_count];
      memset(s, 0, sizeof(*s));
      s->output = wlr_output;
      s->was_enabled = wlr_output->enabled;
      s->prev_mode = wlr_output->current_mode;
      s->prev_w = wlr_output->width;
      s->prev_h = wlr_output->height;
      s->prev_refresh = wlr_output->refresh;
      s->prev_scale = (wlr_output->scale > 0.0f) ? wlr_output->scale : 1.0f;
      s->prev_transform = wlr_output->transform;
      s->prev_vrr = (wlr_output->adaptive_sync_status == WLR_OUTPUT_ADAPTIVE_SYNC_ENABLED);
      if (server->output_layout &&
          wlr_output_layout_get(server->output_layout, wlr_output) != NULL) {
        struct wlr_box prev_box = {0};
        wlr_output_layout_get_box(server->output_layout, wlr_output, &prev_box);
        s->had_box = true;
        s->prev_x = prev_box.x;
        s->prev_y = prev_box.y;
      }
    }

    struct wlr_output_state st;
    build_head_output_state(head, &st);
    bool head_ok = wlr_output_commit_state(wlr_output, &st);
    wlr_output_state_finish(&st);
    if (!head_ok) {
      ok = false;
      break;
    }
    if (snap_count < head_total) snap_count++;
    restore_output_layout_entry(server, wlr_output, head->state.enabled,
                                true, head->state.x, head->state.y);
  }

  if (!ok) {
    for (int i = snap_count - 1; i >= 0; i--) {
      struct output_rollback_snap *s = &snaps[i];
      struct wlr_output_state rb;
      wlr_output_state_init(&rb);
      wlr_output_state_set_enabled(&rb, s->was_enabled);
      if (s->was_enabled) {
        if (s->prev_mode) {
          wlr_output_state_set_mode(&rb, s->prev_mode);
        } else if (s->prev_w > 0 && s->prev_h > 0) {
          wlr_output_state_set_custom_mode(&rb, s->prev_w, s->prev_h, s->prev_refresh);
        }
        if (s->prev_scale > 0.0f) wlr_output_state_set_scale(&rb, s->prev_scale);
        wlr_output_state_set_transform(&rb, s->prev_transform);
        wlr_output_state_set_adaptive_sync_enabled(&rb, s->prev_vrr);
      }
      if (!wlr_output_commit_state(s->output, &rb)) {
        wlr_log(WLR_ERROR, "output %s: rollback commit_state failed",
                s->output->name ? s->output->name : "?");
      }
      wlr_output_state_finish(&rb);
      restore_output_layout_entry(server, s->output, s->was_enabled,
                                  s->had_box, s->prev_x, s->prev_y);
    }
    wlr_output_configuration_v1_send_failed(config);
  } else {
    wlr_output_configuration_v1_send_succeeded(config);
  }
  free(snaps);
  wlr_output_configuration_v1_destroy(config);

  server->updating_output_mgr = false;
  sync_all_outputs_geometry(server);
  arrange_layers(server);
  arrange_tiled_windows(server);
  wake_compositor_loop(server);
}

void output_manager_apply(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, output_mgr_apply);
  handle_output_manager_cfg(server, data, true);
}

void output_manager_test(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, output_mgr_test);
  handle_output_manager_cfg(server, data, false);
}

static void focus_lock_surface(struct modernwm_server *server,
                               struct modernwm_lock_surface *ls) {
  if (!server || !ls || !ls->lock_surface || !ls->lock_surface->surface) return;
  server->focused_lock_surface = ls;
  struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
  if (kb) {
    wlr_seat_keyboard_notify_enter(server->seat, ls->lock_surface->surface,
                                   kb->keycodes, kb->num_keycodes, &kb->modifiers);
  } else {
    wlr_seat_keyboard_notify_enter(server->seat, ls->lock_surface->surface, NULL, 0, NULL);
  }
}

static void lock_surface_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_lock_surface *ls = wl_container_of(listener, ls, destroy);
  struct modernwm_server *server = ls->server;
  wl_list_remove(&ls->destroy.link);
  wl_list_remove(&ls->link);
  if (ls->scene_tree) {
    wlr_scene_node_destroy(&ls->scene_tree->node);
    ls->scene_tree = NULL;
  }
  if (server && server->focused_lock_surface == ls) {
    server->focused_lock_surface = NULL;
    if (!wl_list_empty(&server->lock_surfaces)) {
      struct modernwm_lock_surface *next =
          wl_container_of(server->lock_surfaces.next, next, link);
      focus_lock_surface(server, next);
    }
  }
  free(ls);
}

static void session_lock_new_surface(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, lock_new_surface);
  struct wlr_session_lock_surface_v1 *lock_surface = data;
  if (!server || !lock_surface || !server->lock_tree) return;

  struct modernwm_lock_surface *ls = calloc(1, sizeof(*ls));
  if (!ls) return;
  ls->server = server;
  ls->lock_surface = lock_surface;
  ls->scene_tree =
      wlr_scene_subsurface_tree_create(server->lock_tree, lock_surface->surface);
  if (!ls->scene_tree) {
    wlr_log(WLR_ERROR, "lock surface: wlr_scene_subsurface_tree_create failed");
  }

  struct wlr_box box = server->layout_box;
  if (lock_surface->output && server->output_layout) {
    struct wlr_box ob = {0};
    wlr_output_layout_get_box(server->output_layout, lock_surface->output, &ob);
    if (ob.width > 0 && ob.height > 0) box = ob;
  }
  if (ls->scene_tree) {
    wlr_scene_node_set_position(&ls->scene_tree->node, box.x, box.y);
    wlr_scene_node_raise_to_top(&ls->scene_tree->node);
  }
  wlr_scene_node_raise_to_top(&server->lock_tree->node);
  wlr_session_lock_surface_v1_configure(lock_surface,
                                        (uint32_t)(box.width > 0 ? box.width : 1600),
                                        (uint32_t)(box.height > 0 ? box.height : 960));

  ls->destroy.notify = lock_surface_destroy;
  wl_signal_add(&lock_surface->events.destroy, &ls->destroy);
  wl_list_insert(&server->lock_surfaces, &ls->link);

  if (!server->focused_lock_surface) {
    focus_lock_surface(server, ls);
  }
  wake_compositor_loop(server);
}

static void session_lock_unlock(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_server *server = wl_container_of(listener, server, lock_unlock);
  if (!server) return;
  server->lock_unlocked = true;
  server->session_locked = false;
  server->idle_lock_triggered = false;
  server->last_lock_spawn_ms = 0;
  server->last_activity_ms = get_monotonic_ms();
  server->focused_lock_surface = NULL;
  if (server->lock_tree) {
    wlr_scene_node_set_enabled(&server->lock_tree->node, false);
  }
  if (server->focused_window) {
    focus_window(server, server->focused_window);
  }
  wake_compositor_loop(server);
}

static void session_lock_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_server *server = wl_container_of(listener, server, lock_destroy);
  if (!server) return;
  wl_list_remove(&server->lock_new_surface.link);
  wl_list_remove(&server->lock_unlock.link);
  wl_list_remove(&server->lock_destroy.link);
  server->active_session_lock = NULL;
  server->focused_lock_surface = NULL;
  if (!server->lock_unlocked) {
    wlr_log(WLR_ERROR, "Session lock client exited without unlocking; keeping screen locked");
  }
}

void server_new_session_lock(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_session_lock);
  struct wlr_session_lock_v1 *lock = data;
  if (!server || !lock) return;
  /* Only trusted clients may take the session lock (the global filter in
   * modernwm_global_filter already hides ext_session_lock_manager_v1 from
   * sandboxed/foreign-userns clients; refuse here as a second barrier so
   * an untrusted client can never present a fake lock surface). Same-user
   * lockers such as mlock are not sandboxed and are unaffected. */
  struct wl_client *client = lock->resource ? wl_resource_get_client(lock->resource) : NULL;
  if (client && mwm_client_is_sandboxed(server, client, NULL)) {
    wlr_log(WLR_ERROR, "Refusing session lock from sandboxed/untrusted client");
    wlr_session_lock_v1_destroy(lock);
    return;
  }
  if (server->active_session_lock) {
    wlr_session_lock_v1_destroy(lock);
    return;
  }
  close_overlays(server);
  server->drag_mode = MODERNWM_DRAG_NONE;
  server->grabbed_window = NULL;
  server->hovered_window = NULL;
  server->active_session_lock = lock;
  server->session_locked = true;
  server->lock_unlocked = false;
  server->focused_lock_surface = NULL;
  if (server->lock_bg_rect && server->layout_box.width > 0 && server->layout_box.height > 0) {
    wlr_scene_node_set_position(&server->lock_bg_rect->node,
                                server->layout_box.x, server->layout_box.y);
    wlr_scene_rect_set_size(server->lock_bg_rect,
                            server->layout_box.width, server->layout_box.height);
  }
  if (server->lock_tree) {
    wlr_scene_node_set_enabled(&server->lock_tree->node, true);
    wlr_scene_node_raise_to_top(&server->lock_tree->node);
  }
  wlr_seat_keyboard_clear_focus(server->seat);
  wlr_seat_pointer_clear_focus(server->seat);

  server->lock_new_surface.notify = session_lock_new_surface;
  wl_signal_add(&lock->events.new_surface, &server->lock_new_surface);
  server->lock_unlock.notify = session_lock_unlock;
  wl_signal_add(&lock->events.unlock, &server->lock_unlock);
  server->lock_destroy.notify = session_lock_destroy;
  wl_signal_add(&lock->events.destroy, &server->lock_destroy);

  wlr_log(WLR_INFO, "Session locked (ext-session-lock-v1)");
  wlr_session_lock_v1_send_locked(lock);
  wake_compositor_loop(server);
}

