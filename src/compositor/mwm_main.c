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

static bool wayland_socket_exists(const char *wd) {
  if (!wd || !wd[0]) return false;
  char path[512];
  if (wd[0] == '/') {
    snprintf(path, sizeof(path), "%.511s", wd);
  } else {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || !rt[0]) return false;
    snprintf(path, sizeof(path), "%.380s/%.120s", rt, wd);
  }
  struct stat st;
  return stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

static void modernwm_fatal_signal_handler(int sig) {
  const char *name = "UNKNOWN";
  switch (sig) {
    case SIGSEGV: name = "SIGSEGV"; break;
    case SIGABRT: name = "SIGABRT"; break;
    case SIGBUS:  name = "SIGBUS";  break;
    case SIGFPE:  name = "SIGFPE";  break;
    case SIGILL:  name = "SIGILL";  break;
    default: break;
  }
  const char prefix[] = "[modernwm-compositor] fatal signal: ";
  const char nl[] = "\n";
  size_t nlen = 0;
  while (name[nlen] != '\0') nlen++;
  ssize_t r1 = write(STDERR_FILENO, prefix, sizeof(prefix) - 1);
  ssize_t r2 = write(STDERR_FILENO, name, nlen);
  ssize_t r3 = write(STDERR_FILENO, nl, sizeof(nl) - 1);
  (void)r1;
  (void)r2;
  (void)r3;
  raise(sig);
}

static int handle_sigterm_exit(int sig, void *data) {
  struct modernwm_server *server = data;
  wlr_log(WLR_INFO, "Received signal %d; terminating ModernWM compositor cleanly", sig);
  if (server && server->wl_display) {
    wl_display_terminate(server->wl_display);
  }
  return 0;
}

static void safe_wl_list_remove(struct wl_list *link) {
  if (link && link->prev && link->next && !wl_list_empty(link)) {
    wl_list_remove(link);
    wl_list_init(link);
  }
}

static void init_server_listeners(struct modernwm_server *server) {
  wl_list_init(&server->output_mgr_apply.link);
  wl_list_init(&server->output_mgr_test.link);
  wl_list_init(&server->new_idle_inhibitor.link);
  wl_list_init(&server->new_xdg_dialog.link);
  wl_list_init(&server->set_gamma.link);
  wl_list_init(&server->new_virtual_pointer.link);
  wl_list_init(&server->new_virtual_keyboard.link);
  wl_list_init(&server->drm_lease_request.link);
  wl_list_init(&server->transient_seat_create.link);
  wl_list_init(&server->new_session_lock.link);
  wl_list_init(&server->lock_new_surface.link);
  wl_list_init(&server->lock_unlock.link);
  wl_list_init(&server->lock_destroy.link);
  wl_list_init(&server->output_layout_change.link);
  wl_list_init(&server->new_xdg_toplevel.link);
  wl_list_init(&server->new_xdg_popup.link);
  wl_list_init(&server->new_xdg_decoration.link);
  wl_list_init(&server->request_activate.link);
  wl_list_init(&server->new_layer_surface.link);
#ifdef MODERNWM_HAS_XWAYLAND
  wl_list_init(&server->xwayland_ready.link);
  wl_list_init(&server->new_xwayland_surface.link);
#endif
  wl_list_init(&server->request_set_cursor_shape.link);
  wl_list_init(&server->cursor_motion.link);
  wl_list_init(&server->cursor_motion_absolute.link);
  wl_list_init(&server->cursor_button.link);
  wl_list_init(&server->cursor_axis.link);
  wl_list_init(&server->cursor_frame.link);
  wl_list_init(&server->new_input.link);
  wl_list_init(&server->request_cursor.link);
  wl_list_init(&server->request_set_selection.link);
  wl_list_init(&server->request_set_primary_selection.link);
  wl_list_init(&server->request_start_drag.link);
  wl_list_init(&server->start_drag.link);
  wl_list_init(&server->new_output.link);
}

