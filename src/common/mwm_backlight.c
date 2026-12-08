#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mwm_backlight.h"
#include "modernwm-common.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef MODERNWM_HAS_SYSTEMD
#include <systemd/sd-bus.h>
#endif

int mwm_backlight_pct_from_raw(long current, long max) {
  if (max <= 0) return 0;
  if (current <= 0) return 0;
  if (current >= max) return 100;
  int pct = (int)llround(((double)current * 100.0) / (double)max);
  if (pct < 1) pct = 1;
  if (pct > 100) pct = 100;
  return pct;
}

long mwm_backlight_raw_from_pct(int pct, long max) {
  if (max <= 0) return 0;
  if (pct <= 0) return 0;
  if (pct >= 100) return max;
  long raw = (long)llround(((double)pct / 100.0) * (double)max);
  if (raw < 1) raw = 1;
  if (raw > max) raw = max;
  return raw;
}

long mwm_backlight_step_raw(long current, long max, int delta_pct) {
  if (max <= 0) return 0;
  if (current < 0) current = 0;
  if (current > max) current = max;
  if (delta_pct == 0) return current;

  /* Smooth perceptual gamma curve (gamma = 1.8) so low-brightness steps feel natural */
  double norm = (double)current / (double)max;
  double perc = pow(norm, 1.0 / 1.8) * 100.0;
  double next_perc = perc + (double)delta_pct;
  if (next_perc < 1.0) next_perc = 1.0;
  if (next_perc > 100.0) next_perc = 100.0;

  long target = (long)llround(pow(next_perc / 100.0, 1.8) * (double)max);
  if (delta_pct > 0 && target <= current && current < max) {
    target = current + 1;
  } else if (delta_pct < 0 && target >= current && current > 1) {
    target = current - 1;
  }
  long floor_val = (max >= 100) ? (max / 100) : 1;
  if (floor_val < 1) floor_val = 1;
  if (target < floor_val) target = floor_val;
  if (target > max) target = max;
  return target;
}

static bool read_long_file(const char *path, long *out) {
  if (!path || !out) return false;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[64];
  ssize_t n;
  do {
    n = read(fd, buf, sizeof(buf) - 1);
  } while (n < 0 && errno == EINTR);
  close(fd);
  if (n <= 0) return false;
  buf[n] = '\0';
  char *endp = NULL;
  long v = strtol(buf, &endp, 10);
  if (endp == buf) return false;
  *out = v;
  return true;
}

/* A caller-supplied sysfs root is only trusted when absolute and free of
 * ".." components; relative/traversal roots are refused outright instead
 * of being resolved against whatever the process CWD happens to be. */
static bool backlight_root_valid(const char *root) {
  if (!root || root[0] != '/') return false;
  const char *p = root;
  while (*p) {
    const char *slash = strchr(p, '/');
    size_t clen = slash ? (size_t)(slash - p) : strlen(p);
    if (clen == 2 && p[0] == '.' && p[1] == '.') return false;
    if (!slash) break;
    p = slash + 1;
  }
  return true;
}

