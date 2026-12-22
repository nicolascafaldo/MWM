#ifndef MODERNWM_COMPOSITOR_H
#define MODERNWM_COMPOSITOR_H

#include "modernwm-common.h"
#include "mwm_error.h"
#include "mwm_ipc_proto.h"
#include "mwm_sandbox_policy.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/util/box.h>
#include <xkbcommon/xkbcommon.h>

#if defined(__has_include)
#if __has_include(<wlr/xwayland/xwayland.h>) && __has_include(<xcb/xcb.h>)
#define MODERNWM_HAS_XWAYLAND 1
#include <wlr/xwayland/xwayland.h>
#include <xcb/xcb.h>
#include <xcb/xproto.h>
#elif __has_include(<wlr/xwayland.h>) && __has_include(<xcb/xcb.h>)
#define MODERNWM_HAS_XWAYLAND 1
#include <wlr/xwayland.h>
#include <xcb/xcb.h>
#include <xcb/xproto.h>
#endif
#endif

#if defined(MODERNWM_HAS_XWAYLAND) && defined(MODERNWM_HAS_XCB_WM)
#include <xcb/xcb_ewmh.h>
#include <xcb/xcb_icccm.h>
#endif

#ifdef MODERNWM_HAS_LCMS2
#include <lcms2.h>
#endif

#include <regex.h>

#define MODERNWM_MAX_APPS 1024
#define MODERNWM_SLAB_POOL_CAP 4
#define MODERNWM_HUD_HEIGHT 38
#define MODERNWM_HUD_MARGIN_X 10
#define MODERNWM_HUD_MARGIN_Y 8
#define MODERNWM_HUD_RADIUS 10
#define MODERNWM_HUD_RESERVED_H (MODERNWM_HUD_HEIGHT + MODERNWM_HUD_MARGIN_Y + 4)
#define MODERNWM_XP_MENU_W 464
#define MODERNWM_XP_MENU_H 444
#define MODERNWM_LAUNCHER_W 576
#define MODERNWM_LAUNCHER_H 456

enum modernwm_drag_mode {
  MODERNWM_DRAG_NONE = 0,
  MODERNWM_DRAG_MOVE_WINDOW,
  MODERNWM_DRAG_RESIZE_WINDOW,
};

enum modernwm_tiling_layout {
  MODERNWM_LAYOUT_DWINDLE = 0,
  MODERNWM_LAYOUT_FIBONACCI,
  MODERNWM_LAYOUT_MASTER,
  MODERNWM_LAYOUT_CENTERED_MASTER,
  MODERNWM_LAYOUT_COLUMNS,
  MODERNWM_LAYOUT_MONOCLE,
  MODERNWM_LAYOUT_FLOAT,
};

enum modernwm_border_style {
  MODERNWM_BORDER_DUAL_DIAGONAL = 0,
  MODERNWM_BORDER_DUAL_SPLIT,
  MODERNWM_BORDER_SOLID,
  MODERNWM_BORDER_BEVEL,
  MODERNWM_BORDER_CHROMATIC_RING,
  MODERNWM_BORDER_CHROMATIC_GRADIENT,
  MODERNWM_BORDER_NEON_GLOW,
  MODERNWM_BORDER_DOUBLE_FRAME,
};

#define MODERNWM_MAX_WINDOW_RULES 32
#define MODERNWM_MAX_OUTPUT_CONFIGS 16

/* Client-object caps (audit F6): bound memory/fd exhaustion from a single
 * misbehaving or hostile client, and overall compositor state. Per-client
 * counts are by client pid (XWayland: the surface's X-client pid); surfaces
 * beyond a cap are refused and destroyed at creation time. The global caps
 * generously exceed any realistic desktop session (a few hundred windows). */
#define MODERNWM_MAX_TOPLEVELS_PER_CLIENT 64
#define MODERNWM_MAX_LAYER_SURFACES_PER_CLIENT 32
#define MODERNWM_MAX_WINDOWS_GLOBAL 1024
#define MODERNWM_MAX_LAYER_SURFACES_GLOBAL 256

struct modernwm_output_config {
  char name[64];
  bool enabled;
  bool has_enabled;
  int width;
  int height;
  int refresh_mhz;
  bool has_mode;
  float scale;
  bool has_scale;
  int x;
  int y;
  bool has_pos;
  enum wl_output_transform transform;
  bool has_transform;
  bool vrr;
  bool has_vrr;
  char icc_profile[512];
};

