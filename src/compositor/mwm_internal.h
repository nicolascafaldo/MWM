#ifndef MWM_INTERNAL_H
#define MWM_INTERNAL_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE
#endif

#include "modernwm-compositor.h"
#include "modernwm-render.h"
#include "wlr-layer-shell-unstable-v1-protocol.h"
#include "xdg-shell-protocol.h"

#include <arpa/inet.h>
#include <assert.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <ifaddrs.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <net/if.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/backend/session.h>
#include <wlr/backend/wayland.h>
#include <wlr/render/allocator.h>
#include <wlr/render/wlr_renderer.h>
#if defined(__has_include)
#if __has_include(<wlr/render/gles2.h>)
#define MODERNWM_HAS_WLR_GLES2 1
#include <wlr/render/gles2.h>
#endif
#if __has_include(<wlr/render/vulkan.h>)
#define MODERNWM_HAS_WLR_VULKAN 1
#include <wlr/render/vulkan.h>
#endif
#if __has_include(<wlr/render/pixman.h>)
#define MODERNWM_HAS_WLR_PIXMAN 1
#include <wlr/render/pixman.h>
#endif
#endif
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#if defined(__has_include)
#if __has_include(<wlr/types/wlr_data_control_v1.h>)
#define MODERNWM_HAS_DATA_CONTROL 1
#include <wlr/types/wlr_data_control_v1.h>
#endif
#if __has_include(<wlr/types/wlr_export_dmabuf_v1.h>)
#define MODERNWM_HAS_EXPORT_DMABUF 1
#include <wlr/types/wlr_export_dmabuf_v1.h>
#endif
#if __has_include(<wlr/types/wlr_gamma_control_v1.h>)
#define MODERNWM_HAS_GAMMA_CONTROL 1
#include <wlr/types/wlr_gamma_control_v1.h>
#endif
#if __has_include(<wlr/types/wlr_virtual_pointer_v1.h>)
#define MODERNWM_HAS_VIRTUAL_POINTER 1
#include <wlr/types/wlr_virtual_pointer_v1.h>
#endif
#if __has_include(<wlr/types/wlr_virtual_keyboard_v1.h>)
#define MODERNWM_HAS_VIRTUAL_KEYBOARD 1
#include <wlr/types/wlr_virtual_keyboard_v1.h>
#endif
#if __has_include(<wlr/types/wlr_linux_drm_syncobj_v1.h>)
#define MODERNWM_HAS_DRM_SYNCOBJ 1
#include <wlr/types/wlr_linux_drm_syncobj_v1.h>
#endif
#if __has_include(<wlr/types/wlr_security_context_v1.h>)
#define MODERNWM_HAS_SECURITY_CONTEXT 1
#include <wlr/types/wlr_security_context_v1.h>
#endif
#if __has_include(<wlr/types/wlr_tearing_control_v1.h>)
#define MODERNWM_HAS_TEARING_CONTROL 1
#include <wlr/types/wlr_tearing_control_v1.h>
#endif
#if __has_include(<wlr/types/wlr_drm_lease_v1.h>)
#define MODERNWM_HAS_DRM_LEASE 1
#include <wlr/types/wlr_drm_lease_v1.h>
#endif
#if __has_include(<wlr/types/wlr_transient_seat_v1.h>)
#define MODERNWM_HAS_TRANSIENT_SEAT 1
#include <wlr/types/wlr_transient_seat_v1.h>
#endif
#if __has_include(<wlr/backend/drm.h>)
#define MODERNWM_HAS_DRM_BACKEND 1
#include <wlr/backend/drm.h>
#endif
#endif
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_idle_notify_v1.h>
#include <wlr/types/wlr_input_device.h>
#include <wlr/types/wlr_keyboard.h>
#include <wlr/types/wlr_layer_shell_v1.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_output_management_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_screencopy_v1.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_session_lock_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_subcompositor.h>
#if defined(__has_include)
#if __has_include(<wlr/types/wlr_switch.h>)
#define MODERNWM_HAS_WLR_SWITCH 1
#include <wlr/types/wlr_switch.h>
#endif
#endif
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_xdg_activation_v1.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_xdg_shell.h>
#if defined(__has_include)
#if __has_include(<wlr/types/wlr_xdg_toplevel_icon_v1.h>)
#define MODERNWM_HAS_TOPLEVEL_ICON 1
#include <wlr/types/wlr_xdg_toplevel_icon_v1.h>
#endif
#if __has_include(<wlr/types/wlr_idle_inhibit_v1.h>)
#define MODERNWM_HAS_IDLE_INHIBIT 1
#include <wlr/types/wlr_idle_inhibit_v1.h>
#endif
#if __has_include(<wlr/types/wlr_xdg_dialog_v1.h>)
#define MODERNWM_HAS_XDG_DIALOG 1
#include <wlr/types/wlr_xdg_dialog_v1.h>
#endif
#if __has_include(<wlr/types/wlr_relative_pointer_v1.h>)
#define MODERNWM_HAS_RELATIVE_POINTER 1
#include <wlr/types/wlr_relative_pointer_v1.h>
#endif
#if __has_include(<wlr/types/wlr_xdg_foreign_registry.h>)
#define MODERNWM_HAS_XDG_FOREIGN_REGISTRY 1
#include <wlr/types/wlr_xdg_foreign_registry.h>
#if __has_include(<wlr/types/wlr_xdg_foreign_v1.h>)
#define MODERNWM_HAS_XDG_FOREIGN_V1 1
#include <wlr/types/wlr_xdg_foreign_v1.h>
#endif
#if __has_include(<wlr/types/wlr_xdg_foreign_v2.h>)
#define MODERNWM_HAS_XDG_FOREIGN_V2 1
#include <wlr/types/wlr_xdg_foreign_v2.h>
#endif
#endif
#if __has_include(<wlr/types/wlr_alpha_modifier_v1.h>)
#define MODERNWM_HAS_ALPHA_MODIFIER 1
#include <wlr/types/wlr_alpha_modifier_v1.h>
#endif
#if __has_include(<wlr/types/wlr_content_type_v1.h>)
#define MODERNWM_HAS_CONTENT_TYPE 1
#include <wlr/types/wlr_content_type_v1.h>
#endif
#if __has_include(<wlr/types/wlr_server_decoration.h>)
#define MODERNWM_HAS_SERVER_DECORATION 1
#include <wlr/types/wlr_server_decoration.h>
#endif
#endif
#include <wlr/util/box.h>
#include <wlr/util/edges.h>
#include <wlr/util/log.h>
#include <wlr/version.h>
#include <xkbcommon/xkbcommon.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

