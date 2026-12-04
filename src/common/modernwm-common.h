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
  MWM_OK = 0,
  MWM_ERR_INVALID_ARG = -1,
  MWM_ERR_BOUNDS = -2,
  MWM_ERR_PARSE = -3,
  MWM_ERR_IO = -4,
  MWM_ERR_PERM = -5,
  MWM_ERR_NOMEM = -6,
  MWM_ERR_NOT_FOUND = -7,
  MWM_ERR_BUSY = -8,
  MWM_ERR_UNSUPPORTED = -9,
  MWM_ERR_SANDBOX = -10,
  MWM_ERR_AUTH = -11,
} MwmErr;

typedef struct {
  MwmErr code;
  int line;
  char msg[192];
} MwmDiag;

static inline const char *mwm_err_str(MwmErr err) {
  switch (err) {
    case MWM_OK:              return "ok";
    case MWM_ERR_INVALID_ARG: return "invalid-argument";
    case MWM_ERR_BOUNDS:      return "out-of-bounds";
    case MWM_ERR_PARSE:       return "parse-error";
    case MWM_ERR_IO:          return "io-error";
    case MWM_ERR_PERM:        return "permission-denied";
    case MWM_ERR_NOMEM:       return "out-of-memory";
    case MWM_ERR_NOT_FOUND:   return "not-found";
    case MWM_ERR_BUSY:        return "busy";
    case MWM_ERR_UNSUPPORTED: return "unsupported";
    case MWM_ERR_SANDBOX:     return "sandbox-violation";
    case MWM_ERR_AUTH:        return "auth-denied";
  }
  return "unknown-error";
}

typedef enum {
  MODERNWM_WALLPAPER_FILL = 0,
  MODERNWM_WALLPAPER_FIT,
  MODERNWM_WALLPAPER_STRETCH,
  MODERNWM_WALLPAPER_CENTER,
  MODERNWM_WALLPAPER_TILE,
  MODERNWM_WALLPAPER_SOLID,
} ModernwmWallpaperMode;

/* String, Path, SHM & Migration Helpers */
void modernwm_safe_copy(char *dst, size_t cap, const char *src);
char *modernwm_trim_inplace(char *s);
bool modernwm_mkdir_p(const char *path);
bool modernwm_write_file_atomic(const char *path, const void *data, size_t len);
int modernwm_create_shm_file(size_t size);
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