static void remove_server_listeners(struct modernwm_server *server) {
  safe_wl_list_remove(&server->output_mgr_apply.link);
  safe_wl_list_remove(&server->output_mgr_test.link);
  safe_wl_list_remove(&server->new_idle_inhibitor.link);
  safe_wl_list_remove(&server->new_xdg_dialog.link);
  safe_wl_list_remove(&server->set_gamma.link);
  safe_wl_list_remove(&server->new_virtual_pointer.link);
  safe_wl_list_remove(&server->new_virtual_keyboard.link);
  safe_wl_list_remove(&server->drm_lease_request.link);
  safe_wl_list_remove(&server->transient_seat_create.link);
  safe_wl_list_remove(&server->new_session_lock.link);
  safe_wl_list_remove(&server->lock_new_surface.link);
  safe_wl_list_remove(&server->lock_unlock.link);
  safe_wl_list_remove(&server->lock_destroy.link);
  safe_wl_list_remove(&server->output_layout_change.link);
  safe_wl_list_remove(&server->new_xdg_toplevel.link);
  safe_wl_list_remove(&server->new_xdg_popup.link);
  safe_wl_list_remove(&server->new_xdg_decoration.link);
  safe_wl_list_remove(&server->request_activate.link);
  safe_wl_list_remove(&server->new_layer_surface.link);
#ifdef MODERNWM_HAS_XWAYLAND
  safe_wl_list_remove(&server->xwayland_ready.link);
  safe_wl_list_remove(&server->new_xwayland_surface.link);
#endif
  safe_wl_list_remove(&server->request_set_cursor_shape.link);
  safe_wl_list_remove(&server->cursor_motion.link);
  safe_wl_list_remove(&server->cursor_motion_absolute.link);
  safe_wl_list_remove(&server->cursor_button.link);
  safe_wl_list_remove(&server->cursor_axis.link);
  safe_wl_list_remove(&server->cursor_frame.link);
  safe_wl_list_remove(&server->new_input.link);
  safe_wl_list_remove(&server->request_cursor.link);
  safe_wl_list_remove(&server->request_set_selection.link);
  safe_wl_list_remove(&server->request_set_primary_selection.link);
  safe_wl_list_remove(&server->request_start_drag.link);
  safe_wl_list_remove(&server->start_drag.link);
  safe_wl_list_remove(&server->new_output.link);
}

