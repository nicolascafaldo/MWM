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

/* ---------------- Keyboard & Keybindings ---------------- */

void cycle_tiling_layout(struct modernwm_server *server) {
  if (!server->autotile_enabled) {
    server->autotile_enabled = true;
    server->tiling_layout = MODERNWM_LAYOUT_DWINDLE;
  } else {
    switch (server->tiling_layout) {
      case MODERNWM_LAYOUT_DWINDLE:
        server->tiling_layout = MODERNWM_LAYOUT_FIBONACCI;
        break;
      case MODERNWM_LAYOUT_FIBONACCI:
        server->tiling_layout = MODERNWM_LAYOUT_MASTER;
        break;
      case MODERNWM_LAYOUT_MASTER:
        server->tiling_layout = MODERNWM_LAYOUT_CENTERED_MASTER;
        break;
      case MODERNWM_LAYOUT_CENTERED_MASTER:
        server->tiling_layout = MODERNWM_LAYOUT_COLUMNS;
        break;
      case MODERNWM_LAYOUT_COLUMNS:
        server->tiling_layout = MODERNWM_LAYOUT_MONOCLE;
        break;
      case MODERNWM_LAYOUT_MONOCLE:
        server->tiling_layout = MODERNWM_LAYOUT_FLOAT;
        break;
      case MODERNWM_LAYOUT_FLOAT:
      default:
        server->tiling_layout = MODERNWM_LAYOUT_DWINDLE;
        break;
    }
  }
  server->monocle_fullscreen = false;
  arrange_tiled_planets(server);
  wake_compositor_loop(server);
}

/* Hardened force-kill. Never kill our own PID; verify process ownership;
 * never trust client-controlled _NET_WM_PID for XWayland SIGKILL. */
static void planet_force_kill(struct modernwm_planet *target) {
  if (!target) return;
#ifdef MODERNWM_HAS_XWAYLAND
  if (target->is_xwayland) {
    /* XWayland pid comes from client-controlled _NET_WM_PID; don't SIGKILL it. */
    if (target->xwayland_surface) {
      wlr_xwayland_surface_close(target->xwayland_surface);
    }
    planet_send_close(target);
    return;
  }
#endif
  pid_t pid = 0;
  uid_t uid = (uid_t)-1;
  bool have_cred = false;
  struct wl_client *client = NULL;
  if (target->xdg_toplevel && target->xdg_toplevel->base &&
      target->xdg_toplevel->base->resource) {
    client = wl_resource_get_client(target->xdg_toplevel->base->resource);
  }
  if (client) {
    wl_client_get_credentials(client, &pid, &uid, NULL);
    have_cred = true;
  } else {
    pid = target->pid;
  }

  bool safe = false;
  if (pid > 1 && pid != getpid() &&
      (!have_cred || uid == geteuid())) {
    char procpath[64];
    struct stat st;
    int n = snprintf(procpath, sizeof(procpath), "/proc/%ld", (long)pid);
    if (n > 0 && (size_t)n < sizeof(procpath) &&
        stat(procpath, &st) == 0 && st.st_uid == geteuid()) {
      safe = true;
    }
  }

  if (safe && kill(pid, SIGKILL) == 0) return;
  planet_send_close(target);
}