#define MODERNWM_MAX_RULE_TOKENS 8

struct modernwm_window_rule {
  char match[128];
  int blur;        /* -1 = inherit, 0 = off, 1 = on */
  int glassmorph;  /* -1 = inherit, 0 = off, 1 = on */
  double opacity;  /* < 0.0 = inherit, else 0.30..1.00 */
  int rounding;    /* < 0 = inherit, else 0..24 */
  int border_size; /* < 0 = inherit, else 0..6 */
  int shadow;      /* -1 = inherit, 0 = off, 1 = on */
  regex_t regex_patterns[MODERNWM_MAX_RULE_TOKENS];
  bool regex_valid[MODERNWM_MAX_RULE_TOKENS];
  char regex_literals[MODERNWM_MAX_RULE_TOKENS][64];
  int regex_count;
};

struct modernwm_window;

struct modernwm_tile_rect {
  struct modernwm_window *window;
  int x;
  int y;
  int w;
  int h;
  bool focused;
  bool hovered;
  bool floating;
  bool blur_enabled;
  bool glass_enabled;
  int rounding;
  int border_size;
  bool shadow_enabled;
  double opacity;
  bool sandboxed;
  MwmSandboxMode sandbox_mode;
};

struct modernwm_keybind_spec {
  uint32_t mods;
  xkb_keysym_t sym;
  bool valid;
};

struct modernwm_app_entry {
  char name[96];
  char exec[512];
  char generic[64];
  char icon_name[128];
  uint32_t icon_argb[24 * 24];
  bool has_icon;
  bool icon_tried;
  bool terminal;
};

#define MODERNWM_MAX_CPU_CORES 64

struct modernwm_sys_metrics {
  uint64_t prev_cpu_total;
  uint64_t prev_cpu_idle;
  uint64_t prev_core_total[MODERNWM_MAX_CPU_CORES];
  uint64_t prev_core_idle[MODERNWM_MAX_CPU_CORES];
  int core_pct[MODERNWM_MAX_CPU_CORES];
  int core_mhz[MODERNWM_MAX_CPU_CORES];
  int cpu_core_count;
  int cpu_avg_mhz;
  int cpu_temp_c;
  double load_avg_1;
  int cpu_pct;
  int gpu_pct;
  bool has_gpu;
  char gpu_vendor_name[32];
  int gpu_sclk_mhz;
  int gpu_temp_c;
  int gpu_power_dw;
  unsigned long long gpu_vram_used_mb;
  unsigned long long gpu_vram_total_mb;
  double mem_used_gb;
  double mem_total_gb;
  double mem_swap_used_gb;
  double mem_swap_total_gb;
  int bat_pct;
  bool has_battery;
  bool bat_charging;
  int bat_power_dw;
  int bat_rem_min;
  bool net_up;
  bool net_is_wifi;
  int net_signal_pct;
  int net_signal_dbm;
  int net_speed_mbps;
  char net_iface[24];
  char net_ipv4[32];
  char net_ssid[48];
  bool bt_present;
  bool bt_powered;
  int vol_pct;
  bool vol_muted;
  bool has_vol;
  char media_title[64];
  bool media_playing;
  double uptime_sec;
  char clock_str[16];
  long long last_poll_ms;
  long long last_vol_poll_ms;
  long long last_media_poll_ms;
  long long last_gpu_poll_ms;
  long long last_net_probe_ms;
  unsigned long long gpu_sclk_min_hz;
  unsigned long long gpu_sclk_max_hz;
};

struct modernwm_slab_pool {
  uint32_t *slabs[MODERNWM_SLAB_POOL_CAP];
  int count;
  int width;
  int height;
};

struct modernwm_canvas_buffer {
  struct wlr_buffer base;
  uint32_t *pixels;
  int width;
  int height;
  size_t stride;
  struct modernwm_slab_pool *pool;
};

#define MODERNWM_MAX_SANDBOX_PIDS 32

struct modernwm_workspace {
  char id[32];
  char name[32];
  int index;
  MwmSandboxPolicy sandbox;
  char sandbox_sock_path[256];
  int sandbox_listen_fd;
  int sandbox_close_fd;
  struct wl_event_source *sandbox_listen_src;
  pid_t sandbox_pids[MODERNWM_MAX_SANDBOX_PIDS];
  int sandbox_pid_count;
  struct modernwm_server *server;
};