[[maybe_unused]] static const float COL_VOID[4] = {0.110f, 0.125f, 0.153f, 1.0f};

static inline void modernwm_xdg_surface_get_geometry(struct wlr_xdg_surface *xdg_surface,
                                            struct wlr_box *box) {
  *box = xdg_surface->current.geometry;
  if (box->width <= 0 || box->height <= 0) {
    wlr_surface_get_extents(xdg_surface->surface, box);
  }
}


#include "mwm_layout.h"
#include "mwm_keybind.h"
#include "mwm_ipc_proto.h"
#include "mwm_backlight.h"
#include "mwm_mpris.h"

/* Cross-module compositor internal declarations */

/* --- mwm_session.c --- */
struct wlr_surface *window_surface(const struct modernwm_window *p);
const char *window_app_id(const struct modernwm_window *p);
const char *window_title_str(const struct modernwm_window *p);
void window_set_activated(struct modernwm_window *p, bool activated);
void window_send_close(struct modernwm_window *p);
void window_get_box(const struct modernwm_window *p, struct wlr_box *box);
void window_update_clip(struct modernwm_window *p);
uint32_t window_configure_box(struct modernwm_window *p, int x, int y, int w, int h, bool tiled);
void sync_all_outputs_geometry(struct modernwm_server *server);
struct modernwm_output *get_primary_output(struct modernwm_server *server);
bool get_primary_output_box(struct modernwm_server *server,
                                   struct wlr_box *box, float *scale_out);
const struct modernwm_output_config *find_output_config(
    const struct modernwm_server *server, const char *name);
struct wlr_output_mode *find_matching_mode(struct wlr_output *wlr_output,
                                                  int width, int height,
                                                  int refresh_mhz);
bool ci_contains(const char *hay, const char *needle);
long long get_monotonic_ms(void);
void spawn_command(const char *cmd);
void mwm_notify_send(const char *summary, const char *body);
void mwm_notify_osd(const char *summary, const char *body, const char *sync_tag, int value_pct);
void spawn_in_active_workspace(struct modernwm_server *server, const char *cmd);
bool ensure_xdg_runtime_dir(void);
void sync_session_environment(bool push_to_session);
void sanitize_cursor_theme_name(char *dst, size_t dst_sz, const char *src);
void merge_xwayland_xrdb(int dpi, const char *rgba, int cursor_size,
                         const char *cursor_theme, bool run_xhost_root);
