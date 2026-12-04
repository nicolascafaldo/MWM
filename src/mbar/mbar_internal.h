#ifndef MBAR_INTERNAL_H
#define MBAR_INTERNAL_H

#include <cairo.h>
#include <pango/pangocairo.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "modernwm-common.h"
#include "mwm_ipc_proto.h"
#include "mbar_launcher.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MBAR_HEIGHT 34
#define MBAR_MARGIN_X 10
#define MBAR_MARGIN_Y 6
#define MBAR_MAX_WORKSPACES 16
#define MBAR_MAX_ZONES 32

#define MBAR_MENU_W 464
#define MBAR_MENU_H 444
#define MBAR_MENU_MAX_ZONES 32
#define MBAR_MENU_MAX_WS 9

#define MBAR_LAUNCHER_W 580
#define MBAR_LAUNCHER_H 460
#define MBAR_LAUNCHER_VISIBLE_ROWS 10
#define MBAR_LAUNCHER_ROW_H 32

typedef struct {
  double r, g, b;
} MbarRgb;

typedef enum {
  MBAR_ACT_NONE = 0,
  MBAR_ACT_START_MENU,
  MBAR_ACT_APPS,
  MBAR_ACT_WORKSPACE,
  MBAR_ACT_LAYOUT,
  MBAR_ACT_CPU_MEM,
  MBAR_ACT_GPU,
  MBAR_ACT_NET,
  MBAR_ACT_BT,
  MBAR_ACT_VOL_TOGGLE,
  MBAR_ACT_BRIGHTNESS,
  MBAR_ACT_MEDIA,
  MBAR_ACT_BATTERY,
  MBAR_ACT_CFG,
  MBAR_ACT_CLOCK,
} MbarActionKind;

typedef struct {
  int x, y, w, h;
  MbarActionKind kind;
  int arg;
} MbarHitZone;

typedef struct {
  char name[48];
  int index;
  bool active;
  bool sandboxed;
  bool sandbox_persistent;
} MbarWorkspace;

typedef struct {
  bool floating;
  bool bottom;
  bool enabled;
  bool show_workspaces;
  bool show_clock;
  bool show_layout;
  bool show_cfg;
  bool show_cpu_mem;
  bool show_gpu;
  bool show_battery;
  bool show_network;
  bool show_bluetooth;
  bool show_volume;
  bool show_brightness;
  bool show_media;
  int rounding;
  int border_size;
  int border_angle;
  char border_style[28];

  MbarRgb void_bg;
  MbarRgb surface_bg;
  MbarRgb panel_bg;
  MbarRgb border_col;
  MbarRgb accent;
  MbarRgb sec;
  MbarRgb text;
  MbarRgb muted;
  MbarRgb border_a;
  MbarRgb border_b;
  bool has_border_a;
  bool has_border_b;
} MbarConfig;

typedef struct {
  int cpu_pct;
  double mem_used_gb;
  double mem_total_gb;
  int gpu_pct;
  bool has_gpu;
  bool net_up;
  bool net_is_wifi;
  char net_label[24];
  bool bt_present;
  bool bt_powered;
  int bat_pct;
  bool has_battery;
  bool bat_charging;
  int vol_pct;
  bool vol_muted;
  bool has_vol;
  int bright_pct;
  bool has_brightness;
  bool has_media;
  bool media_playing;
  char media_title[64];
  char layout_label[16];
  char clock_str[32];
  uint64_t prev_cpu_total;
  uint64_t prev_cpu_idle;
} MbarMetrics;

typedef enum {
  MBAR_OV_NONE = 0,
  MBAR_OV_MENU,
  MBAR_OV_LAUNCHER,
} MbarOverlayMode;

typedef enum {
  MBAR_MENU_ACT_NONE = 0,
  MBAR_MENU_ACT_CLOSE,
  MBAR_MENU_ACT_LAUNCHER,
  MBAR_MENU_ACT_TERMINAL,
  MBAR_MENU_ACT_BROWSER,
  MBAR_MENU_ACT_FILES,
  MBAR_MENU_ACT_CONFIG,
  MBAR_MENU_ACT_WALLPAPER,
  MBAR_MENU_ACT_CYCLE_LAYOUT,
  MBAR_MENU_ACT_RELOAD,
  MBAR_MENU_ACT_SWITCH_WS,
  MBAR_MENU_ACT_EXIT,
} MbarMenuActionKind;