static int device_type_priority(const char *sysfs_dir) {
  char p[320];
  int nw = snprintf(p, sizeof(p), "%s/type", sysfs_dir);
  if (nw < 0 || (size_t)nw >= sizeof(p)) return 1; /* unreadable: same as missing */
  int fd = open(p, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 1;
  char buf[32];
  ssize_t n;
  do {
    n = read(fd, buf, sizeof(buf) - 1);
  } while (n < 0 && errno == EINTR);
  close(fd);
  if (n <= 0) return 1;
  buf[n] = '\0';
  if (strncmp(buf, "firmware", 8) == 0) return 3;
  if (strncmp(buf, "raw", 3) == 0) return 2;
  if (strncmp(buf, "platform", 8) == 0) return 1;
  return 0;
}

MwmErr mwm_backlight_probe(const char *sysfs_root, MwmBacklightInfo *out) {
  if (!out) return MWM_ERR_INVALID_ARG;
  memset(out, 0, sizeof(*out));
  const char *root = (sysfs_root && sysfs_root[0]) ? sysfs_root : "/sys/class/backlight";
  if (!backlight_root_valid(root)) return MWM_ERR_INVALID_ARG;
  DIR *dir = opendir(root);
  if (!dir) return MWM_ERR_NOT_FOUND;

  int best_prio = -1;
  long best_max = -1;
  struct dirent *de;
  while ((de = readdir(dir)) != NULL) {
    if (de->d_name[0] == '.') continue;
    /* device[128] is narrower than sysfs_dir[256]: skip (never truncate)
     * a device whose name does not fit, so info->device and
     * info->sysfs_dir always describe the same device. */
    if (strlen(de->d_name) >= sizeof(out->device)) continue;
    char dev_dir[256];
    int nw = snprintf(dev_dir, sizeof(dev_dir), "%s/%s", root, de->d_name);
    if (nw <= 0 || (size_t)nw >= sizeof(dev_dir)) continue;

    char max_p[320], cur_p[320];
    int nm = snprintf(max_p, sizeof(max_p), "%s/max_brightness", dev_dir);
    int nc = snprintf(cur_p, sizeof(cur_p), "%s/brightness", dev_dir);
    if (nm < 0 || (size_t)nm >= sizeof(max_p) ||
        nc < 0 || (size_t)nc >= sizeof(cur_p)) continue;
    long mx = 0, cur = 0;
    if (!read_long_file(max_p, &mx) || mx <= 0) continue;
    if (!read_long_file(cur_p, &cur) || cur < 0) continue;

    int prio = device_type_priority(dev_dir);
    if (prio > best_prio || (prio == best_prio && mx > best_max)) {
      best_prio = prio;
      best_max = mx;
      modernwm_safe_copy(out->device, sizeof(out->device), de->d_name);
      modernwm_safe_copy(out->sysfs_dir, sizeof(out->sysfs_dir), dev_dir);
      out->current = cur;
      out->max = mx;
      out->percent = mwm_backlight_pct_from_raw(cur, mx);
    }
  }
  closedir(dir);
  return (best_prio >= 0) ? MWM_OK : MWM_ERR_NOT_FOUND;
}

static MwmErr write_brightness_value(const MwmBacklightInfo *info, long value) {
  if (value < 0) return MWM_ERR_BOUNDS;
  char cur_p[320];
  int nw = snprintf(cur_p, sizeof(cur_p), "%s/brightness", info->sysfs_dir);
  if (nw < 0 || (size_t)nw >= sizeof(cur_p)) return MWM_ERR_BOUNDS;
  int fd = open(cur_p, O_WRONLY | O_CLOEXEC);
  if (fd >= 0) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "%ld\n", value);
    bool wrote_all = false;
    if (n > 0 && (size_t)n < sizeof(buf)) {
      size_t off = 0;
      while (off < (size_t)n) {
        ssize_t w = write(fd, buf + off, (size_t)n - off);
        if (w < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (w == 0) break;
        off += (size_t)w;
      }
      wrote_all = (off == (size_t)n);
    }
    close(fd);
    if (wrote_all) return MWM_OK;
  }

#ifdef MODERNWM_HAS_SYSTEMD
  /* Privilege-free systemd-logind D-Bus fallback (no video group or setuid needed) */
  if ((unsigned long)value <= (unsigned long)UINT32_MAX) {
    sd_bus *bus = NULL;
    if (sd_bus_open_system(&bus) >= 0 && bus) {
      sd_bus_error err = SD_BUS_ERROR_NULL;
      int r = sd_bus_call_method(
          bus,
          "org.freedesktop.login1",
          "/org/freedesktop/login1/session/auto",
          "org.freedesktop.login1.Session",
          "SetBrightness",
          &err,
          NULL,
          "ssu",
          "backlight",
          info->device,
          (uint32_t)value);
      sd_bus_error_free(&err);
      sd_bus_unref(bus);
      if (r >= 0) return MWM_OK;
    }
  }
#endif
  return MWM_ERR_PERM;
}

MwmErr mwm_backlight_adjust(const char *sysfs_root, int delta_pct, MwmBacklightInfo *out_after) {
  MwmBacklightInfo info;
  MwmErr err = mwm_backlight_probe(sysfs_root, &info);
  if (err != MWM_OK) return err;

  long target = mwm_backlight_step_raw(info.current, info.max, delta_pct);
  err = write_brightness_value(&info, target);
  if (err != MWM_OK) return err;

  info.current = target;
  info.percent = mwm_backlight_pct_from_raw(target, info.max);
  if (out_after) *out_after = info;
  return MWM_OK;
}

MwmErr mwm_backlight_set_pct(const char *sysfs_root, int target_pct, MwmBacklightInfo *out_after) {
  if (target_pct < 1 || target_pct > 100) return MWM_ERR_BOUNDS;
  MwmBacklightInfo info;
  MwmErr err = mwm_backlight_probe(sysfs_root, &info);
  if (err != MWM_OK) return err;

  long target = mwm_backlight_raw_from_pct(target_pct, info.max);
  err = write_brightness_value(&info, target);
  if (err != MWM_OK) return err;

  info.current = target;
  info.percent = mwm_backlight_pct_from_raw(target, info.max);
  if (out_after) *out_after = info;
  return MWM_OK;
}
