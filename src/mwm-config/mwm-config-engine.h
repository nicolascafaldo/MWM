#ifndef MWM_CONFIG_ENGINE_H
#define MWM_CONFIG_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define MAX_RULES 64
#define MAX_CUSTOM_KEYBINDS 64
#define MAX_WIDGETS 1024

typedef struct {
  int r, g, b;
} Rgb;

typedef struct {
  const char *id;
  const char *name;
  Rgb void_bg;
  Rgb surface_bg;
  Rgb panel_bg;
  Rgb border;
  Rgb accent;
  Rgb sec;
  Rgb text;
  Rgb muted;
  Rgb star_core;
  Rgb ok;
  Rgb danger;
} MwmPalette;

extern const MwmPalette PALETTES[];
extern const int PALETTE_COUNT;

/* ModernWM configuration section tabs */
extern const char *TABS[];
extern const char *TAB_LABELS[];
extern const int TAB_COUNT;

typedef enum {
  TRI_INHERIT = 0,
  TRI_ON = 1,
  TRI_OFF = 2,
} TriState;

typedef struct {
  char match[128];
  TriState blur;
  TriState glassmorph;
  bool has_opacity;
  double opacity;
  bool has_rounding;
  int rounding;
  bool has_border;
  int border;
  TriState shadow;
} DecoRule;

typedef struct {
  char combo[64];
  char command[256];
} CustomKeybind;

typedef struct {
  /* [wallpaper] */
  char wallpaper_path[512];
  char wallpaper_mode[16];
  char wallpaper_color[16];

  /* [workspaces] */
  int workspace_count;

  /* [renderer] */
  char renderer_backend[16];
  char icc_profile[256];
  char drm_devices[128];
  bool drm_no_modifiers;
  bool drm_no_atomic;
  bool allow_software;
  bool allow_no_devices;
  char cursor_theme[64];
  int cursor_size;

  /* [decoration] */
  int rounding;
  bool blur;
  int blur_size;
  int blur_passes;
  int border_size;
  int border_angle;
  char border_style[28];
  char border_color_a[16];
  char border_color_b[16];
  char border_inactive_color[16];
  double active_opacity;
  bool dim_inactive;
  bool shadow;
  DecoRule rules[MAX_RULES];
  int rule_count;

  /* [tiling] */
  bool tiling_enabled;
  char tiling_layout[24];
  int gaps_in;
  int gaps_out;
  double master_ratio;
  double spiral_ratio;
  bool smart_gaps;

  /* [palette] */
  char palette_preset[32];
  char pal_void_bg[16];
  char pal_surface_bg[16];
  char pal_panel_bg[16];
  char pal_border_color[16];
  char pal_accent_color[16];
  char pal_secondary_color[16];
  char pal_text_color[16];
  char pal_muted_color[16];

  /* [status_bar] */
  bool bar_enabled;
  bool bar_floating;
  char bar_position[16];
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
  bool show_media;

  /* [menu] (legacy alias: [stable_black_hole]) */
  char menu_command[64];

  /* [idle] */
  int idle_lock_timeout;
  bool idle_respect_inhibitors;
  bool idle_lock_on_lid_close;
  char lock_command[128];

  /* [lock] */
  char lock_wallpaper_path[512];
  int lock_blur_radius;
  double lock_dim_opacity;
  bool lock_show_clock;
  bool lock_clock_24h;
  bool lock_show_date;
  bool lock_show_user;

  /* [session] */
  char polkit_agent[256];
  char secret_service[256];
  bool keyring_lock_with_mlock;

  /* [sandbox] */
  char sandbox_ws_modes[9][16];
  bool sandbox_net;
  bool sandbox_gpu;
  bool sandbox_audio;
  char sandbox_clipboard[16];

  /* [keybinds] */
  char kb_terminal[48];
  char kb_browser[48];
  char kb_file_manager[48];
  char kb_launcher[48];
  char kb_system_menu[48];
  char kb_config_tui[48];
  char kb_kill_active[48];
  char kb_cycle_layout[48];
  char kb_toggle_floating[48];
  char kb_fullscreen[48];
  char kb_lock_screen[48];
  char kb_toggle_sandbox[48];
  char kb_reload_config[48];
  char kb_exit_compositor[48];
  CustomKeybind custom_keybinds[MAX_CUSTOM_KEYBINDS];
  int custom_keybind_count;

  /* [default_apps] — preferred applications launched by Alt+Return, Alt+W, etc.
   * When empty, the compositor falls back to PATH detection (foot, firefox, …). */
  char default_terminal[64];
  char default_browser[64];
  char default_file_manager[64];

  /* Preserved [outputs] & [includes] raw lines (dynamically sized) */
  char **outputs_lines;
  int outputs_line_count;
  int outputs_line_cap;
  char **includes_lines;
  int includes_line_count;
  int includes_line_cap;

  /* per-section unknown keys re-emitted inside their section on save */
  struct { char section[64]; char *raw; } *preserved_keys;
  int preserved_key_count;
  int preserved_key_cap;

  /* preserved unknown content re-emitted on save: comments + unknown sections */
  char *preserved_extra;
  size_t preserved_extra_len;
  size_t preserved_extra_cap;
} ModernwmConfigState;