static bool handle_compositor_keybinding(struct modernwm_server *server,
                                         uint32_t modifiers, xkb_keysym_t sym) {
  bool alt = (modifiers & WLR_MODIFIER_ALT) != 0;
  bool shift = (modifiers & WLR_MODIFIER_SHIFT) != 0;
  bool ctrl = (modifiers & WLR_MODIFIER_CTRL) != 0;

  if (ctrl && alt && sym == XKB_KEY_BackSpace) {
    wl_display_terminate(server->wl_display);
    return true;
  }

  /* Screen lock (default Super+L, configurable via [keybinds] lock_screen) and Screenshots */
  if (matches_keybind_spec(modifiers, sym, &server->kb_lock_screen)) {
    lock_session_now(server);
    return true;
  }
  if (sym == XKB_KEY_Print) {
    char mshot_bin[512];
    if (resolve_sibling_or_path_bin("mshot", mshot_bin, sizeof(mshot_bin))) {
      if (alt) {
        char *argv[] = { mshot_bin, "--window", "--copy", NULL };
        spawn_exec_argv(mshot_bin, argv);
      } else if (shift) {
        char *argv[] = { mshot_bin, "--region", "--copy", NULL };
        spawn_exec_argv(mshot_bin, argv);
      } else {
        char *argv[] = { mshot_bin, "--full", "--copy", NULL };
        spawn_exec_argv(mshot_bin, argv);
      }
    }
    return true;
  }

  /* Hardware audio, native backlight & native MPRIS2 media keys */
  if (sym == XKB_KEY_XF86AudioRaiseVolume) {
    adjust_volume_step(server, 5);
    return true;
  }
  if (sym == XKB_KEY_XF86AudioLowerVolume) {
    adjust_volume_step(server, -5);
    return true;
  }
  if (sym == XKB_KEY_XF86AudioMute) {
    toggle_volume_mute(server);
    return true;
  }
  if (sym == XKB_KEY_XF86AudioMicMute) {
    spawn_command("wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle");
    return true;
  }
  if (sym == XKB_KEY_XF86MonBrightnessUp || sym == XKB_KEY_XF86MonBrightnessDown) {
    int delta = (sym == XKB_KEY_XF86MonBrightnessUp) ? 5 : -5;
    MwmBacklightInfo binfo;
    memset(&binfo, 0, sizeof(binfo));
    if (mwm_backlight_adjust(NULL, delta, &binfo) == MWM_OK) {
      long long now_ms = get_monotonic_ms();
      if (now_ms - server->last_bright_notify_ms >= 200LL) {
        server->last_bright_notify_ms = now_ms;
        char msg[64];
        snprintf(msg, sizeof(msg), "Brightness: %d%%", binfo.percent);
        mwm_notify_osd("Display", msg, "brightness", binfo.percent);
      }
    }
    return true;
  }
  if (sym == XKB_KEY_XF86AudioPlay || sym == XKB_KEY_XF86AudioPause) {
    (void)mwm_mpris_send(MWM_MPRIS_PLAY_PAUSE, NULL, 0);
    return true;
  }
  if (sym == XKB_KEY_XF86AudioNext) {
    (void)mwm_mpris_send(MWM_MPRIS_NEXT, NULL, 0);
    return true;
  }
  if (sym == XKB_KEY_XF86AudioPrev) {
    (void)mwm_mpris_send(MWM_MPRIS_PREVIOUS, NULL, 0);
    return true;
  }
  if (sym == XKB_KEY_XF86AudioStop) {
    (void)mwm_mpris_send(MWM_MPRIS_STOP, NULL, 0);
    return true;
  }
  if (sym == XKB_KEY_XF86PowerOff || sym == XKB_KEY_XF86ScreenSaver) {
    lock_session_now(server);
    return true;
  }

  /* Configurable keybinds from [keybinds] */
  if (matches_keybind_spec(modifiers, sym, &server->kb_exit)) {
    wl_display_terminate(server->wl_display);
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_terminal)) {
    spawn_default_terminal_ws(server);
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_browser)) {
    spawn_default_browser_ws(server);
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_file_manager)) {
    spawn_default_file_manager_ws(server);
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_launcher)) {
    open_launcher(server);
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_config_tui)) {
    launch_config_tui();
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_system_menu)) {
    open_system_menu_action(server);
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_reload)) {
    ensure_user_config_and_load(server, true);
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_toggle_sandbox)) {
    int ws = server->active_workspace_idx;
    if (ws >= 0 && ws < server->workspace_count) {
      MwmSandboxMode cur = server->workspaces[ws].sandbox.mode;
      MwmSandboxMode next = (cur == MWM_SANDBOX_OFF) ? MWM_SANDBOX_EPHEMERAL : MWM_SANDBOX_OFF;
      if (mwm_workspace_set_sandbox(server, ws, next, false, true, false, MWM_CLIP_ISOLATED)) {
        char body[96];
        snprintf(body, sizeof(body), "Workspace %d sandbox: %s",
                 ws + 1, mwm_sandbox_mode_str(next));
        mwm_notify_send("Workspace Sandbox", body);
      }
    }
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_cycle_layout)) {
    cycle_tiling_layout(server);
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_toggle_floating)) {
    if (server->focused_planet) {
      server->focused_planet->is_floating = !server->focused_planet->is_floating;
      arrange_tiled_planets(server);
      wake_compositor_loop(server);
    }
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_fullscreen)) {
    server->monocle_fullscreen = !server->monocle_fullscreen;
    arrange_tiled_planets(server);
    wake_compositor_loop(server);
    return true;
  }
  if (matches_keybind_spec(modifiers, sym, &server->kb_kill_active)) {
    struct modernwm_planet *target = server->focused_planet;
    if (!target) {
      struct modernwm_planet *p;
      wl_list_for_each(p, &server->planets, link) {
        if (p->mapped && !p->is_override_redirect &&
            p->workspace_idx == server->active_workspace_idx) {
          target = p;
          break;
        }
      }
    }
    if (target) {
      planet_send_close(target);
    }
    return true;
  }

  for (int i = 0; i < server->custom_bind_count; i++) {
    if (server->custom_binds[i].command[0] != '\0' &&
        matches_keybind_spec(modifiers, sym, &server->custom_binds[i].spec)) {
      spawn_in_active_workspace(server, server->custom_binds[i].command);
      return true;
    }
  }

  /* Universal fallback lock shortcut (works even in nested sessions where host DE grabs Super+L) */
  if (ctrl && alt && !shift && !(modifiers & WLR_MODIFIER_LOGO) &&
      xkb_keysym_to_lower(sym) == XKB_KEY_l) {
    lock_session_now(server);
    return true;
  }

  if (!alt) {
    return false;
  }

  if (shift && sym == XKB_KEY_Escape) {
    wl_display_terminate(server->wl_display);
    return true;
  }
  if (shift && (sym == XKB_KEY_k || sym == XKB_KEY_K || sym == XKB_KEY_q || sym == XKB_KEY_Q)) {
    struct modernwm_planet *target = server->focused_planet;
    if (!target) {
      struct modernwm_planet *p;
      wl_list_for_each(p, &server->planets, link) {
        if (p->mapped && !p->is_override_redirect &&
            p->workspace_idx == server->active_workspace_idx) {
          target = p;
          break;
        }
      }
    }
    if (target) {
      planet_force_kill(target);
    }
    return true;
  }
  if (shift && (sym == XKB_KEY_H || sym == XKB_KEY_h || sym == XKB_KEY_Left)) {
    server->master_ratio = fmax(0.25, server->master_ratio - 0.04);
    arrange_tiled_planets(server);
    return true;
  }
  if (shift && (sym == XKB_KEY_L || sym == XKB_KEY_l || sym == XKB_KEY_Right)) {
    server->master_ratio = fmin(0.80, server->master_ratio + 0.04);
    arrange_tiled_planets(server);
    return true;
  }
  if (sym == XKB_KEY_Left || sym == XKB_KEY_h || sym == XKB_KEY_Up || sym == XKB_KEY_k) {
    cycle_workspace_windows(server, -1);
    return true;
  }
  if (sym == XKB_KEY_Right || sym == XKB_KEY_l || sym == XKB_KEY_Down || sym == XKB_KEY_j) {
    cycle_workspace_windows(server, 1);
    return true;
  }

  /* Alt+Shift+1..9 moves focused window to workspace (including shifted US symbols) */
  if (shift) {
    int move_idx = -1;
    if (sym >= XKB_KEY_1 && sym <= XKB_KEY_9) {
      move_idx = (int)(sym - XKB_KEY_1);
    } else {
      switch (sym) {
        case XKB_KEY_exclam: move_idx = 0; break;
        case XKB_KEY_at: move_idx = 1; break;
        case XKB_KEY_numbersign: move_idx = 2; break;
        case XKB_KEY_dollar: move_idx = 3; break;
        case XKB_KEY_percent: move_idx = 4; break;
        case XKB_KEY_asciicircum: move_idx = 5; break;
        case XKB_KEY_ampersand: move_idx = 6; break;
        case XKB_KEY_asterisk: move_idx = 7; break;
        case XKB_KEY_parenleft: move_idx = 8; break;
        default: break;
      }
    }
    if (move_idx >= 0 && move_idx < server->workspace_count) {
      move_focused_to_workspace(server, move_idx);
      return true;
    }
  }

  if (sym >= XKB_KEY_1 && sym <= XKB_KEY_9) {
    int idx = (int)(sym - XKB_KEY_1);
    if (idx < server->workspace_count) {
      switch_to_workspace(server, idx);
      return true;
    }
  }
  return false;
}