bool is_auth_or_dialog_app(const char *app_id, const char *title);
void start_polkit_agent(struct modernwm_server *server);
void poll_polkit_agent(struct modernwm_server *server);
void start_ecosystem_daemons(struct modernwm_server *server);
void cleanup_ecosystem_session(struct modernwm_server *server);
bool resolve_sibling_or_path_bin(const char *bin_name, char *out, size_t out_sz);
void spawn_exec_argv(const char *path, char *const argv[]);
pid_t spawn_exec_argv_tracked(const char *path, char *const argv[]);
void spawn_default_terminal(struct modernwm_server *server);
void spawn_default_terminal_ws(struct modernwm_server *server);
void launch_config_tui(void);
void launch_network_applet(bool prefer_tui);
void launch_bluetooth_applet(void);
void launch_audio_mixer(void);
void launch_system_monitor(void);
void launch_gpu_monitor(void);
void launch_battery_monitor(void);
void launch_calendar_applet(struct modernwm_server *server);
void spawn_default_browser(struct modernwm_server *server);
void spawn_default_browser_ws(struct modernwm_server *server);
void spawn_default_file_manager(struct modernwm_server *server);
void spawn_default_file_manager_ws(struct modernwm_server *server);
bool schedule_all_outputs_frame(struct modernwm_server *server);
void wake_compositor_loop(struct modernwm_server *server);
void wake_overlay_loop(struct modernwm_server *server);
void close_overlays(struct modernwm_server *server);
void toggle_sys_menu(struct modernwm_server *server);
int filter_launcher_apps(const struct modernwm_server *server,
                                int *out_indices, int max_out);
void open_launcher(struct modernwm_server *server);
void toggle_launcher(struct modernwm_server *server);
void launch_app_entry(struct modernwm_server *server,
                             const struct modernwm_app_entry *app);
void open_system_menu_action(struct modernwm_server *server);

/* --- mwm_metrics.c --- */
void toggle_volume_mute(struct modernwm_server *server);
void adjust_volume_step(struct modernwm_server *server, int delta_pct);
void poll_system_metrics(struct modernwm_server *server);
void cleanup_metric_probes(struct modernwm_server *server);

/* --- mwm_config.c --- */
void set_wallpaper_config(struct modernwm_server *server,
                                 const char *path,
                                 ModernwmWallpaperMode mode,
                                 bool set_mode,
                                 uint32_t color,
                                 bool set_color);
bool parse_hex_argb(const char *raw, uint32_t *out_col);
const char *border_style_str(enum modernwm_border_style style);
enum modernwm_tiling_layout parse_tiling_layout_str(const char *raw);
const char *tiling_layout_str(enum modernwm_tiling_layout layout);
bool matches_keybind_spec(uint32_t mods, xkb_keysym_t sym,
                                 const struct modernwm_keybind_spec *spec);
void free_lcms_icc_profile(struct modernwm_server *server);
void free_deco_rules(struct modernwm_server *server);
void ensure_user_config_and_load(struct modernwm_server *server, bool is_reload);
bool mwm_save_outputs_config(struct modernwm_server *server);

/* --- mwm_tiling.c --- */
bool build_scene_backdrop(struct modernwm_server *server);
void get_usable_work_area(struct modernwm_server *server,
                                 int *ux_out, int *uy_out,
                                 int *uw_out, int *uh_out,
                                 int *ow_out, int *oh_out);
void compute_initial_tile_box(struct modernwm_server *server,
                                     struct modernwm_window *new_window,
                                     int *out_w, int *out_h);
void sync_window_surface_opacity(const struct modernwm_server *server,
                                        struct modernwm_window *window);
void commit_layout_transaction(struct modernwm_server *server);
void maybe_finish_layout_transaction(struct modernwm_server *server);
int layout_tx_timer_cb(void *data);
void arrange_tiled_windows(struct modernwm_server *server);
void focus_window(struct modernwm_server *server, struct modernwm_window *window);
void cycle_workspace_windows(struct modernwm_server *server, int dir);
void switch_to_workspace(struct modernwm_server *server, int ws_idx);
void move_focused_to_workspace(struct modernwm_server *server, int ws_idx);
bool mwm_workspace_set_sandbox(struct modernwm_server *server, int ws_idx,
                               MwmSandboxMode mode, bool net_en, bool gpu_en,
                               bool audio_en, MwmSandboxClipboard clip);
bool mwm_workspace_wipe_sandbox(struct modernwm_server *server, int ws_idx);
void mwm_workspace_cleanup_all_sandboxes(struct modernwm_server *server);
void mwm_workspaces_bind_sandbox_sockets(struct modernwm_server *server);
bool mwm_client_is_sandboxed(const struct modernwm_server *server,
                             const struct wl_client *client,
                             int *out_ws_idx);
bool mwm_pid_in_foreign_user_ns(pid_t pid);
void mwm_workspace_register_sandbox_pid(struct modernwm_server *server,
                                        int ws_idx, pid_t pid);