struct modernwm_server;
struct modernwm_layer_surface;
struct modernwm_decoration;

struct modernwm_sandbox_client {
  struct wl_list link;
  struct modernwm_server *server;
  struct wl_client *client;
  struct wl_listener destroy;
  int ws_idx;
};
struct wlr_xdg_toplevel_decoration_v1;
struct wlr_xdg_output_manager_v1;
struct wlr_output_manager_v1;
struct wlr_idle_notifier_v1;
struct wlr_idle_inhibit_manager_v1;
struct wlr_xdg_wm_dialog_v1;
struct wlr_relative_pointer_manager_v1;
struct wlr_xdg_foreign_registry;
struct wlr_session_lock_manager_v1;
struct wlr_session_lock_v1;
struct wlr_session_lock_surface_v1;
struct wlr_layer_shell_v1;
struct wlr_layer_surface_v1;
struct wlr_scene_layer_surface_v1;

struct modernwm_lock_surface {
  struct wl_list link;
  struct modernwm_server *server;
  struct wlr_session_lock_surface_v1 *lock_surface;
  struct wlr_scene_tree *scene_tree;
  struct wl_listener destroy;
};

/* Managed toplevel window (XDG or XWayland) */
struct modernwm_window {
  struct wl_list link;
  struct modernwm_server *server;
  struct wlr_xdg_toplevel *xdg_toplevel;
  struct wlr_xdg_toplevel_decoration_v1 *xdg_deco;
  struct modernwm_decoration *deco;
  bool deco_mode_sent;
  struct wlr_scene_tree *scene_tree;
  struct wlr_scene_tree *xdg_scene_tree;
  /* Mirrors scene_tree inside popup_tree so xdg popups stack above all windows */
  struct wlr_scene_tree *popup_anchor;

  bool is_xwayland;
  bool is_override_redirect;
#ifdef MODERNWM_HAS_XWAYLAND
  struct wlr_xwayland_surface *xwayland_surface;
  struct wlr_scene_tree *xsurface_scene_tree;
  struct wl_listener xsurface_tree_destroy;
  bool xsurface_listeners_attached;
  bool xsurface_tree_listener_attached;
  struct wl_listener associate;
  struct wl_listener dissociate;
  struct wl_listener request_configure;
  struct wl_listener request_fullscreen;
  struct wl_listener request_activate;
  struct wl_listener set_title;
  struct wl_listener set_class;
#endif

  struct wl_listener map;
  struct wl_listener unmap;
  struct wl_listener commit;
  struct wl_listener destroy;
  struct wl_listener request_move;
  struct wl_listener request_resize;
  struct wl_listener xdg_request_maximize;
  struct wl_listener xdg_request_fullscreen;
  struct wl_listener xdg_set_title;
  struct wl_listener xdg_set_app_id;

  bool mapped;
  char title[64];
  int workspace_idx;
  bool is_floating;
  struct wlr_box float_box;
  int tile_x;
  int tile_y;
  int tile_w;
  int tile_h;
  bool has_tile_rect;
  int last_cfg_x;
  int last_cfg_y;
  int last_cfg_w;
  int last_cfg_h;
  bool last_cfg_tiled;
  bool has_cfg;
  bool last_clip_active;
  struct wlr_box last_clip_box;
  bool tx_has_pending;
  bool tx_pending_enabled;
  int tx_x;
  int tx_y;
  int tx_w;
  int tx_h;
  bool tx_focused;
  bool tx_floating;
  uint32_t tx_configure_serial;
  bool tx_waiting_ack;
  bool tx_frame_done_sent;
  int tx_orig_w;
  int tx_orig_h;
  bool is_sandboxed;
  /* True only when the window is attributed to a ModernWM msandbox domain
   * (our sandbox socket / a "ws-N" security-context instance). External
   * sandboxes (Flatpak, unknown bwrap-style) set is_sandboxed for trust and
   * clipboard isolation, but ModernWM does not own their workspace: they
   * must stay movable and must not be killed with a workspace sandbox. */
  bool sandbox_managed;
  int sandbox_ws_idx;
  char sandbox_engine[48];
  char sandbox_instance[64];
  pid_t pid;