static void keyboard_handle_modifiers(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_keyboard *kb = wl_container_of(listener, kb, modifiers);
  if (kb->server && kb->server->idle_notifier) {
    wlr_idle_notifier_v1_notify_activity(kb->server->idle_notifier, kb->server->seat);
  }
  wlr_seat_set_keyboard(kb->server->seat, kb->wlr_keyboard);
  wlr_seat_keyboard_notify_modifiers(kb->server->seat, &kb->wlr_keyboard->modifiers);
}

static uint32_t get_effective_keyboard_modifiers(struct modernwm_server *server,
                                                 struct modernwm_keyboard *kb) {
  uint32_t mods = (kb && kb->wlr_keyboard) ? wlr_keyboard_get_modifiers(kb->wlr_keyboard) : 0;
  if (!server) return mods;
  const uint32_t active_mask =
      WLR_MODIFIER_ALT | WLR_MODIFIER_CTRL | WLR_MODIFIER_SHIFT | WLR_MODIFIER_LOGO;
  struct modernwm_keyboard *it;
  wl_list_for_each(it, &server->keyboards, link) {
    if (!it->wlr_keyboard) continue;
    mods |= (wlr_keyboard_get_modifiers(it->wlr_keyboard) & active_mask);
    for (size_t k = 0; k < it->wlr_keyboard->num_keycodes; k++) {
      uint32_t kc = it->wlr_keyboard->keycodes[k];
      if (kc == KEY_LEFTMETA || kc == KEY_RIGHTMETA) {
        mods |= WLR_MODIFIER_LOGO;
      }
    }
  }
  return mods;
}

static bool key_matches_lock_shortcut(struct modernwm_server *server, uint32_t mods,
                                      const xkb_keysym_t *syms, int nsyms,
                                      const xkb_keysym_t *raw_syms, int nraw) {
  for (int i = 0; i < nsyms; i++) {
    if (matches_keybind_spec(mods, syms[i], &server->kb_lock_screen) ||
        syms[i] == XKB_KEY_XF86ScreenSaver || syms[i] == XKB_KEY_XF86PowerOff) {
      return true;
    }
  }
  for (int i = 0; i < nraw; i++) {
    if (matches_keybind_spec(mods, raw_syms[i], &server->kb_lock_screen)) {
      return true;
    }
  }
  return false;
}

static void keyboard_handle_key(struct wl_listener *listener, void *data) {
  struct modernwm_keyboard *kb = wl_container_of(listener, kb, key);
  struct modernwm_server *server = kb->server;
  struct wlr_keyboard_key_event *event = data;

  server->last_activity_ms = get_monotonic_ms();
  if (!server->session_locked) server->idle_lock_triggered = false;
  if (server->idle_notifier) {
    wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
  }

  uint32_t keycode = event->keycode + 8;
  const xkb_keysym_t *syms = NULL;
  int nsyms = xkb_state_key_get_syms(kb->wlr_keyboard->xkb_state, keycode, &syms);
  const xkb_keysym_t *raw_syms = NULL;
  int nraw = 0;
  if (kb->wlr_keyboard->keymap) {
    nraw = xkb_keymap_key_get_syms_by_level(kb->wlr_keyboard->keymap, keycode, 0, 0, &raw_syms);
  }

  bool handled = false;
  uint32_t mods = get_effective_keyboard_modifiers(server, kb);
  bool alt = (mods & WLR_MODIFIER_ALT) != 0;
  bool shift = (mods & WLR_MODIFIER_SHIFT) != 0;
  bool ctrl = (mods & WLR_MODIFIER_CTRL) != 0;

  if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
    /* Always honor VT switching (Ctrl+Alt+F1..F12) and compositor quit shortcuts */
    for (int i = 0; i < nsyms; i++) {
      if (syms[i] >= XKB_KEY_XF86Switch_VT_1 &&
          syms[i] <= XKB_KEY_XF86Switch_VT_12) {
        if (server->session) {
          unsigned vt = (unsigned)(syms[i] - XKB_KEY_XF86Switch_VT_1 + 1);
          wlr_session_change_vt(server->session, vt);
        }
        return;
      }
      if (!server->session_locked &&
          ((ctrl && alt && syms[i] == XKB_KEY_BackSpace) ||
           (alt && shift && syms[i] == XKB_KEY_Escape))) {
        wl_display_terminate(server->wl_display);
        return;
      }
    }
  }

  if (server->session_locked) {
    if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED && !server->active_session_lock &&
        key_matches_lock_shortcut(server, mods, syms, nsyms, raw_syms, nraw)) {
      /* Allow re-spawning the screen locker if a previous locker client exited unexpectedly */
      lock_session_now(server);
      return;
    }
    if (server->focused_lock_surface && server->focused_lock_surface->lock_surface &&
        server->focused_lock_surface->lock_surface->surface) {
      wlr_seat_set_keyboard(server->seat, kb->wlr_keyboard);
      wlr_seat_keyboard_notify_key(server->seat, event->time_msec,
                                   event->keycode, event->state);
    }
    return;
  }

  if (event->state == WL_KEYBOARD_KEY_STATE_PRESSED) {
    /* Always honor screen lock shortcut regardless of focused surface */
    if (key_matches_lock_shortcut(server, mods, syms, nsyms, raw_syms, nraw)) {
      lock_session_now(server);
      return;
    }

    for (int i = 0; i < nsyms; i++) {
      if (handle_compositor_keybinding(server, mods, syms[i])) {
        handled = true;
        break;
      }
    }
    if (!handled) {
      for (int i = 0; i < nraw; i++) {
        if (handle_compositor_keybinding(server, mods, raw_syms[i])) {
          handled = true;
          break;
        }
      }
    }
  }

  if (!handled) {
    wlr_seat_set_keyboard(server->seat, kb->wlr_keyboard);
    wlr_seat_keyboard_notify_key(server->seat, event->time_msec,
                                 event->keycode, event->state);
  }
}