typedef struct {
  int x, y, w, h;
  MbarMenuActionKind kind;
  int arg;
  char title[48];
} MbarMenuZone;

typedef struct {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct wl_seat *seat;
  struct wl_pointer *pointer;
  struct wl_keyboard *keyboard;
  struct zwlr_layer_shell_v1 *layer_shell;

  struct xkb_context *xkb_ctx;
  struct xkb_keymap *xkb_keymap;
  struct xkb_state *xkb_state;

  /* Status bar layer surface */
  struct wl_surface *surface;
  struct zwlr_layer_surface_v1 *layer_surface;
  int width;
  int height;
  bool configured;
  bool dirty;

  /* Unified on-demand overlay surface (System Menu OR App Launcher) */
  struct wl_surface *ov_surface;
  struct zwlr_layer_surface_v1 *ov_layer_surface;
  MbarOverlayMode ov_mode;
  bool ov_standalone;
  int ov_w;
  int ov_h;
  bool ov_configured;
  bool ov_dirty;
  int ov_hover_idx;
  MbarMenuZone ov_zones[MBAR_MENU_MAX_ZONES];
  int ov_zone_count;

  /* Graphical launcher state */
  MbarLauncherIndex launcher_idx;
  MbarLauncherMatch launcher_matches[MBAR_LAUNCHER_MAX_APPS];
  int launcher_match_count;
  char launcher_query[MBAR_LAUNCHER_MAX_QUERY];
  int launcher_selected;
  int launcher_scroll;
  int launcher_list_y;
  int launcher_close_x;
  int launcher_close_y;
  int launcher_close_w;
  int launcher_close_h;
  bool launcher_close_hover;

  /* Pointer tracking across bar and overlay surfaces */
  struct wl_surface *ptr_surface;
  double ptr_x;
  double ptr_y;
  int hover_zone;

  /* Local control socket for instant menu/launcher toggles */
  int ctrl_fd;
  char ctrl_sock_path[256];

  bool running;
  MbarConfig cfg;
  MbarMetrics metrics;
  MbarWorkspace workspaces[MBAR_MAX_WORKSPACES];
  int workspace_count;

  MbarHitZone zones[MBAR_MAX_ZONES];
  int zone_count;

  time_t last_metric_sec;
} MbarApp;

/* Shared helpers provided by mbar.c */
bool mbar_ipc_request(const char *cmd, char *reply, size_t cap);
void mbar_poll_ipc_state(MbarApp *app);
bool mbar_has_executable(const char *cmd);
const char *mbar_detect_terminal(void);
void mbar_spawn_argv(char *const argv[]);
void mbar_spawn_in_terminal(char *const inner_argv[]);
bool mbar_ipc_exec_or_fallback(const char *exec_str, char *const fallback_argv[]);
void mbar_rounded_rect_path(cairo_t *cr, double x, double y, double w, double h, double r);
void mbar_draw_styled_box(cairo_t *cr, const MbarConfig *cfg,
                          double x, double y, double w, double h, double r,
                          MbarRgb fill, double fill_alpha,
                          MbarRgb ca, MbarRgb cb, double border_alpha, double bw);
void mbar_draw_shield_icon(cairo_t *cr, double cx, double cy, double sz, MbarRgb col);
PangoFontDescription *mbar_cached_font_desc(const char *font);
void mbar_draw_label(cairo_t *cr, PangoLayout *layout, const char *font,
                     int x, int y, MbarRgb col, const char *txt);
extern const struct wl_buffer_listener g_mbar_buf_listener;

/* Overlay subsystem provided by mbar_overlays.c */
void mbar_overlay_open(MbarApp *app, MbarOverlayMode mode);
void mbar_overlay_toggle(MbarApp *app, MbarOverlayMode mode);
void mbar_overlay_close(MbarApp *app);
void mbar_overlay_render(MbarApp *app);
void mbar_overlay_pointer_motion(MbarApp *app, double x, double y);
void mbar_overlay_pointer_button(MbarApp *app, uint32_t button, uint32_t state);
void mbar_overlay_pointer_axis(MbarApp *app, double dv);
void mbar_overlay_pointer_leave(MbarApp *app);
void mbar_overlay_key(MbarApp *app, uint32_t key, uint32_t state);
void mbar_overlay_cleanup(MbarApp *app);

#endif /* MBAR_INTERNAL_H */
