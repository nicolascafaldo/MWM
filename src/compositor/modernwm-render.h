#ifndef MODERNWM_RENDER_H
#define MODERNWM_RENDER_H

#include "modernwm-compositor.h"

enum modernwm_hud_action {
  MODERNWM_HUD_ACT_NONE = 0,
  MODERNWM_HUD_ACT_START_MENU,
  MODERNWM_HUD_ACT_APPS,
  MODERNWM_HUD_ACT_WORKSPACE,
  MODERNWM_HUD_ACT_LAYOUT,
  MODERNWM_HUD_ACT_CPU_MEM,
  MODERNWM_HUD_ACT_GPU,
  MODERNWM_HUD_ACT_NETWORK,
  MODERNWM_HUD_ACT_BLUETOOTH,
  MODERNWM_HUD_ACT_VOLUME,
  MODERNWM_HUD_ACT_BATTERY,
  MODERNWM_HUD_ACT_TUI,
  MODERNWM_HUD_ACT_CLOCK,
  MODERNWM_HUD_ACT_MEDIA,
};

enum modernwm_xp_menu_action {
  MODERNWM_XP_NONE = 0,
  MODERNWM_XP_CLOSE,
  MODERNWM_XP_LAUNCHER,
  MODERNWM_XP_TERMINAL,
  MODERNWM_XP_BROWSER,
  MODERNWM_XP_FILES,
  MODERNWM_XP_TUI,
  MODERNWM_XP_CYCLE_LAYOUT,
  MODERNWM_XP_RELOAD,
  MODERNWM_XP_EXIT,
  MODERNWM_XP_WORKSPACE,
};

void modernwm_render_init(struct modernwm_server *server);
void modernwm_slab_pool_destroy(struct modernwm_slab_pool *pool);
void modernwm_wallpaper_free(struct modernwm_server *server);

void modernwm_render_wallpaper_frame(struct modernwm_server *server, int out_w, int out_h);
void modernwm_render_window_fx(struct modernwm_server *server, int out_x, int out_y, int out_w, int out_h);
void modernwm_render_hud_frame(struct modernwm_server *server, int out_w);
void modernwm_render_hud_tooltip(struct modernwm_server *server,
                               int out_w, int out_h,
                               int *out_tip_x, int *out_tip_y);

bool modernwm_hud_hit_test(struct modernwm_server *server, int out_w, int out_h,
                         double sx, double sy,
                         enum modernwm_hud_action *out_action,
                         int *out_workspace_idx);

void modernwm_render_xp_menu(struct modernwm_server *server);
int modernwm_xp_menu_hover_at(struct modernwm_server *server, int out_w, int out_h,
                            double sx, double sy);
bool modernwm_xp_menu_hit_test(struct modernwm_server *server, int out_w, int out_h,
                             double sx, double sy,
                             enum modernwm_xp_menu_action *out_action,
                             int *out_arg);

void modernwm_render_launcher(struct modernwm_server *server,
                            const int *filtered_indices, int filtered_count);
bool modernwm_launcher_hit_test(struct modernwm_server *server, int out_w, int out_h,
                              double sx, double sy,
                              const int *filtered_indices, int filtered_count,
                              int *out_clicked_app_idx, bool *out_close_btn);

#endif