  /* Decoration-rule match memo (audit F6): bitmask of deco_rules indices
   * matching this window for the cached (app_id, title) strings below.
   * Valid only while fx_cache_gen == server->deco_rules_gen; titles are
   * client-controlled and change often, so an exact string-keyed memo --
   * not a bare hash -- avoids both regexec cost per commit and false hits.
   * Windows whose strings do not fit are never cached. */
  uint32_t fx_rules_mask;
  uint32_t fx_cache_gen;
  bool fx_cache_valid;
  char fx_cache_app_id[128];
  char fx_cache_title_str[128]; /* window_title_str() (fallback applied separately) */
  char fx_cache_wtitle[64];     /* window->title, the other title match subject */
};

struct modernwm_popup {
  struct modernwm_server *server;
  struct wlr_xdg_popup *xdg_popup;
  struct wl_listener commit;
  struct wl_listener destroy;
};

struct modernwm_layer_surface {
  struct wl_list link;
  struct modernwm_server *server;
  struct wlr_layer_surface_v1 *layer_surface;
  struct wlr_scene_layer_surface_v1 *scene_layer;
  bool mapped;
  pid_t pid; /* owning client pid, for per-client caps (audit F6) */

  struct wl_listener map;
  struct wl_listener unmap;
  struct wl_listener commit;
  struct wl_listener destroy;
  struct wl_listener new_popup;
};

struct modernwm_output {
  struct wl_list link;
  struct modernwm_server *server;
  struct wlr_output *wlr_output;
  struct wlr_scene_output *scene_output;
  struct wlr_box geometry;
  struct wlr_box usable_area;
  float scale;
  bool gamma_lut_changed;

  struct wl_listener frame;
  struct wl_listener request_state;
  struct wl_listener commit;
  struct wl_listener destroy;
};

struct modernwm_keyboard {
  struct wl_list link;
  struct modernwm_server *server;
  struct wlr_keyboard *wlr_keyboard;

  struct wl_listener modifiers;
  struct wl_listener key;
  struct wl_listener destroy;
};

struct modernwm_switch {
  struct wl_list link;
  struct modernwm_server *server;
  struct wlr_switch *wlr_switch;

  struct wl_listener toggle;
  struct wl_listener destroy;
};

struct modernwm_server {
  struct wl_display *wl_display;
  struct wl_event_loop *event_loop;
  struct wlr_session *session;
  struct wlr_backend *backend;
  struct wlr_renderer *renderer;
  struct wlr_allocator *allocator;
  struct wlr_scene *scene;
  struct wlr_scene_output_layout *scene_layout;
  struct wlr_output_layout *output_layout;
  struct wlr_xdg_output_manager_v1 *xdg_output_mgr;
  struct wlr_output_manager_v1 *output_manager;
  struct wl_listener output_mgr_apply;
  struct wl_listener output_mgr_test;
  bool updating_output_mgr;
  struct wlr_idle_notifier_v1 *idle_notifier;
  struct wlr_idle_inhibit_manager_v1 *idle_inhibit_mgr;
  struct wl_listener new_idle_inhibitor;
  int idle_inhibitor_count;
  int idle_lock_timeout_sec; /* 0 = disabled; default 600s */
  bool idle_respect_inhibitors;
  bool idle_lock_on_lid_close;
  char lock_command[128];
  long long last_activity_ms;
  bool idle_lock_triggered;
  struct wlr_xdg_wm_dialog_v1 *xdg_dialog_mgr;
  struct wl_listener new_xdg_dialog;
  struct wlr_relative_pointer_manager_v1 *relative_pointer_mgr;
  struct wlr_xdg_foreign_registry *xdg_foreign_registry;
  struct wlr_gamma_control_manager_v1 *gamma_control_mgr;
  struct wl_listener set_gamma;
  struct wlr_virtual_pointer_manager_v1 *virtual_pointer_mgr;
  struct wl_listener new_virtual_pointer;
  struct wlr_virtual_keyboard_manager_v1 *virtual_keyboard_mgr;
  struct wl_listener new_virtual_keyboard;
  struct wlr_security_context_manager_v1 *security_context_mgr;
  struct wlr_tearing_control_manager_v1 *tearing_control_mgr;
  struct wlr_drm_lease_v1_manager *drm_lease_mgr;
  struct wl_listener drm_lease_request;
  struct wlr_transient_seat_manager_v1 *transient_seat_mgr;
  struct wl_listener transient_seat_create;
  uint32_t transient_seat_seq;
  pid_t polkit_agent_pid;
  char polkit_agent_path[256];
  long long polkit_next_retry_ms;
  int polkit_restart_count;
  struct wlr_session_lock_manager_v1 *session_lock_mgr;
  struct wl_listener new_session_lock;
  struct wlr_session_lock_v1 *active_session_lock;
  struct wl_listener lock_new_surface;
  struct wl_listener lock_unlock;
  struct wl_listener lock_destroy;
  bool lock_unlocked;
  bool session_locked;
  long long last_lock_spawn_ms;
  struct wl_list lock_surfaces;
  struct modernwm_lock_surface *focused_lock_surface;
  struct wl_listener output_layout_change;
  struct wlr_box layout_box;