static void keyboard_handle_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_keyboard *kb = wl_container_of(listener, kb, destroy);
  struct modernwm_server *server = kb->server;
  wl_list_remove(&kb->modifiers.link);
  wl_list_remove(&kb->key.link);
  wl_list_remove(&kb->destroy.link);
  wl_list_remove(&kb->link);
  free(kb);
  if (server && server->seat) {
    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (!wl_list_empty(&server->keyboards)) {
      caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    }
    wlr_seat_set_capabilities(server->seat, caps);
  }
}

static void server_new_keyboard(struct modernwm_server *server, struct wlr_input_device *device) {
  struct wlr_keyboard *wlr_kb = wlr_keyboard_from_input_device(device);
  struct modernwm_keyboard *kb = calloc(1, sizeof(*kb));
  if (!kb) return;
  kb->server = server;
  kb->wlr_keyboard = wlr_kb;

  struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (!ctx) {
    /* No XKB context; leave keyboard without keymap rather than crash. */
    free(kb);
    return;
  }
  struct xkb_keymap *keymap = xkb_keymap_new_from_names(ctx, NULL, XKB_KEYMAP_COMPILE_NO_FLAGS);
  if (!keymap) {
    xkb_context_unref(ctx);
    free(kb);
    return;
  }
  wlr_keyboard_set_keymap(wlr_kb, keymap);
  xkb_keymap_unref(keymap);
  xkb_context_unref(ctx);
  wlr_keyboard_set_repeat_info(wlr_kb, 25, 450);

  kb->modifiers.notify = keyboard_handle_modifiers;
  wl_signal_add(&wlr_kb->events.modifiers, &kb->modifiers);
  kb->key.notify = keyboard_handle_key;
  wl_signal_add(&wlr_kb->events.key, &kb->key);
  kb->destroy.notify = keyboard_handle_destroy;
  wl_signal_add(&device->events.destroy, &kb->destroy);

  wlr_seat_set_keyboard(server->seat, wlr_kb);
  wl_list_insert(&server->keyboards, &kb->link);
}

#ifdef MODERNWM_HAS_WLR_SWITCH
static void switch_handle_toggle(struct wl_listener *listener, void *data) {
  struct modernwm_switch *sw = wl_container_of(listener, sw, toggle);
  struct modernwm_server *server = sw->server;
  struct wlr_switch_toggle_event *event = data;
  if (!server || !event) return;
  if (event->switch_type == WLR_SWITCH_TYPE_LID &&
      event->switch_state == WLR_SWITCH_STATE_ON &&
      server->idle_lock_on_lid_close) {
    lock_session_now(server);
  }
}

static void switch_handle_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_switch *sw = wl_container_of(listener, sw, destroy);
  wl_list_remove(&sw->toggle.link);
  wl_list_remove(&sw->destroy.link);
  wl_list_remove(&sw->link);
  free(sw);
}
#endif

static void attach_input_device(struct modernwm_server *server,
                                struct wlr_input_device *device) {
  if (!server || !device) return;
  switch (device->type) {
    case WLR_INPUT_DEVICE_KEYBOARD:
      server_new_keyboard(server, device);
      break;
    case WLR_INPUT_DEVICE_POINTER:
    case WLR_INPUT_DEVICE_TOUCH:
    case WLR_INPUT_DEVICE_TABLET:
      wlr_cursor_attach_input_device(server->cursor, device);
      break;
#ifdef MODERNWM_HAS_WLR_SWITCH
    case WLR_INPUT_DEVICE_SWITCH: {
      struct wlr_switch *wlr_sw = wlr_switch_from_input_device(device);
      if (wlr_sw) {
        struct modernwm_switch *sw = calloc(1, sizeof(*sw));
        if (sw) {
          sw->server = server;
          sw->wlr_switch = wlr_sw;
          sw->toggle.notify = switch_handle_toggle;
          wl_signal_add(&wlr_sw->events.toggle, &sw->toggle);
          sw->destroy.notify = switch_handle_destroy;
          wl_signal_add(&device->events.destroy, &sw->destroy);
          wl_list_insert(&server->switches, &sw->link);
        }
      }
      break;
    }
#endif
    default:
      break;
  }
  uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
  if (!wl_list_empty(&server->keyboards)) {
    caps |= WL_SEAT_CAPABILITY_KEYBOARD;
  }
  wlr_seat_set_capabilities(server->seat, caps);
}

void server_new_input(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, new_input);
  struct wlr_input_device *device = data;
  attach_input_device(server, device);
}

