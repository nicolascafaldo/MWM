#ifndef MODERNWM_RENDER_H
#define MODERNWM_RENDER_H

#include "modernwm-compositor.h"

void modernwm_render_init(struct modernwm_server *server);
void modernwm_slab_pool_destroy(struct modernwm_slab_pool *pool);
void modernwm_wallpaper_free(struct modernwm_server *server);

void modernwm_render_wallpaper_frame(struct modernwm_server *server, int out_w, int out_h);
void modernwm_render_window_fx(struct modernwm_server *server, int out_x, int out_y, int out_w, int out_h);

#endif