  struct wlr_scene_tree *bg_tree;
  struct wlr_scene_tree *layer_trees[4];
  struct wlr_scene_tree *windows_tree;
  struct wlr_scene_tree *win_border_tree;
  struct wlr_scene_tree *popup_tree;
  struct wlr_scene_tree *hud_tree;
  struct wlr_scene_tree *drag_icon_tree;
  struct wlr_scene_tree *lock_tree;
  struct wlr_scene_rect *lock_bg_rect;
  struct wlr_box usable_area;

  struct modernwm_output_config output_configs[MODERNWM_MAX_OUTPUT_CONFIGS];
  int output_config_count;

  struct wlr_scene_rect *backdrop_rect;
  struct wlr_scene_buffer *wallpaper_scene_buf;
  struct wlr_scene_buffer *win_fx_scene_buf;
  struct wlr_scene_buffer *win_border_scene_buf;
  struct wlr_scene_buffer *hud_scene_buf;
  struct wlr_scene_buffer *tooltip_scene_buf;
  struct wlr_scene_buffer *menu_scene_buf;
  struct wlr_scene_buffer *launcher_scene_buf;
  struct modernwm_slab_pool wallpaper_pool;
  struct modernwm_slab_pool win_fx_pool;
  struct modernwm_slab_pool win_border_pool;
  struct modernwm_slab_pool hud_pool;
  struct modernwm_slab_pool tooltip_pool;
  struct modernwm_slab_pool menu_pool;
  struct modernwm_slab_pool launcher_pool;

  /* Built-in Wallpaper Setter state & decoded pixel caches */
  char wallpaper_path[512];
  ModernwmWallpaperMode wallpaper_mode;
  uint32_t wallpaper_color; /* 0 = inherit pal_void */
  char wallpaper_loaded_path[512];
  uint32_t *wallpaper_src_pixels;
  int wallpaper_src_w;
  int wallpaper_src_h;
  bool wallpaper_src_valid;
  uint32_t *wallpaper_out_pixels;
  int wallpaper_out_w;
  int wallpaper_out_h;
  bool wallpaper_dirty;
  int wallpaper_last_w;
  int wallpaper_last_h;

  /* Dirty tracking & reusable scratch buffers */
  bool hud_dirty;
  bool win_fx_dirty;
  int win_fx_last_w;
  int win_fx_last_h;
  struct wlr_box last_backdrop_box;
  long long last_anim_ms;
  long long last_win_fx_render_ms;
  long long last_polkit_poll_ms;
  long long last_gpu_sysfs_ms;
  long long last_bright_notify_ms;
  void *metric_probes[3];
  uint32_t *win_fx_qbuf;
  uint32_t *win_fx_qtmp;
  int win_fx_qw;
  int win_fx_qh;
  uint64_t wallpaper_blur_gen;
  uint64_t win_fx_blur_gen;
  int win_fx_blur_size;
  int win_fx_blur_passes;

  /* Commit-synchronized layout transaction (eliminates window spawn/close tearing) */
  bool layout_tx_active;
  long long layout_tx_start_ms;
  long long layout_tx_deadline_ms;
  struct wl_event_source *layout_tx_timer;

  struct modernwm_tile_rect visible_tiles[64];
  int visible_tile_count;

  /* System menu command (default: "mmenu" or built-in "xp-tray") */
  char system_menu_cmd[256];

  struct wlr_compositor *wlr_compositor;
  struct wlr_xdg_shell *xdg_shell;
  struct wl_listener new_xdg_toplevel;
  struct wl_listener new_xdg_popup;
  struct wlr_xdg_decoration_manager_v1 *xdg_decoration_mgr;
  struct wl_listener new_xdg_decoration;
  struct wlr_xdg_activation_v1 *xdg_activation;
  struct wl_listener request_activate;
  struct wlr_layer_shell_v1 *layer_shell;
  struct wl_listener new_layer_surface;
  struct wl_list layer_surfaces;
  struct modernwm_layer_surface *focused_layer;
  bool external_mbar_mapped;
#ifdef MODERNWM_HAS_XWAYLAND
  struct wlr_xwayland *xwayland;
  struct wl_listener xwayland_ready;
  struct wl_listener new_xwayland_surface;
#ifdef MODERNWM_HAS_XCB_WM
  xcb_connection_t *xcb_conn;
  xcb_ewmh_connection_t ewmh;
  bool ewmh_ready;
#endif
#endif
  struct wl_list windows;