#ifdef MODERNWM_HAS_VIRTUAL_POINTER
void server_new_virtual_pointer(struct wl_listener *listener, void *data) {
  struct modernwm_server *server =
      wl_container_of(listener, server, new_virtual_pointer);
  struct wlr_virtual_pointer_v1_new_pointer_event *event = data;
  if (!server || !event || !event->new_pointer) return;
  struct wlr_input_device *device = &event->new_pointer->pointer.base;
  attach_input_device(server, device);
  if (event->suggested_output && server->cursor) {
    wlr_cursor_map_input_to_output(server->cursor, device, event->suggested_output);
  }
}
#endif

#ifdef MODERNWM_HAS_VIRTUAL_KEYBOARD
void server_new_virtual_keyboard(struct wl_listener *listener, void *data) {
  struct modernwm_server *server =
      wl_container_of(listener, server, new_virtual_keyboard);
  struct wlr_virtual_keyboard_v1 *vkb = data;
  if (!server || !vkb) return;
  attach_input_device(server, &vkb->keyboard.base);
}
#endif

#ifdef MODERNWM_HAS_TRANSIENT_SEAT
struct modernwm_transient_seat {
  struct modernwm_server *server;
  struct wlr_transient_seat_v1 *transient_seat;
  struct wlr_seat *wlr_seat;
  struct wl_listener destroy;
  struct wl_listener tseat_destroy;
};

static void transient_seat_tseat_handle_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_transient_seat *ts = wl_container_of(listener, ts, tseat_destroy);
  wl_list_remove(&ts->tseat_destroy.link);
  ts->transient_seat = NULL;
}

static void transient_seat_handle_destroy(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_transient_seat *ts = wl_container_of(listener, ts, destroy);
  wl_list_remove(&ts->destroy.link);
  if (ts->tseat_destroy.link.next && ts->tseat_destroy.link.prev) {
    wl_list_remove(&ts->tseat_destroy.link);
  }
  ts->wlr_seat = NULL;
  ts->transient_seat = NULL;
  free(ts);
}

void server_create_transient_seat(struct wl_listener *listener, void *data) {
  struct modernwm_server *server =
      wl_container_of(listener, server, transient_seat_create);
  struct wlr_transient_seat_v1 *tseat = data;
  if (!server || !tseat) return;
  struct modernwm_transient_seat *ts = calloc(1, sizeof(*ts));
  if (!ts) {
    wlr_transient_seat_v1_deny(tseat);
    return;
  }
  char sname[32];
  snprintf(sname, sizeof(sname), "transient-%u", ++server->transient_seat_seq);
  struct wlr_seat *wseat = wlr_seat_create(server->wl_display, sname);
  if (!wseat) {
    free(ts);
    wlr_transient_seat_v1_deny(tseat);
    return;
  }
  ts->server = server;
  ts->transient_seat = tseat;
  ts->wlr_seat = wseat;
  ts->destroy.notify = transient_seat_handle_destroy;
  wl_signal_add(&wseat->events.destroy, &ts->destroy);
  /* Null out transient_seat when the underlying resource is destroyed. */
  ts->tseat_destroy.notify = transient_seat_tseat_handle_destroy;
  wl_list_init(&ts->tseat_destroy.link);
  if (tseat->resource) {
    wl_resource_add_destroy_listener(tseat->resource, &ts->tseat_destroy);
  }
  wlr_transient_seat_v1_ready(tseat, wseat);
}
#endif

bool modernwm_global_filter(const struct wl_client *client,
                                 const struct wl_global *global,
                                 void *data) {
  struct modernwm_server *server = data;
  if (!server || !client || !global) return true;
  if (!mwm_client_is_sandboxed(server, client, NULL)) return true;

  const struct wl_interface *iface = wl_global_get_interface(global);
  if (!iface || !iface->name) return true;
  static const char *const k_privileged[] = {
      "zwlr_screencopy_manager_v1",
      "zwlr_export_dmabuf_manager_v1",
      "zwlr_layer_shell_v1",
      "zwlr_gamma_control_manager_v1",
      "zwlr_data_control_manager_v1",
      "zwlr_virtual_pointer_manager_v1",
      "zwp_virtual_keyboard_manager_v1",
      "zwlr_output_manager_v1",
      "ext_session_lock_manager_v1",
      "wp_drm_lease_device_v1",
      "ext_transient_seat_manager_v1",
      "wp_security_context_manager_v1",
      "zxdg_exporter_v1",
      "zxdg_importer_v1",
      "zxdg_exporter_v2",
      "zxdg_importer_v2",
      "zwp_idle_inhibit_manager_v1",
      "xdg_activation_v1",
      "zwlr_foreign_toplevel_manager_v1",
      "ext_foreign_toplevel_list_v1",
      "ext_image_copy_capture_manager_v1",
      NULL,
  };
  for (int i = 0; k_privileged[i] != NULL; i++) {
    if (strcmp(iface->name, k_privileged[i]) == 0) {
      return false;
    }
  }
  return true;
}

#ifdef MODERNWM_HAS_DRM_LEASE
void server_drm_lease_request(struct wl_listener *listener, void *data) {
  (void)listener;
  struct wlr_drm_lease_request_v1 *req = data;
  if (!req) return;
  struct wlr_drm_lease_v1 *lease = wlr_drm_lease_request_v1_grant(req);
  if (!lease) {
    wlr_drm_lease_request_v1_reject(req);
  }
}
#endif

/* ---------------- Pointer & Orbital Mouse Interactions ---------------- */