int main(int argc, char *argv[]) {
  umask(0022);
  signal(SIGPIPE, SIG_IGN);
  {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = modernwm_fatal_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
  }
  wlr_log_init(WLR_INFO, NULL);

  const char *startup_cmd = NULL;
  const char *cli_renderer = NULL;
  const char *cli_backends = NULL;
  const char *cli_drm_devices = NULL;
  const char *cli_direct_tty = NULL;
  const char *cli_xwayland_bin = NULL;
  bool cli_no_modifiers = false;
  bool cli_no_atomic = false;
  bool cli_allow_software = false;
  bool cli_no_devices = false;
  int c;
  static const struct option long_opts[] = {
      {"startup", required_argument, NULL, 's'},
      {"renderer", required_argument, NULL, 'r'},
      {"backend", required_argument, NULL, 'b'},
      {"backends", required_argument, NULL, 'b'},
      {"drm-devices", required_argument, NULL, 1001},
      {"no-modifiers", no_argument, NULL, 1002},
      {"no-atomic", no_argument, NULL, 1003},
      {"allow-software", no_argument, NULL, 1004},
      {"no-devices", no_argument, NULL, 1005},
      {"tty", required_argument, NULL, 1006},
      {"xwayland", required_argument, NULL, 1007},
      {"help", no_argument, NULL, 'h'},
      {0, 0, 0, 0},
  };
  while ((c = getopt_long(argc, argv, "s:r:b:h", long_opts, NULL)) != -1) {
    switch (c) {
      case 's':
        startup_cmd = optarg;
        break;
      case 'r':
        cli_renderer = optarg;
        break;
      case 'b':
        cli_backends = optarg;
        break;
      case 1001:
        cli_drm_devices = optarg;
        break;
      case 1002:
        cli_no_modifiers = true;
        break;
      case 1003:
        cli_no_atomic = true;
        break;
      case 1004:
        cli_allow_software = true;
        break;
      case 1005:
        cli_no_devices = true;
        break;
      case 1006:
        cli_direct_tty = optarg;
        break;
      case 1007:
        cli_xwayland_bin = optarg;
        break;
      case 'h':
        printf("Usage: %s [-s startup_command] [-b drm,libinput|wayland|x11|headless] [-r auto|gles2|vulkan|pixman]\n"
               "          [--drm-devices /dev/dri/cardX:/dev/dri/cardY] [--no-modifiers] [--no-atomic] [--allow-software] [--no-devices]\n"
               "          [--tty /dev/ttyX] [--xwayland /path/to/Xwayland]\n",
               argv[0]);
        return 0;
      default:
        return 1;
    }
  }

  if (cli_direct_tty && cli_direct_tty[0]) {
    setenv("WLR_DIRECT_TTY", cli_direct_tty, 1);
  }
  if (cli_xwayland_bin && cli_xwayland_bin[0]) {
    setenv("WLR_XWAYLAND", cli_xwayland_bin, 1);
  }

  if (!ensure_xdg_runtime_dir()) {
    wlr_log(WLR_ERROR, "Cannot establish valid 0700 XDG_RUNTIME_DIR; Wayland socket may fail");
  }
  setenv("_JAVA_AWT_WM_NONREPARENTING", "1", 0);

  if (cli_backends && cli_backends[0]) {
    setenv("WLR_BACKENDS", cli_backends, 1);
  }
  const char *req_backends_pre = getenv("WLR_BACKENDS");
  if (req_backends_pre && (strstr(req_backends_pre, "drm") != NULL ||
                           strcmp(req_backends_pre, "headless") == 0)) {
    unsetenv("WAYLAND_DISPLAY");
    unsetenv("DISPLAY");
  } else {
    const char *stale_wd = getenv("WAYLAND_DISPLAY");
    if (stale_wd && stale_wd[0] && !wayland_socket_exists(stale_wd)) {
      wlr_log(WLR_INFO,
              "Ignoring stale WAYLAND_DISPLAY='%s' (socket missing; preventing ~/.bashrc leakage from blocking DRM/KMS)",
              stale_wd);
      unsetenv("WAYLAND_DISPLAY");
    }
  }

  bool had_host_display =
      (getenv("WAYLAND_DISPLAY") != NULL && getenv("WAYLAND_DISPLAY")[0] != '\0') ||
      (getenv("DISPLAY") != NULL && getenv("DISPLAY")[0] != '\0');

  srand((unsigned int)(time(NULL) ^ getpid()));

  struct modernwm_server *server = calloc(1, sizeof(*server));
  if (!server) {
    wlr_log(WLR_ERROR, "Out of memory allocating modernwm_server (%zu bytes)", sizeof(*server));
    return 1;
  }
  server->standalone_session = !had_host_display;
  server->ipc_fd = -1;
  server->cursor_size = 24;
  server->workspace_count = 5;
  server->wallpaper_dirty = true;
  server->clip_owner_ws = -1;
  server->primary_owner_ws = -1;
  server->layout_box = (struct wlr_box){.x = 0, .y = 0, .width = 1600, .height = 960};
  for (int i = 0; i < MODERNWM_MAX_WORKSPACES; i++) {
    server->workspaces[i].sandbox_listen_fd = -1;
    server->workspaces[i].sandbox_close_fd = -1;
  }
  wl_list_init(&server->windows);
  wl_list_init(&server->layer_surfaces);
  wl_list_init(&server->lock_surfaces);
  wl_list_init(&server->outputs);
  wl_list_init(&server->keyboards);
  wl_list_init(&server->switches);
  wl_list_init(&server->sandbox_clients);
  init_server_listeners(server);

  ensure_user_config_and_load(server, false);

  const char *env_ctheme = getenv("XCURSOR_THEME");
  if (env_ctheme && env_ctheme[0]) {
    sanitize_cursor_theme_name(server->cursor_theme, sizeof(server->cursor_theme), env_ctheme);
  }
  if (!server->cursor_theme[0]) {
    snprintf(server->cursor_theme, sizeof(server->cursor_theme), "default");
  }
  const char *env_csize = getenv("XCURSOR_SIZE");
  if (env_csize && env_csize[0]) {
    int ecs = atoi(env_csize);
    if (ecs >= 12 && ecs <= 96) server->cursor_size = ecs;
  }
  char csize_str[16];
  snprintf(csize_str, sizeof(csize_str), "%d", server->cursor_size);
  setenv("XCURSOR_SIZE", csize_str, 0);
  setenv("XCURSOR_THEME", server->cursor_theme, 0);

  if (cli_drm_devices && cli_drm_devices[0]) {
    setenv("WLR_DRM_DEVICES", cli_drm_devices, 1);
  } else if (server->drm_devices[0] && !getenv("WLR_DRM_DEVICES")) {
    setenv("WLR_DRM_DEVICES", server->drm_devices, 0);
  }
  if (cli_no_modifiers || server->drm_no_modifiers) {
    setenv("WLR_DRM_NO_MODIFIERS", "1", cli_no_modifiers ? 1 : 0);
  }
  if (cli_no_atomic || server->drm_no_atomic) {
    setenv("WLR_DRM_NO_ATOMIC", "1", cli_no_atomic ? 1 : 0);
  }
  if (cli_allow_software || server->allow_software) {
    setenv("WLR_RENDERER_ALLOW_SOFTWARE", "1", cli_allow_software ? 1 : 0);
  }
  if (cli_no_devices || server->allow_no_devices) {
    setenv("WLR_LIBINPUT_NO_DEVICES", "1", cli_no_devices ? 1 : 0);
  }
  if (cli_renderer && cli_renderer[0]) {
    snprintf(server->renderer_backend, sizeof(server->renderer_backend), "%.15s", cli_renderer);
    if (strcasecmp(cli_renderer, "auto") == 0) {
      unsetenv("WLR_RENDERER");
    } else {
      setenv("WLR_RENDERER", server->renderer_backend, 1);
    }
  } else if (server->renderer_backend[0] && strcasecmp(server->renderer_backend, "auto") != 0 &&
             !getenv("WLR_RENDERER")) {
    setenv("WLR_RENDERER", server->renderer_backend, 0);
  }

  server->wl_display = wl_display_create();
  if (!server->wl_display) {
    wlr_log(WLR_ERROR, "Failed to create wl_display");
    goto fail;
  }
  server->event_loop = wl_display_get_event_loop(server->wl_display);

  server->backend = wlr_backend_autocreate(server->event_loop, &server->session);
  if (!server->backend) {
    const char *req_b = getenv("WLR_BACKENDS");
    wlr_log(WLR_ERROR,
            "Failed to create wlroots backend (WLR_BACKENDS=%s, XDG_RUNTIME_DIR=%s); "
            "for multi-GPU/KMS/KVM quirks try --drm-devices, --no-atomic, --no-modifiers, --no-devices",
            req_b ? req_b : "auto",
            getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "(unset)");
    goto fail;
  }

  unsetenv("XAUTHORITY");
  unsetenv("DISPLAY");

  server->renderer = wlr_renderer_autocreate(server->backend);
  if (!server->renderer) {
    const char *req_r = getenv("WLR_RENDERER");
    wlr_log(WLR_ERROR,
            "Failed to create wlroots renderer (WLR_RENDERER=%s); try --renderer gles2, --renderer pixman, or --allow-software",
            req_r ? req_r : "auto");
    goto fail;
  }
  snprintf(server->detected_renderer, sizeof(server->detected_renderer), "%s",
           detect_renderer_name(server->renderer));
  wlr_log(WLR_INFO, "wlroots renderer active: %s (configured=%s)",
          server->detected_renderer, server->renderer_backend);
  wlr_renderer_init_wl_display(server->renderer, server->wl_display);
#ifdef MODERNWM_HAS_DRM_SYNCOBJ
  int syncobj_drm_fd = wlr_renderer_get_drm_fd(server->renderer);
  if (syncobj_drm_fd >= 0 && server->renderer->features.timeline) {
    if (wlr_linux_drm_syncobj_manager_v1_create(server->wl_display, 1, syncobj_drm_fd)) {
      wlr_log(WLR_INFO, "Explicit sync enabled (linux-drm-syncobj-v1, drm_fd=%d)",
              syncobj_drm_fd);
    }
  }
#endif

  server->allocator = wlr_allocator_autocreate(server->backend, server->renderer);
  if (!server->allocator) {
    wlr_log(WLR_ERROR, "Failed to create wlroots allocator");
    goto fail;
  }

  server->wlr_compositor = wlr_compositor_create(server->wl_display, 6, server->renderer);
  wlr_subcompositor_create(server->wl_display);
  wlr_data_device_manager_create(server->wl_display);
  wlr_primary_selection_v1_device_manager_create(server->wl_display);
#ifdef MODERNWM_HAS_DATA_CONTROL
  wlr_data_control_manager_v1_create(server->wl_display);
#endif
#ifdef MODERNWM_HAS_EXPORT_DMABUF
  wlr_export_dmabuf_manager_v1_create(server->wl_display);
#endif
  wlr_viewporter_create(server->wl_display);
  wlr_fractional_scale_manager_v1_create(server->wl_display, 1);
  wlr_single_pixel_buffer_manager_v1_create(server->wl_display);
  wlr_screencopy_manager_v1_create(server->wl_display);
  server->idle_notifier = wlr_idle_notifier_v1_create(server->wl_display);
#ifdef MODERNWM_HAS_IDLE_INHIBIT
  server->idle_inhibit_mgr = wlr_idle_inhibit_v1_create(server->wl_display);
  if (server->idle_inhibit_mgr) {
    server->new_idle_inhibitor.notify = server_new_idle_inhibitor;
    wl_signal_add(&server->idle_inhibit_mgr->events.new_inhibitor,
                  &server->new_idle_inhibitor);
  }
#endif
#ifdef MODERNWM_HAS_XDG_FOREIGN_REGISTRY
  server->xdg_foreign_registry = wlr_xdg_foreign_registry_create(server->wl_display);
  if (server->xdg_foreign_registry) {
#ifdef MODERNWM_HAS_XDG_FOREIGN_V1
    wlr_xdg_foreign_v1_create(server->wl_display, server->xdg_foreign_registry);
#endif
#ifdef MODERNWM_HAS_XDG_FOREIGN_V2
    wlr_xdg_foreign_v2_create(server->wl_display, server->xdg_foreign_registry);
#endif
  }
#endif
#ifdef MODERNWM_HAS_ALPHA_MODIFIER
  wlr_alpha_modifier_v1_create(server->wl_display);
#endif
#ifdef MODERNWM_HAS_CONTENT_TYPE
  wlr_content_type_manager_v1_create(server->wl_display, 1);
#endif
#ifdef MODERNWM_HAS_RELATIVE_POINTER
  server->relative_pointer_mgr = wlr_relative_pointer_manager_v1_create(server->wl_display);
#endif
#ifdef MODERNWM_HAS_GAMMA_CONTROL
  server->gamma_control_mgr = wlr_gamma_control_manager_v1_create(server->wl_display);
  if (server->gamma_control_mgr) {
    server->set_gamma.notify = server_set_gamma;
    wl_signal_add(&server->gamma_control_mgr->events.set_gamma, &server->set_gamma);
  }
#endif
  /* Do not advertise zwp_text_input_manager_v3 without a full IME listener,
   * otherwise Chromium/Electron/GTK4/Qt6 clients route text input to a dead global. */
#ifdef MODERNWM_HAS_SECURITY_CONTEXT
  server->security_context_mgr = wlr_security_context_manager_v1_create(server->wl_display);
#endif
  wl_display_set_global_filter(server->wl_display, modernwm_global_filter, server);
#ifdef MODERNWM_HAS_TEARING_CONTROL
  server->tearing_control_mgr = wlr_tearing_control_manager_v1_create(server->wl_display, 1);
#endif
#ifdef MODERNWM_HAS_DRM_LEASE
  server->drm_lease_mgr = wlr_drm_lease_v1_manager_create(server->wl_display, server->backend);
  if (server->drm_lease_mgr) {
    server->drm_lease_request.notify = server_drm_lease_request;
    wl_signal_add(&server->drm_lease_mgr->events.request, &server->drm_lease_request);
  }
#endif
#ifdef MODERNWM_HAS_TRANSIENT_SEAT
  server->transient_seat_mgr = wlr_transient_seat_manager_v1_create(server->wl_display);
  if (server->transient_seat_mgr) {
    server->transient_seat_create.notify = server_create_transient_seat;
    wl_signal_add(&server->transient_seat_mgr->events.create_seat,
                  &server->transient_seat_create);
  }
#endif
#ifdef MODERNWM_HAS_TOPLEVEL_ICON
  wlr_xdg_toplevel_icon_manager_v1_create(server->wl_display, 1);
#endif

  server->output_layout = wlr_output_layout_create(server->wl_display);
  if (!server->output_layout) {
    wlr_log(WLR_ERROR, "Failed to create wlr_output_layout");
    goto fail;
  }
  server->xdg_output_mgr =
      wlr_xdg_output_manager_v1_create(server->wl_display, server->output_layout);
  server->output_manager = wlr_output_manager_v1_create(server->wl_display);
  if (server->output_manager) {
    server->output_mgr_apply.notify = output_manager_apply;
    wl_signal_add(&server->output_manager->events.apply, &server->output_mgr_apply);
    server->output_mgr_test.notify = output_manager_test;
    wl_signal_add(&server->output_manager->events.test, &server->output_mgr_test);
  }
  server->output_layout_change.notify = server_output_layout_change;
  wl_signal_add(&server->output_layout->events.change, &server->output_layout_change);
  server->new_output.notify = server_new_output;
  wl_signal_add(&server->backend->events.new_output, &server->new_output);

  server->scene = wlr_scene_create();
  if (!server->scene) {
    wlr_log(WLR_ERROR, "Failed to create wlr_scene");
    goto fail;
  }
  server->scene_layout = wlr_scene_attach_output_layout(server->scene, server->output_layout);
  if (!build_scene_backdrop(server)) {
    wlr_log(WLR_ERROR, "Failed to build scene backdrop");
    goto fail;
  }

  server->session_lock_mgr = wlr_session_lock_manager_v1_create(server->wl_display);
  if (server->session_lock_mgr) {
    server->new_session_lock.notify = server_new_session_lock;
    wl_signal_add(&server->session_lock_mgr->events.new_lock, &server->new_session_lock);
  }

  server->xdg_shell = wlr_xdg_shell_create(server->wl_display, 6);
  if (!server->xdg_shell) {
    wlr_log(WLR_ERROR, "Failed to create wlr_xdg_shell");
    goto fail;
  }
  server->new_xdg_toplevel.notify = server_new_xdg_toplevel;
  wl_signal_add(&server->xdg_shell->events.new_toplevel, &server->new_xdg_toplevel);
  server->new_xdg_popup.notify = server_new_xdg_popup;
  wl_signal_add(&server->xdg_shell->events.new_popup, &server->new_xdg_popup);

  server->layer_shell = wlr_layer_shell_v1_create(server->wl_display, 4);
  if (server->layer_shell) {
    server->new_layer_surface.notify = server_new_layer_surface;
    wl_signal_add(&server->layer_shell->events.new_surface, &server->new_layer_surface);
  }

  server->xdg_decoration_mgr = wlr_xdg_decoration_manager_v1_create(server->wl_display);
  if (server->xdg_decoration_mgr) {
    server->new_xdg_decoration.notify = server_new_xdg_decoration;
    wl_signal_add(&server->xdg_decoration_mgr->events.new_toplevel_decoration,
                  &server->new_xdg_decoration);
  }
#ifdef MODERNWM_HAS_SERVER_DECORATION
  struct wlr_server_decoration_manager *srv_deco_mgr =
      wlr_server_decoration_manager_create(server->wl_display);
  if (srv_deco_mgr) {
    wlr_server_decoration_manager_set_default_mode(
        srv_deco_mgr, WLR_SERVER_DECORATION_MANAGER_MODE_SERVER);
  }
#endif
#ifdef MODERNWM_HAS_XDG_DIALOG
  server->xdg_dialog_mgr = wlr_xdg_wm_dialog_v1_create(server->wl_display, 1);
  if (server->xdg_dialog_mgr) {
    server->new_xdg_dialog.notify = server_new_xdg_dialog;
    wl_signal_add(&server->xdg_dialog_mgr->events.new_dialog, &server->new_xdg_dialog);
  }
#endif

  server->xdg_activation = wlr_xdg_activation_v1_create(server->wl_display);
  if (server->xdg_activation) {
    server->request_activate.notify = server_xdg_request_activate;
    wl_signal_add(&server->xdg_activation->events.request_activate, &server->request_activate);
  }

  server->cursor = wlr_cursor_create();
  if (!server->cursor) {
    wlr_log(WLR_ERROR, "Failed to create wlr_cursor");
    goto fail;
  }
  wlr_cursor_attach_output_layout(server->cursor, server->output_layout);
  server->cursor_mgr = wlr_xcursor_manager_create(
      server->cursor_theme[0] ? server->cursor_theme : NULL,
      (uint32_t)(server->cursor_size > 0 ? server->cursor_size : 24));
  if (!server->cursor_mgr) {
    wlr_log(WLR_ERROR, "Failed to create wlr_xcursor_manager");
    goto fail;
  }
  wlr_xcursor_manager_load(server->cursor_mgr, 1.0f);
  wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
  server->cursor_shape_mgr = wlr_cursor_shape_manager_v1_create(server->wl_display, 1);
  if (server->cursor_shape_mgr) {
    server->request_set_cursor_shape.notify = server_request_cursor_shape;
    wl_signal_add(&server->cursor_shape_mgr->events.request_set_shape,
                  &server->request_set_cursor_shape);
  }
  server->cursor_motion.notify = server_cursor_motion;
  wl_signal_add(&server->cursor->events.motion, &server->cursor_motion);
  server->cursor_motion_absolute.notify = server_cursor_motion_absolute;
  wl_signal_add(&server->cursor->events.motion_absolute, &server->cursor_motion_absolute);
  server->cursor_button.notify = server_cursor_button;
  wl_signal_add(&server->cursor->events.button, &server->cursor_button);
  server->cursor_axis.notify = server_cursor_axis;
  wl_signal_add(&server->cursor->events.axis, &server->cursor_axis);
  server->cursor_frame.notify = server_cursor_frame;
  wl_signal_add(&server->cursor->events.frame, &server->cursor_frame);

  server->seat = wlr_seat_create(server->wl_display, "seat0");
  if (!server->seat) {
    wlr_log(WLR_ERROR, "Failed to create wlr_seat");
    goto fail;
  }
  server->new_input.notify = server_new_input;
  wl_signal_add(&server->backend->events.new_input, &server->new_input);
#ifdef MODERNWM_HAS_VIRTUAL_POINTER
  server->virtual_pointer_mgr = wlr_virtual_pointer_manager_v1_create(server->wl_display);
  if (server->virtual_pointer_mgr) {
    server->new_virtual_pointer.notify = server_new_virtual_pointer;
    wl_signal_add(&server->virtual_pointer_mgr->events.new_virtual_pointer,
                  &server->new_virtual_pointer);
  }
#endif
#ifdef MODERNWM_HAS_VIRTUAL_KEYBOARD
  server->virtual_keyboard_mgr = wlr_virtual_keyboard_manager_v1_create(server->wl_display);
  if (server->virtual_keyboard_mgr) {
    server->new_virtual_keyboard.notify = server_new_virtual_keyboard;
    wl_signal_add(&server->virtual_keyboard_mgr->events.new_virtual_keyboard,
                  &server->new_virtual_keyboard);
  }
#endif
  server->request_cursor.notify = server_seat_request_cursor;
  wl_signal_add(&server->seat->events.request_set_cursor, &server->request_cursor);
  server->request_set_selection.notify = server_seat_request_set_selection;
  wl_signal_add(&server->seat->events.request_set_selection, &server->request_set_selection);
  server->request_set_primary_selection.notify = server_seat_request_set_primary_selection;
  wl_signal_add(&server->seat->events.request_set_primary_selection,
                &server->request_set_primary_selection);
  server->request_start_drag.notify = server_seat_request_start_drag;
  wl_signal_add(&server->seat->events.request_start_drag, &server->request_start_drag);
  server->start_drag.notify = server_seat_start_drag;
  wl_signal_add(&server->seat->events.start_drag, &server->start_drag);

#ifdef MODERNWM_HAS_XWAYLAND
  server->xwayland = wlr_xwayland_create(server->wl_display, server->wlr_compositor, false);
  if (server->xwayland) {
    server->xwayland_ready.notify = server_xwayland_ready;
    wl_signal_add(&server->xwayland->events.ready, &server->xwayland_ready);
    server->new_xwayland_surface.notify = server_new_xwayland_surface;
    wl_signal_add(&server->xwayland->events.new_surface, &server->new_xwayland_surface);
    if (server->xwayland->display_name && server->xwayland->display_name[0]) {
      setenv("DISPLAY", server->xwayland->display_name, true);
      wlr_log(WLR_INFO, "XWayland initialized on DISPLAY=%s", server->xwayland->display_name);
    }
  } else {
    unsetenv("DISPLAY");
    wlr_log(WLR_ERROR, "Failed to start XWayland; ensure xorg-x11-server-Xwayland is installed");
  }
#else
  unsetenv("DISPLAY");
  wlr_log(WLR_ERROR, "Compositor built without XWayland headers (MODERNWM_HAS_XWAYLAND unset)");
#endif

  const char *socket = wl_display_add_socket_auto(server->wl_display);
  if (!socket) {
    wlr_log(WLR_ERROR, "Failed to create Wayland display socket (XDG_RUNTIME_DIR=%s)",
            getenv("XDG_RUNTIME_DIR") ? getenv("XDG_RUNTIME_DIR") : "(unset)");
    goto fail;
  }

  if (!wlr_backend_start(server->backend)) {
    wlr_log(WLR_ERROR, "Failed to start wlroots backend");
    goto fail;
  }

  init_ipc_socket(server);
  mwm_workspaces_bind_sandbox_sockets(server);
  setenv("WAYLAND_DISPLAY", socket, true);
  setenv("XDG_SESSION_TYPE", "wayland", true);
  if (!getenv("XDG_CURRENT_DESKTOP") || !getenv("XDG_CURRENT_DESKTOP")[0]) {
    setenv("XDG_CURRENT_DESKTOP", "ModernWM:wlroots", true);
  }
  if (!getenv("XDG_SESSION_DESKTOP") || !getenv("XDG_SESSION_DESKTOP")[0]) {
    setenv("XDG_SESSION_DESKTOP", "ModernWM", true);
  }
  wlr_log(WLR_INFO,
          "ModernWM Wayland compositor running on WAYLAND_DISPLAY=%s (DISPLAY=%s, WLR_BACKENDS=%s, XDG_CURRENT_DESKTOP=%s, IPC=%s)",
          socket, getenv("DISPLAY") ? getenv("DISPLAY") : "(none)",
          getenv("WLR_BACKENDS") ? getenv("WLR_BACKENDS") : "auto",
          getenv("XDG_CURRENT_DESKTOP"),
          server->ipc_sock_path[0] ? server->ipc_sock_path : "(none)");
  sync_session_environment(!had_host_display || server->session != NULL);
  if (server->session || server->standalone_session) {
    start_polkit_agent(server);
  }
  start_ecosystem_daemons(server);

  server->last_activity_ms = get_monotonic_ms();
  server->idle_lock_triggered = false;
  server->anim_timer = wl_event_loop_add_timer(server->event_loop, anim_timer_cb, server);
  if (!server->anim_timer) {
    wlr_log(WLR_ERROR, "Failed to create animation timer");
    goto fail;
  }
  wl_event_source_timer_update(server->anim_timer, 16);
  server->layout_tx_timer =
      wl_event_loop_add_timer(server->event_loop, layout_tx_timer_cb, server);
  if (!server->layout_tx_timer) {
    wlr_log(WLR_ERROR, "Failed to create layout transaction timer");
    goto fail;
  }
  server->usr2_event =
      wl_event_loop_add_signal(server->event_loop, SIGUSR2, handle_sigusr2_reload, server);
  server->sigint_event =
      wl_event_loop_add_signal(server->event_loop, SIGINT, handle_sigterm_exit, server);
  server->sigterm_event =
      wl_event_loop_add_signal(server->event_loop, SIGTERM, handle_sigterm_exit, server);

  if (startup_cmd) {
    spawn_command(startup_cmd);
  }

  wl_display_run(server->wl_display);

  cleanup_ipc_socket(server);
  cleanup_metric_probes(server);
  cleanup_ecosystem_session(server);
  if (server->sigterm_event) {
    wl_event_source_remove(server->sigterm_event);
  }
  if (server->sigint_event) {
    wl_event_source_remove(server->sigint_event);
  }
  if (server->usr2_event) {
    wl_event_source_remove(server->usr2_event);
  }
  if (server->layout_tx_timer) {
    wl_event_source_remove(server->layout_tx_timer);
  }
  if (server->anim_timer) {
    wl_event_source_remove(server->anim_timer);
  }
#ifdef MODERNWM_HAS_XWAYLAND
#ifdef MODERNWM_HAS_XCB_WM
  if (server->ewmh_ready) {
    xcb_ewmh_connection_wipe(&server->ewmh);
    server->ewmh_ready = false;
  }
  if (server->xcb_conn) {
    xcb_disconnect(server->xcb_conn);
    server->xcb_conn = NULL;
  }
#endif
  if (server->xwayland) {
    wlr_xwayland_destroy(server->xwayland);
  }
#endif
  wl_display_destroy_clients(server->wl_display);
  remove_server_listeners(server);
  wlr_xcursor_manager_destroy(server->cursor_mgr);
  wlr_cursor_destroy(server->cursor);
  /* Scene buffer nodes hold cached wlr_textures; release them before the
   * renderer/allocator/backend are torn down. */
  if (server->scene) {
    wlr_scene_node_destroy(&server->scene->tree.node);
  }
  wlr_allocator_destroy(server->allocator);
  wlr_renderer_destroy(server->renderer);
  wlr_backend_destroy(server->backend);
  free_lcms_icc_profile(server);
  free_deco_rules(server);
  modernwm_wallpaper_free(server);
  modernwm_slab_pool_destroy(&server->wallpaper_pool);
  modernwm_slab_pool_destroy(&server->win_fx_pool);
  modernwm_slab_pool_destroy(&server->win_border_pool);
  modernwm_slab_pool_destroy(&server->hud_pool);
  modernwm_slab_pool_destroy(&server->menu_pool);
  modernwm_slab_pool_destroy(&server->launcher_pool);
  modernwm_slab_pool_destroy(&server->tooltip_pool);
  free(server->win_fx_qbuf);
  free(server->win_fx_qtmp);
  wl_display_destroy(server->wl_display);
  free(server);
  return 0;

fail:
  /* Unified startup-failure teardown: detach listeners first, then destroy
   * subsystems in reverse creation order so wlroots destroy signals never
   * fire callbacks on freed memory. */
  remove_server_listeners(server);
  if (server->anim_timer) wl_event_source_remove(server->anim_timer);
  if (server->layout_tx_timer) wl_event_source_remove(server->layout_tx_timer);
  if (server->usr2_event) wl_event_source_remove(server->usr2_event);
  if (server->sigint_event) wl_event_source_remove(server->sigint_event);
  if (server->sigterm_event) wl_event_source_remove(server->sigterm_event);
  cleanup_ipc_socket(server);
#ifdef MODERNWM_HAS_XWAYLAND
  if (server->xwayland) wlr_xwayland_destroy(server->xwayland);
#endif
  if (server->scene) {
    wlr_scene_node_destroy(&server->scene->tree.node);
  }
  if (server->cursor_mgr) wlr_xcursor_manager_destroy(server->cursor_mgr);
  if (server->cursor) wlr_cursor_destroy(server->cursor);
  if (server->allocator) wlr_allocator_destroy(server->allocator);
  if (server->renderer) wlr_renderer_destroy(server->renderer);
  if (server->backend) wlr_backend_destroy(server->backend);
  free_lcms_icc_profile(server);
  free_deco_rules(server);
  modernwm_wallpaper_free(server);
  if (server->wl_display) wl_display_destroy(server->wl_display);
  free(server);
  return 1;
}