  /* Rendering, DRM Escape Hatches & Color Management ([renderer] + lcms2) */
  bool standalone_session;
  char renderer_backend[16];
  char detected_renderer[32];
  char drm_devices[256];
  bool drm_no_modifiers;
  bool drm_no_atomic;
  bool allow_software;
  bool allow_no_devices;
  char icc_profile_path[512];
  char icc_profile_name[128];
#ifdef MODERNWM_HAS_LCMS2
  cmsHPROFILE lcms_srgb_profile;
  cmsHPROFILE lcms_display_profile;
  cmsHTRANSFORM lcms_transform;
#endif

  /* Cursor & XWayland DPI synchronization */
  char cursor_theme[64];
  int cursor_size;
  int last_xft_dpi;
  char last_xft_rgba[16];

  /* UNIX Domain Socket IPC */
  int ipc_fd;
  struct wl_event_source *ipc_event;
  char ipc_sock_path[256];
  /* Per-session IPC auth token (audit F4): 128-bit random, generated at
   * startup and held in ipc_token_path (0600 sibling of the socket). Empty
   * means IPC failed closed (no socket bound). Zeroed on cleanup. */
  char ipc_token[MWM_IPC_TOKEN_HEX_LEN + 1];
  char ipc_token_path[256];

  struct wlr_cursor *cursor;
  struct wlr_xcursor_manager *cursor_mgr;
  struct wlr_cursor_shape_manager_v1 *cursor_shape_mgr;
  struct wl_listener request_set_cursor_shape;
  struct wl_listener cursor_motion;
  struct wl_listener cursor_motion_absolute;
  struct wl_listener cursor_button;
  struct wl_listener cursor_axis;
  struct wl_listener cursor_frame;

  struct wlr_seat *seat;
  struct wl_listener new_input;
  struct wl_listener request_cursor;
  struct wl_listener request_set_selection;
  struct wl_listener request_set_primary_selection;
  struct wl_listener request_start_drag;
  struct wl_listener start_drag;
  struct wl_list keyboards;
  struct wl_list switches;

  struct wl_listener new_output;
  struct wl_list outputs;

  struct wl_event_source *anim_timer;
  struct wl_event_source *usr2_event;
  struct wl_event_source *sigint_event;
  struct wl_event_source *sigterm_event;
  uint64_t tick;

  /* Workspaces & Sandbox Isolation */
  struct modernwm_workspace workspaces[MODERNWM_MAX_WORKSPACES];
  int workspace_count;
  int active_workspace_idx;
  struct wl_list sandbox_clients;
  int clip_owner_ws;
  int primary_owner_ws;
  bool allow_oneway_paste_once;

  struct modernwm_window *focused_window;

  /* Status Bar configuration */
  bool status_bar_enabled;
  bool status_bar_floating;
  bool status_bar_bottom;
  bool status_bar_show_workspaces;
  bool status_bar_show_clock;
  bool status_bar_show_layout;
  bool status_bar_show_cfg;
  bool status_bar_show_cpu_mem;
  bool status_bar_show_gpu;
  bool status_bar_show_battery;
  bool status_bar_show_network;
  bool status_bar_show_bluetooth;
  bool status_bar_show_volume;
  bool status_bar_show_media;

  /* Window Decorations & Per-App Rules ([decoration]) */
  int deco_rounding;
  bool deco_blur;
  int deco_blur_size;
  int deco_blur_passes;
  int deco_border_size;
  enum modernwm_border_style deco_border_style;
  int deco_border_angle; /* 0..360 degrees for gradient & chromatic phase */
  uint32_t deco_border_color_a;
  uint32_t deco_border_color_b;
  uint32_t deco_border_inactive_color;
  double deco_active_opacity;
  bool deco_dim_inactive;
  bool deco_shadow;
  struct modernwm_window_rule deco_rules[MODERNWM_MAX_WINDOW_RULES];
  int deco_rule_count;
  uint32_t deco_rules_gen; /* bumped by free_deco_rules(); invalidates fx memos */