void process_cursor_motion(struct modernwm_server *server, uint32_t time) {
  if (server->session_locked) {
    if (server->lock_tree) {
      double lsx = 0.0, lsy = 0.0;
      struct wlr_scene_node *node = wlr_scene_node_at(
          &server->lock_tree->node, server->cursor->x, server->cursor->y, &lsx, &lsy);
      struct wlr_surface *lsurf = NULL;
      if (node && node->type == WLR_SCENE_NODE_BUFFER) {
        struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
        struct wlr_scene_surface *ss = wlr_scene_surface_try_from_buffer(sb);
        if (ss) lsurf = ss->surface;
      }
      if (lsurf) {
        wlr_seat_pointer_notify_enter(server->seat, lsurf, lsx, lsy);
        wlr_seat_pointer_notify_motion(server->seat, time, lsx, lsy);
      } else {
        wlr_seat_pointer_clear_focus(server->seat);
        if (server->cursor && server->cursor_mgr) {
          wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
        }
      }
    }
    return;
  }

  if (server->drag_mode == MODERNWM_DRAG_MOVE_WINDOW && server->grabbed_planet) {
    struct modernwm_planet *gp = server->grabbed_planet;
    struct wlr_box geo = {0};
    planet_get_box(gp, &geo);
    int nx = (int)llround(server->cursor->x - server->grab_x);
    int ny = (int)llround(server->cursor->y - server->grab_y);
    gp->is_floating = true;
    gp->float_box.x = nx;
    gp->float_box.y = ny;
    gp->float_box.width = geo.width > 0 ? geo.width : gp->float_box.width;
    gp->float_box.height = geo.height > 0 ? geo.height : gp->float_box.height;
    wlr_scene_node_set_position(&gp->scene_tree->node, nx, ny);
    arrange_tiled_planets(server);
    return;
  }

  if (server->drag_mode == MODERNWM_DRAG_RESIZE_WINDOW && server->grabbed_planet) {
    struct modernwm_planet *gp = server->grabbed_planet;
    double border_x = server->cursor->x - server->grab_x;
    double border_y = server->cursor->y - server->grab_y;
    int new_left = server->grab_geobox.x;
    int new_right = server->grab_geobox.x + server->grab_geobox.width;
    int new_top = server->grab_geobox.y;
    int new_bottom = server->grab_geobox.y + server->grab_geobox.height;

    if (server->resize_edges & WLR_EDGE_TOP) {
      new_top = (int)llround(border_y);
      if (new_top >= new_bottom - 120) new_top = new_bottom - 120;
    } else if (server->resize_edges & WLR_EDGE_BOTTOM) {
      new_bottom = (int)llround(border_y);
      if (new_bottom <= new_top + 120) new_bottom = new_top + 120;
    }
    if (server->resize_edges & WLR_EDGE_LEFT) {
      new_left = (int)llround(border_x);
      if (new_left >= new_right - 160) new_left = new_right - 160;
    } else if (server->resize_edges & WLR_EDGE_RIGHT) {
      new_right = (int)llround(border_x);
      if (new_right <= new_left + 160) new_right = new_left + 160;
    }
    gp->is_floating = true;
    gp->float_box.x = new_left;
    gp->float_box.y = new_top;
    gp->float_box.width = new_right - new_left;
    gp->float_box.height = new_bottom - new_top;
    wlr_scene_node_set_position(&gp->scene_tree->node, new_left, new_top);
    planet_configure_box(gp, gp->float_box.x, gp->float_box.y,
                         gp->float_box.width, gp->float_box.height, false);
    arrange_tiled_planets(server);
    return;
  }

  bool has_client_drag = (server->seat && server->seat->drag != NULL);
  if (server->drag_icon_tree && has_client_drag) {
    wlr_scene_node_set_position(&server->drag_icon_tree->node,
                                (int)llround(server->cursor->x),
                                (int)llround(server->cursor->y));
  }

  double sx = 0.0, sy = 0.0;
  struct wlr_surface *surface = NULL;
  struct modernwm_planet *planet = NULL;
  struct modernwm_layer_surface *layer = NULL;
  int layer_idx = -1;
  scene_surface_at(server, server->cursor->x, server->cursor->y,
                   &surface, &planet, &layer, &layer_idx, &sx, &sy);

  struct modernwm_planet *next_hover_planet = (planet && !planet->is_override_redirect) ? planet : NULL;
  if (next_hover_planet != server->hovered_planet) {
    server->hovered_planet = next_hover_planet;
    if (!has_client_drag && next_hover_planet && next_hover_planet != server->focused_planet &&
        server->drag_mode == MODERNWM_DRAG_NONE) {
      focus_planet(server, next_hover_planet);
    } else {
      for (int i = 0; i < server->visible_tile_count; i++) {
        server->visible_tiles[i].hovered = (server->visible_tiles[i].planet == server->hovered_planet);
      }
      server->win_fx_dirty = true;
      wake_compositor_loop(server);
    }
  }

  if (!planet && !layer && !has_client_drag) {
    wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
  }
  if (surface) {
    wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
    wlr_seat_pointer_notify_motion(server->seat, time, sx, sy);
  } else {
    wlr_seat_pointer_clear_focus(server->seat);
  }
}

void server_cursor_motion(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, cursor_motion);
  struct wlr_pointer_motion_event *event = data;
  server->last_activity_ms = get_monotonic_ms();
  if (!server->session_locked) server->idle_lock_triggered = false;
  if (server->idle_notifier) {
    wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
  }
#ifdef MODERNWM_HAS_RELATIVE_POINTER
  if (server->relative_pointer_mgr && server->seat) {
    wlr_relative_pointer_manager_v1_send_relative_motion(
        server->relative_pointer_mgr, server->seat,
        (uint64_t)event->time_msec * 1000,
        event->delta_x, event->delta_y,
        event->unaccel_dx, event->unaccel_dy);
  }
#endif
  wlr_cursor_move(server->cursor, &event->pointer->base, event->delta_x, event->delta_y);
  process_cursor_motion(server, event->time_msec);
}

void server_cursor_motion_absolute(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, cursor_motion_absolute);
  struct wlr_pointer_motion_absolute_event *event = data;
  server->last_activity_ms = get_monotonic_ms();
  if (!server->session_locked) server->idle_lock_triggered = false;
  if (server->idle_notifier) {
    wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
  }
  wlr_cursor_warp_absolute(server->cursor, &event->pointer->base, event->x, event->y);
  process_cursor_motion(server, event->time_msec);
}