void refresh_window_title(struct modernwm_window *window);
void update_desktop_scene(struct modernwm_server *server);
void lock_session_now(struct modernwm_server *server);
int anim_timer_cb(void *data);

/* --- mwm_shell.c --- */
bool scene_surface_at(struct modernwm_server *server, double lx, double ly,
                             struct wlr_surface **surface_out,
                             struct modernwm_window **window_out,
                             struct modernwm_layer_surface **layer_out,
                             int *layer_idx_out,
                             double *sx, double *sy);
void begin_interactive_window_drag(struct modernwm_window *window,
                                          enum modernwm_drag_mode mode, uint32_t edges);
void server_new_xdg_toplevel(struct wl_listener *listener, void *data);
void server_new_xdg_popup(struct wl_listener *listener, void *data);
#ifdef MODERNWM_HAS_IDLE_INHIBIT
void server_new_idle_inhibitor(struct wl_listener *listener, void *data);
#endif
#ifdef MODERNWM_HAS_XDG_DIALOG
void server_new_xdg_dialog(struct wl_listener *listener, void *data);
#endif
void server_new_xdg_decoration(struct wl_listener *listener, void *data);
#ifdef MODERNWM_HAS_XWAYLAND
void server_new_xwayland_surface(struct wl_listener *listener, void *data);
#endif
#ifdef MODERNWM_HAS_XWAYLAND
void server_xwayland_ready(struct wl_listener *listener, void *data);
#endif
void focus_layer_surface(struct modernwm_server *server,
                                struct modernwm_layer_surface *ls);
void arrange_layers(struct modernwm_server *server);
void server_new_layer_surface(struct wl_listener *listener, void *data);

/* --- mwm_input.c --- */
void cycle_tiling_layout(struct modernwm_server *server);
void server_new_input(struct wl_listener *listener, void *data);
#ifdef MODERNWM_HAS_VIRTUAL_POINTER
void server_new_virtual_pointer(struct wl_listener *listener, void *data);
#endif
#ifdef MODERNWM_HAS_VIRTUAL_KEYBOARD
void server_new_virtual_keyboard(struct wl_listener *listener, void *data);
#endif
#ifdef MODERNWM_HAS_TRANSIENT_SEAT
void server_create_transient_seat(struct wl_listener *listener, void *data);
#endif
bool modernwm_global_filter(const struct wl_client *client,
                                 const struct wl_global *global,
                                 void *data);
#ifdef MODERNWM_HAS_DRM_LEASE
void server_drm_lease_request(struct wl_listener *listener, void *data);
#endif
void mwm_clipboard_sync_for_focus(struct modernwm_server *server,
                                  const struct modernwm_window *window);
void process_cursor_motion(struct modernwm_server *server, uint32_t time);
void server_cursor_motion(struct wl_listener *listener, void *data);
void server_cursor_motion_absolute(struct wl_listener *listener, void *data);
void server_cursor_button(struct wl_listener *listener, void *data);
void server_cursor_axis(struct wl_listener *listener, void *data);
void server_cursor_frame(struct wl_listener *listener, void *data);
void server_seat_request_cursor(struct wl_listener *listener, void *data);
void server_seat_request_set_selection(struct wl_listener *listener, void *data);
void server_seat_request_set_primary_selection(struct wl_listener *listener, void *data);
void server_seat_request_start_drag(struct wl_listener *listener, void *data);
void server_seat_start_drag(struct wl_listener *listener, void *data);
void server_request_cursor_shape(struct wl_listener *listener, void *data);
void server_xdg_request_activate(struct wl_listener *listener, void *data);

/* --- mwm_output.c --- */
void apply_output_configs(struct modernwm_server *server);
#ifdef MODERNWM_HAS_GAMMA_CONTROL
void server_set_gamma(struct wl_listener *listener, void *data);
#endif
void output_frame(struct wl_listener *listener, void *data);
void server_output_layout_change(struct wl_listener *listener, void *data);
void server_new_output(struct wl_listener *listener, void *data);
void sync_output_manager_config(struct modernwm_server *server);
void output_manager_apply(struct wl_listener *listener, void *data);
void output_manager_test(struct wl_listener *listener, void *data);
void server_new_session_lock(struct wl_listener *listener, void *data);

/* --- mwm_ipc.c --- */
int handle_sigusr2_reload(int sig, void *data);
const char *detect_renderer_name(struct wlr_renderer *renderer);
void init_ipc_socket(struct modernwm_server *server);
void cleanup_ipc_socket(struct modernwm_server *server);

#endif /* MWM_INTERNAL_H */