  /* Custom Built-in Autotiler ([tiling]) */
  bool autotile_enabled;
  enum modernwm_tiling_layout tiling_layout;
  int gaps_in;
  int gaps_out;
  double master_ratio;
  double spiral_ratio;
  bool smart_gaps;
  bool monocle_fullscreen;

  /* Active DE Color Palette ([palette]) */
  uint32_t pal_void;
  uint32_t pal_surface;
  uint32_t pal_panel;
  uint32_t pal_border;
  uint32_t pal_accent;
  uint32_t pal_secondary;
  uint32_t pal_text;
  uint32_t pal_muted;

  /* Configurable Keybinds ([keybinds]) */
  struct modernwm_keybind_spec kb_terminal;
  struct modernwm_keybind_spec kb_browser;
  struct modernwm_keybind_spec kb_file_manager;
  struct modernwm_keybind_spec kb_launcher;
  struct modernwm_keybind_spec kb_system_menu;
  struct modernwm_keybind_spec kb_config_tui;
  struct modernwm_keybind_spec kb_kill_active;
  struct modernwm_keybind_spec kb_cycle_layout;
  struct modernwm_keybind_spec kb_toggle_floating;
  struct modernwm_keybind_spec kb_fullscreen;
  struct modernwm_keybind_spec kb_lock_screen;
  struct modernwm_keybind_spec kb_toggle_sandbox;
  struct modernwm_keybind_spec kb_reload;
  struct modernwm_keybind_spec kb_exit;
  char polkit_agent_cmd[256];
  char secret_service_cmd[256];
  bool keyring_lock_with_mlock;

  /* Preferred default applications ([default_apps]) — empty = PATH detection */
  char default_terminal[64];
  char default_browser[64];
  char default_file_manager[64];

#define MODERNWM_MAX_CUSTOM_BINDS 64
  struct {
    char combo[64];
    char command[256];
    struct modernwm_keybind_spec spec;
  } custom_binds[MODERNWM_MAX_CUSTOM_BINDS];
  int custom_bind_count;

  /* Built-in Start Menu Tray & Application Launcher state */
  bool sys_menu_open;
  bool menu_dirty;
  int sys_menu_selected;
  int sys_menu_hover;
  bool launcher_open;
  bool launcher_dirty;
  char launcher_query[128];
  int launcher_selected;
  int launcher_scroll;
  int launcher_hover;
  struct modernwm_app_entry launcher_apps[MODERNWM_MAX_APPS];
  int launcher_app_count;

  struct modernwm_sys_metrics metrics;
  long long hud_last_render_sec;
  int hud_hover_action;
  int hud_hover_arg;
  bool tooltip_dirty;
  long long tooltip_last_render_ms;
  bool clock_popup_pinned;

  enum modernwm_drag_mode drag_mode;
  struct modernwm_window *grabbed_window;
  struct modernwm_window *hovered_window;
  double grab_x;
  double grab_y;
  struct wlr_box grab_geobox;
  uint32_t resize_edges;
};

static inline int modernwm_hud_margin_x(const struct modernwm_server *s) {
  return (!s || s->status_bar_floating) ? MODERNWM_HUD_MARGIN_X : 0;
}

static inline int modernwm_hud_margin_y(const struct modernwm_server *s) {
  return (!s || s->status_bar_floating) ? MODERNWM_HUD_MARGIN_Y : 0;
}

static inline int modernwm_hud_reserved_h(const struct modernwm_server *s) {
  return (!s || s->status_bar_floating)
             ? (MODERNWM_HUD_HEIGHT + MODERNWM_HUD_MARGIN_Y + 4)
             : (MODERNWM_HUD_HEIGHT + 2);
}

static inline int modernwm_hud_bar_x(const struct modernwm_server *s, int out_w) {
  int mx = modernwm_hud_margin_x(s);
  if (mx <= 0 || out_w <= 0) return 0;
  return ((out_w - 2 * mx) >= 240) ? mx : 0;
}

static inline int modernwm_hud_bar_w(const struct modernwm_server *s, int out_w) {
  int mx = modernwm_hud_margin_x(s);
  if (mx <= 0 || out_w <= 0) return out_w;
  return ((out_w - 2 * mx) >= 240) ? (out_w - 2 * mx) : out_w;
}

#endif