static void finish_window_drag(struct modernwm_server *server) {
  server->drag_mode = MODERNWM_DRAG_NONE;
  server->grabbed_planet = NULL;
}

void server_cursor_button(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, cursor_button);
  struct wlr_pointer_button_event *event = data;

  server->last_activity_ms = get_monotonic_ms();
  if (!server->session_locked) server->idle_lock_triggered = false;
  if (server->idle_notifier) {
    wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
  }
  if (server->session_locked) {
    wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                   event->button, event->state);
    return;
  }

  if (event->state == WL_POINTER_BUTTON_STATE_RELEASED) {
    if (server->drag_mode != MODERNWM_DRAG_NONE) {
      finish_window_drag(server);
      return;
    }
    wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                   event->button, event->state);
    return;
  }

  /* Overlay / Top layer surfaces (e.g. mbar, slurp, notifications) handle pointer clicks first */
  double lyr_sx = 0.0, lyr_sy = 0.0;
  struct wlr_surface *lyr_surf = NULL;
  struct modernwm_planet *hit_planet = NULL;
  struct modernwm_layer_surface *hit_layer = NULL;
  int hit_layer_idx = -1;
  scene_surface_at(server, server->cursor->x, server->cursor->y,
                   &lyr_surf, &hit_planet, &hit_layer, &hit_layer_idx,
                   &lyr_sx, &lyr_sy);
  if (hit_layer && (hit_layer_idx == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY ||
                    hit_layer_idx == ZWLR_LAYER_SHELL_V1_LAYER_TOP)) {
    if (hit_layer->layer_surface &&
        hit_layer->layer_surface->current.keyboard_interactive !=
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
      focus_layer_surface(server, hit_layer);
    }
    if (lyr_surf && server->seat->pointer_state.focused_surface != lyr_surf) {
      wlr_seat_pointer_notify_enter(server->seat, lyr_surf, lyr_sx, lyr_sy);
    }
    wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                   event->button, event->state);
    return;
  }

  struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
  uint32_t mods = kb ? wlr_keyboard_get_modifiers(kb) : 0;
  bool alt = (mods & WLR_MODIFIER_ALT) != 0;

  if (hit_planet && alt && !hit_planet->is_override_redirect) {
    if (event->button == BTN_LEFT) {
      begin_interactive_window_drag(hit_planet, MODERNWM_DRAG_MOVE_WINDOW, 0);
      return;
    }
    if (event->button == BTN_RIGHT) {
      begin_interactive_window_drag(hit_planet, MODERNWM_DRAG_RESIZE_WINDOW,
                                    WLR_EDGE_RIGHT | WLR_EDGE_BOTTOM);
      return;
    }
  }
  if (hit_planet) {
    server->focused_layer = NULL;
    focus_planet(server, hit_planet);
  } else if (hit_layer) {
    focus_layer_surface(server, hit_layer);
  }
  if (lyr_surf && server->seat->pointer_state.focused_surface != lyr_surf) {
    wlr_seat_pointer_notify_enter(server->seat, lyr_surf, lyr_sx, lyr_sy);
  }
  wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                 event->button, event->state);
}

void server_cursor_axis(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, cursor_axis);
  struct wlr_pointer_axis_event *event = data;

  server->last_activity_ms = get_monotonic_ms();
  if (!server->session_locked) server->idle_lock_triggered = false;
  if (server->idle_notifier) {
    wlr_idle_notifier_v1_notify_activity(server->idle_notifier, server->seat);
  }
  if (server->session_locked) {
    wlr_seat_pointer_notify_axis(server->seat, event->time_msec, event->orientation,
                                 event->delta, event->delta_discrete, event->source,
                                 event->relative_direction);
    return;
  }

  wlr_seat_pointer_notify_axis(server->seat, event->time_msec, event->orientation,
                               event->delta, event->delta_discrete, event->source,
                               event->relative_direction);
}

void server_cursor_frame(struct wl_listener *listener, void *data) {
  (void)data;
  struct modernwm_server *server = wl_container_of(listener, server, cursor_frame);
  wlr_seat_pointer_notify_frame(server->seat);
}

void server_seat_request_cursor(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, request_cursor);
  struct wlr_seat_pointer_request_set_cursor_event *event = data;
  struct wlr_seat_client *focused = server->seat->pointer_state.focused_client;
  if (focused == event->seat_client) {
    wlr_cursor_set_surface(server->cursor, event->surface,
                           event->hotspot_x, event->hotspot_y);
  }
}

static int planet_sandbox_domain(const struct modernwm_planet *planet) {
  if (!planet || !planet->is_sandboxed) return -1;
  return (planet->sandbox_ws_idx >= 0) ? planet->sandbox_ws_idx : planet->workspace_idx;
}

static bool clipboard_domain_transfer_allowed(struct modernwm_server *server,
                                              int owner_ws, int target_ws) {
  if (owner_ws == target_ws) return true;
  if (!server) return false;
  if (owner_ws == -1 && target_ws >= 0 && target_ws < server->workspace_count) {
    MwmSandboxClipboard pol = server->workspaces[target_ws].sandbox.clipboard;
    if (pol == MWM_CLIP_SHARED || pol == MWM_CLIP_ONEWAY_PASTE) return true;
    if (server->allow_oneway_paste_once) {
      server->allow_oneway_paste_once = false;
      return true;
    }
    return false;
  }
  if (owner_ws >= 0 && owner_ws < server->workspace_count && target_ws == -1) {
    return server->workspaces[owner_ws].sandbox.clipboard == MWM_CLIP_SHARED;
  }
  if (owner_ws >= 0 && owner_ws < server->workspace_count &&
      target_ws >= 0 && target_ws < server->workspace_count) {
    return server->workspaces[owner_ws].sandbox.clipboard == MWM_CLIP_SHARED &&
           server->workspaces[target_ws].sandbox.clipboard == MWM_CLIP_SHARED;
  }
  return false;
}

