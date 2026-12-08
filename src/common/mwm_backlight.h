#ifndef MWM_BACKLIGHT_H
#define MWM_BACKLIGHT_H

#include "mwm_error.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
  char device[128];
  char sysfs_dir[256];
  long current;
  long max;
  int percent;
} MwmBacklightInfo;

/* Pure-C11 perceptual logarithmic brightness curve math (replaces brightnessctl).
 * Guarantees monotonic stepping on high-res panels and a safe minimum floor (>= 1%). */
long mwm_backlight_step_raw(long current, long max, int delta_pct);
int mwm_backlight_pct_from_raw(long current, long max);
long mwm_backlight_raw_from_pct(int pct, long max);

/* Discover and read best backlight device under sysfs_root (NULL -> "/sys/class/backlight";
 * a supplied root must be absolute with no ".." components, else MWM_ERR_INVALID_ARG) */
MwmErr mwm_backlight_probe(const char *sysfs_root, MwmBacklightInfo *out);

/* Adjust backlight by delta_pct (e.g. +5 or -5). Tries sysfs direct write first, then
 * privilege-free systemd-logind org.freedesktop.login1.Session.SetBrightness via sd-bus. */
MwmErr mwm_backlight_adjust(const char *sysfs_root, int delta_pct, MwmBacklightInfo *out_after);

/* Set absolute brightness percentage (1..100). */
MwmErr mwm_backlight_set_pct(const char *sysfs_root, int target_pct, MwmBacklightInfo *out_after);

#ifdef __cplusplus
}
#endif

#endif /* MWM_BACKLIGHT_H */
