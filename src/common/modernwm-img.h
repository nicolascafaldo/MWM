#ifndef MODERNWM_IMG_H
#define MODERNWM_IMG_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * First-party C11 image decoder for ModernWM (replaces gdk-pixbuf2 + librsvg2).
 * Supports PNG (via Cairo), JPEG (via libjpeg-turbo), BMP (24/32-bit), and PPM/PGM.
 * Output pixels are straight-alpha ARGB8888 (0xAARRGGBB), allocated with malloc().
 * Caller must free(*out_pixels).
 */
bool modernwm_img_load_argb(const char *path, uint32_t **out_pixels,
                            int *out_w, int *out_h);

/*
 * Decode and bilinearly scale an image to fit or cover dst_w x dst_h.
 * - If preserve_aspect && !cover_crop: output dimensions fit within dst_w x dst_h.
 * - If cover_crop: output dimensions equal dst_w x dst_h (center-cropped cover).
 * - Otherwise: stretched directly to dst_w x dst_h.
 */
bool modernwm_img_load_scaled_argb(const char *path, int dst_w, int dst_h,
                                   bool preserve_aspect, bool cover_crop,
                                   uint32_t **out_pixels,
                                   int *out_w, int *out_h);

#ifdef __cplusplus
}
#endif

#endif /* MODERNWM_IMG_H */