/* Shared utility & config API (implemented in mwm-config-engine.c) */
void mwm_cfg_safe_copy(char *dst, size_t cap, const char *src);
char *mwm_cfg_trim_inplace(char *s);
int mwm_cfg_ci_eq(const char *a, const char *b);
double mwm_cfg_clamp_d(double v, double lo, double hi);
int mwm_cfg_clamp_i(int v, int lo, int hi);
Rgb mwm_cfg_mix_rgb(Rgb a, Rgb b, double t);
void mwm_cfg_rule_init_empty(DecoRule *r);
void mwm_cfg_keybind_init_empty(CustomKeybind *kb);
const char *mwm_cfg_tristate_str(TriState t);
const MwmPalette *mwm_cfg_find_palette(const char *id);
bool mwm_cfg_parse_hex_rgb(const char *raw, Rgb *out);
void mwm_cfg_normalize_hex_opt(const char *raw, char *out, size_t cap, bool allow_empty);
void mwm_cfg_sync_palette_hex_from_preset(ModernwmConfigState *s, const char *preset_id);
bool mwm_cfg_palette_matches_preset(const ModernwmConfigState *s, const MwmPalette *p);
void mwm_cfg_resolve_active_palette(const ModernwmConfigState *s, MwmPalette *out);
void mwm_cfg_resolve_border_rgbs(const ModernwmConfigState *s, const MwmPalette *pal,
                                 bool active, Rgb *out_a, Rgb *out_b);
bool mwm_cfg_load_config(ModernwmConfigState *s, const char *config_path);
void mwm_cfg_free_config(ModernwmConfigState *s);
void mwm_cfg_write_full_config(FILE *fp, const ModernwmConfigState *s);
bool mwm_cfg_save_and_reload(const ModernwmConfigState *s, const char *config_dir,
                             const char *config_path, bool *reloaded_flag,
                             char *status, size_t status_cap);
int mwm_cfg_scanned_wallpaper_count(void);
const char *mwm_cfg_scanned_wallpaper_path(int idx);
void mwm_cfg_rescan_wallpapers(void);
bool mwm_cfg_send_ipc_command(const char *cmd);
/* false if the path contains controls (incl CR/LF) or '"' and so cannot be
 * represented in the quoted set_wallpaper IPC form */
bool mwm_cfg_wallpaper_path_ipc_safe(const char *path);
int mwm_cfg_find_tab_index(const char *name);
bool mwm_cfg_tab_name_valid(const char *name);

/* Wallpaper getter/setter CLI subcommands (--set-wallpaper, --get-wallpaper,
 * --list-wallpapers, ...). Implemented in mwm-config-engine.c; exposed so the
 * Wayland GUI entry point (mwm-config-wayland.c) can route wallpaper flags to it. */
int mwm_cfg_handle_wallpaper_cli(int argc, char **argv);
size_t mwm_cfg_utf8_decode_cp(const char *s, uint32_t *out_cp);
int mwm_cfg_utf8_char_count(const char *s);

#ifdef MODERNWM_HAS_WAYLAND_GUI
/* Runs the native Wayland + PangoCairo ModernWM Configuration GUI window.
 * Returns 0 on clean exit, or -1 if Wayland display connection fails. */
int mwm_cfg_run_wayland_gui(ModernwmConfigState *state, bool existed,
                            const char *config_dir, const char *config_path,
                            int initial_tab);
#endif

#endif /* MWM_CONFIG_ENGINE_H */