void mwm_clipboard_sync_for_focus(struct modernwm_server *server,
                                  const struct modernwm_planet *planet) {
  if (!server || !server->seat || !server->wl_display) return;
  int target_ws = planet_sandbox_domain(planet);
  bool oneway_consumed = false;

  if (server->seat->selection_source != NULL) {
    bool prev_once = server->allow_oneway_paste_once;
    if (!clipboard_domain_transfer_allowed(server, server->clip_owner_ws, target_ws)) {
      wlr_seat_set_selection(server->seat, NULL, wl_display_next_serial(server->wl_display));
      server->clip_owner_ws = -1;
    } else if (prev_once && !server->allow_oneway_paste_once) {
      oneway_consumed = true;
    }
  }
  if (server->seat->primary_selection_source != NULL) {
    if (oneway_consumed && server->primary_owner_ws == -1 && target_ws >= 0) {
      /* Allow matching primary selection on the same explicit one-way paste transition */
    } else if (!clipboard_domain_transfer_allowed(server, server->primary_owner_ws, target_ws)) {
      wlr_seat_set_primary_selection(server->seat, NULL, wl_display_next_serial(server->wl_display));
      server->primary_owner_ws = -1;
    }
  }
}

static int current_selection_caller_domain(const struct modernwm_server *server) {
  if (!server) return -1;
  if (server->seat && server->seat->keyboard_state.focused_client &&
      server->seat->keyboard_state.focused_client->client) {
    int ws_idx = -1;
    if (mwm_client_is_sandboxed(server, server->seat->keyboard_state.focused_client->client,
                                &ws_idx)) {
      if (ws_idx >= 0) return ws_idx;
      if (server->focused_planet) return planet_sandbox_domain(server->focused_planet);
      return server->active_workspace_idx;
    }
  }
  return planet_sandbox_domain(server->focused_planet);
}

/* Selection ownership domain attributed to the event source, not keyboard
 * focus. wlroots 0.20 does not expose the owning wl_client for
 * wlr_data_source; when the source cannot be attributed to a sandbox
 * workspace, report -1 rather than guessing from keyboard focus. */
static int selection_source_caller_domain(const struct modernwm_server *server,
                                          const struct wlr_data_source *source) {
  if (!server || !source) return -1;
  return -1;
}

void server_seat_request_set_selection(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, request_set_selection);
  struct wlr_seat_request_set_selection_event *event = data;
  server->clip_owner_ws = event->source ? selection_source_caller_domain(server, event->source) : -1;
  wlr_seat_set_selection(server->seat, event->source, event->serial);
}

void server_seat_request_set_primary_selection(struct wl_listener *listener, void *data) {
  struct modernwm_server *server =
      wl_container_of(listener, server, request_set_primary_selection);
  struct wlr_seat_request_set_primary_selection_event *event = data;
  int caller_ws = current_selection_caller_domain(server);
  server->primary_owner_ws = event->source ? caller_ws : -1;
  wlr_seat_set_primary_selection(server->seat, event->source, event->serial);
}

void server_seat_request_start_drag(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, request_start_drag);
  struct wlr_seat_request_start_drag_event *event = data;
  int origin_ws = -1;
  if (event->origin && event->origin->resource) {
    struct wl_client *oc = wl_resource_get_client(event->origin->resource);
    if (mwm_client_is_sandboxed(server, oc, &origin_ws) && origin_ws < 0) {
      origin_ws = planet_sandbox_domain(server->focused_planet);
      if (origin_ws < 0) origin_ws = server->active_workspace_idx;
    }
  }
  if (origin_ws < 0 && server->focused_planet && server->focused_planet->is_sandboxed) {
    origin_ws = planet_sandbox_domain(server->focused_planet);
  }
  if (origin_ws >= 0 && origin_ws < server->workspace_count &&
      server->workspaces[origin_ws].sandbox.clipboard != MWM_CLIP_SHARED) {
    if (event->drag && event->drag->source) {
      wlr_data_source_destroy(event->drag->source);
    }
    return;
  }
  if (wlr_seat_validate_pointer_grab_serial(server->seat, event->origin, event->serial)) {
    wlr_seat_start_pointer_drag(server->seat, event->drag, event->serial);
  } else if (event->drag && event->drag->source) {
    wlr_data_source_destroy(event->drag->source);
  }
}

void server_seat_start_drag(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, start_drag);
  struct wlr_drag *drag = data;
  if (!drag || !drag->icon || !server->drag_icon_tree) {
    return;
  }
  wlr_scene_drag_icon_create(server->drag_icon_tree, drag->icon);
  wlr_scene_node_set_position(&server->drag_icon_tree->node,
                              (int)llround(server->cursor->x),
                              (int)llround(server->cursor->y));
}

void server_request_cursor_shape(struct wl_listener *listener, void *data) {
  struct modernwm_server *server =
      wl_container_of(listener, server, request_set_cursor_shape);
  struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;
  if (event->device_type != WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER) return;
  if (server->seat->pointer_state.focused_client == event->seat_client) {
    const char *shape_name = wlr_cursor_shape_v1_name(event->shape);
    if (shape_name) {
      wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, shape_name);
    }
  }
}

void server_xdg_request_activate(struct wl_listener *listener, void *data) {
  struct modernwm_server *server = wl_container_of(listener, server, request_activate);
  struct wlr_xdg_activation_v1_request_activate_event *event = data;
  if (!event || !event->surface || server->session_locked) return;
  struct modernwm_planet *p;
  wl_list_for_each(p, &server->planets, link) {
    if (p->mapped && !p->is_override_redirect && planet_surface(p) == event->surface) {
      focus_planet(server, p);
      break;
    }
  }
}

