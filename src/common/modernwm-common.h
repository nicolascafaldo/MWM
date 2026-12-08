#ifndef MODERNWM_COMMON_H
#define MODERNWM_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MODERNWM_VERSION "0.1.0"
#define MODERNWM_MAX_WORKSPACES 9

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  MODERNWM_WALLPAPER_FILL = 0,
  MODERNWM_WALLPAPER_FIT,
  MODERNWM_WALLPAPER_STRETCH,
  MODERNWM_WALLPAPER_CENTER,
  MODERNWM_WALLPAPER_TILE,
  MODERNWM_WALLPAPER_SOLID,
} ModernwmWallpaperMode;

/* Path & Migration Helpers */
bool resolve_home_dir(char *out, size_t cap);
void modernwm_safe_copy(char *dst, size_t cap, const char *src);
bool modernwm_mkdir_p(const char *path);
bool modernwm_write_file_atomic(const char *path, const void *data, size_t len);
void modernwm_get_config_dir(char *out, size_t cap);
void modernwm_get_state_dir(char *out, size_t cap);
void modernwm_get_config_path(char *out, size_t cap);
void modernwm_expand_user_path(const char *raw, char *out, size_t cap);
void modernwm_migrate_legacy_config_if_needed(void);

/* Color & Pure-C11 JSON IPC Helpers */
bool modernwm_parse_hex_rgb(const char *raw, uint8_t *r, uint8_t *g, uint8_t *b);
bool modernwm_parse_hex_argb(const char *raw, uint32_t *out_argb);
bool modernwm_json_extract_str(const char *json, const char *key,
                               char *out, size_t cap);
bool modernwm_json_extract_int(const char *json, const char *key, int *out);

/* Wallpaper Mode & Discovery Helpers */
const char *modernwm_wallpaper_mode_str(ModernwmWallpaperMode mode);
ModernwmWallpaperMode modernwm_parse_wallpaper_mode(const char *str);
int modernwm_scan_wallpapers(char out_paths[][512], int max_out);

#ifdef __cplusplus
}
#endif

#endif /* MODERNWM_COMMON_H */
