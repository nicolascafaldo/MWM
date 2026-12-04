#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "modernwm-common.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

void modernwm_safe_copy(char *dst, size_t cap, const char *src) {
  if (!dst || cap == 0) return;
  if (!src) {
    dst[0] = '\0';
    return;
  }
  size_t len = strnlen(src, cap - 1);
  if (len > 0) memmove(dst, src, len);
  dst[len] = '\0';
}

char *modernwm_trim_inplace(char *s) {
  if (!s) return NULL;
  while (*s && isspace((unsigned char)*s)) s++;
  size_t n = strlen(s);
  while (n > 0 && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
  return s;
}

int modernwm_create_shm_file(size_t size) {
  if (size == 0 || size > (256u * 1024u * 1024u)) return -1;
  int fd = -1;
#ifdef __NR_memfd_create
  fd = (int)syscall(__NR_memfd_create, "modernwm-shm", 0x0001U /* MFD_CLOEXEC */);
#endif
  if (fd < 0) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    if (!rt || rt[0] != '/') rt = "/tmp";
    char tmpl[512];
    int nw = snprintf(tmpl, sizeof(tmpl), "%s/modernwm-shm-XXXXXX", rt);
    if (nw < 0 || (size_t)nw >= sizeof(tmpl)) return -1;
    fd = mkstemp(tmpl);
    if (fd >= 0) {
      unlink(tmpl);
      int fl = fcntl(fd, F_GETFD);
      if (fl >= 0) fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
    }
  }
  if (fd < 0) return -1;
  int rc;
  do {
    rc = ftruncate(fd, (off_t)size);
  } while (rc < 0 && errno == EINTR);
  if (rc < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static bool mkdir_one_dir(const char *path) {
  if (mkdir(path, 0755) == 0) return true;
  if (errno == EEXIST) {
    struct stat st;
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode));
  }
  return false;
}

bool modernwm_mkdir_p(const char *path) {
  if (!path || !path[0]) return false;
  char tmp[768];
  size_t raw_len = strnlen(path, sizeof(tmp));
  if (raw_len == 0 || raw_len >= sizeof(tmp)) return false;
  memcpy(tmp, path, raw_len);
  tmp[raw_len] = '\0';

  size_t len = raw_len;
  while (len > 1 && tmp[len - 1] == '/') {
    tmp[--len] = '\0';
  }
  if (len == 1 && tmp[0] == '/') {
    struct stat st;
    return (stat("/", &st) == 0 && S_ISDIR(st.st_mode));
  }

  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      if (!mkdir_one_dir(tmp)) return false;
      *p = '/';
    }
  }
  return mkdir_one_dir(tmp);
}

bool modernwm_write_file_atomic(const char *path, const void *data, size_t len) {
  if (!path || !path[0] || (!data && len > 0)) return false;
  char tmp_path[1024];
  int fd = -1;
  static unsigned int atomic_seq = 0;
  for (int attempt = 0; attempt < 8; attempt++) {
    int nw = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%u",
                      path, (long)getpid(), ++atomic_seq);
    if (nw < 0 || (size_t)nw >= sizeof(tmp_path)) return false;
    fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) break;
    if (errno != EEXIST) return false;
  }
  if (fd < 0) return false;

  FILE *fp = fdopen(fd, "wb");
  if (!fp) {
    close(fd);
    unlink(tmp_path);
    return false;
  }

  bool ok = true;
  if (len > 0 && fwrite(data, 1, len, fp) != len) {
    ok = false;
  }
  if (ok && fflush(fp) != 0) {
    ok = false;
  }
  if (ok && fsync(fileno(fp)) != 0 && errno != EINVAL && errno != EROFS) {
    ok = false;
  }
  if (ferror(fp)) {
    ok = false;
  }
  if (fclose(fp) != 0) {
    ok = false;
  }
  if (!ok) {
    unlink(tmp_path);
    return false;
  }
  if (rename(tmp_path, path) != 0) {
    unlink(tmp_path);
    return false;
  }

  /* Best-effort fsync of parent directory for crash durability */
  char dir_buf[1024];
  const char *slash = strrchr(path, '/');
  const char *dir_path = ".";
  if (slash) {
    size_t dlen = (slash == path) ? 1u : (size_t)(slash - path);
    if (dlen < sizeof(dir_buf)) {
      memcpy(dir_buf, path, dlen);
      dir_buf[dlen] = '\0';
      dir_path = dir_buf;
    }
  }
  int dfd = open(dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dfd >= 0) {
    (void)fsync(dfd);
    close(dfd);
  }
  return true;
}

static bool resolve_home_dir(char *out, size_t cap) {
  if (!out || cap == 0) return false;
  out[0] = '\0';
  const char *home = getenv("HOME");
  if (home && home[0]) {
    modernwm_safe_copy(out, cap, home);
    return true;
  }
  struct passwd pw;
  struct passwd *res = NULL;
  char pwbuf[4096];
  if (getpwuid_r(getuid(), &pw, pwbuf, sizeof(pwbuf), &res) == 0 &&
      res && res->pw_dir && res->pw_dir[0] == '/') {
    modernwm_safe_copy(out, cap, res->pw_dir);
    return true;
  }
  return false;
}

void modernwm_get_config_dir(char *out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  const char *xdg = getenv("XDG_CONFIG_HOME");
  if (xdg && xdg[0] == '/') {
    snprintf(out, cap, "%s/modernwm", xdg);
    return;
  }
  char home[512];
  if (resolve_home_dir(home, sizeof(home))) {
    snprintf(out, cap, "%s/.config/modernwm", home);
  }
}

void modernwm_get_state_dir(char *out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  const char *xdg = getenv("XDG_STATE_HOME");
  if (xdg && xdg[0] == '/') {
    snprintf(out, cap, "%s/modernwm", xdg);
    return;
  }
  char home[512];
  if (resolve_home_dir(home, sizeof(home))) {
    snprintf(out, cap, "%s/.local/state/modernwm", home);
  }
}

void modernwm_get_config_path(char *out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  char dir[512];
  modernwm_get_config_dir(dir, sizeof(dir));
  if (!dir[0]) return;
  snprintf(out, cap, "%s/modernwm.config", dir);
}

void modernwm_expand_user_path(const char *raw, char *out, size_t cap) {
  if (!out || cap == 0) return;
  out[0] = '\0';
  if (!raw || !raw[0]) return;
  if (raw[0] == '~' && (raw[1] == '/' || raw[1] == '\0')) {
    char home[512];
    if (resolve_home_dir(home, sizeof(home))) {
      snprintf(out, cap, "%s%s", home, raw + 1);
    } else {
      modernwm_safe_copy(out, cap, raw);
    }
  } else if (strncmp(raw, "$HOME", 5) == 0 && (raw[5] == '/' || raw[5] == '\0')) {
    char home[512];
    if (resolve_home_dir(home, sizeof(home))) {
      snprintf(out, cap, "%s%s", home, raw + 5);
    } else {
      modernwm_safe_copy(out, cap, raw);
    }
  } else {
    modernwm_safe_copy(out, cap, raw);
  }
}

void modernwm_migrate_legacy_config_if_needed(void) {
  char cfg_dir[512];
  modernwm_get_config_dir(cfg_dir, sizeof(cfg_dir));
  (void)modernwm_mkdir_p(cfg_dir);
}

static int hex_nibble(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

bool modernwm_parse_hex_rgb(const char *raw, uint8_t *r, uint8_t *g, uint8_t *b) {
  if (!raw || !r || !g || !b) return false;
  const char *p = raw;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
  if (*p == '#') p++;
  uint8_t vals[3];
  for (int i = 0; i < 3; i++) {
    int hi = hex_nibble(p[i * 2]);
    if (hi < 0) return false;
    int lo = hex_nibble(p[i * 2 + 1]);
    if (lo < 0) return false;
    vals[i] = (uint8_t)((hi << 4) | lo);
  }
  const char *tail = p + 6;
  while (*tail == ' ' || *tail == '\t' || *tail == '\r' || *tail == '\n') tail++;
  if (*tail != '\0') return false;
  *r = vals[0];
  *g = vals[1];
  *b = vals[2];
  return true;
}

bool modernwm_parse_hex_argb(const char *raw, uint32_t *out_argb) {
  if (!raw || !out_argb) return false;
  const char *p = raw;
  while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
  if (*p == '#') p++;
  size_t hex_len = 0;
  while (hex_nibble(p[hex_len]) >= 0 && hex_len < 9) hex_len++;
  if (hex_len != 6 && hex_len != 8) return false;
  const char *tail = p + hex_len;
  while (*tail == ' ' || *tail == '\t' || *tail == '\r' || *tail == '\n') tail++;
  if (*tail != '\0') return false;

  uint32_t acc = 0;
  for (size_t i = 0; i < hex_len; i++) {
    acc = (acc << 4) | (uint32_t)hex_nibble(p[i]);
  }
  if (hex_len == 6) {
    *out_argb = 0xFF000000u | acc;
  } else {
    *out_argb = acc;
  }
  return true;
}

/* Locate the value position after `"key" :` while skipping JSON string literals properly */
static const char *json_find_key_value(const char *json, const char *key) {
  if (!key[0]) return NULL;
  size_t klen = strlen(key);
  const char *p = json;
  int depth = 0;
  while (*p) {
    if (*p == '{') {
      depth++;
      p++;
      continue;
    }
    if (*p == '}') {
      if (depth > 0) depth--;
      p++;
      continue;
    }
    if (*p != '"') {
      p++;
      continue;
    }
    /* Parse JSON string token */
    const char *str_start = p + 1;
    p++;
    bool escaped = false;
    while (*p && *p != '"') {
      if (*p == '\\') {
        escaped = true;
        if (!p[1]) return NULL;
        p += 2;
      } else {
        p++;
      }
    }
    if (*p != '"') return NULL;
    size_t tok_len = (size_t)(p - str_start);
    p++; /* skip closing quote */

    const char *q = p;
    while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
    if (*q == ':') {
      q++;
      while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
      if (!escaped && depth == 1 && tok_len == klen &&
          memcmp(str_start, key, klen) == 0) {
        return q;
      }
      p = q;
    }
  }
  return NULL;
}

bool modernwm_json_extract_str(const char *json, const char *key,
                               char *out, size_t cap) {
  if (!json || !key || !out || cap == 0) return false;
  const char *q = json_find_key_value(json, key);
  if (!q || *q != '"') return false;
  q++;
  size_t len = 0;
  while (*q && *q != '"') {
    if (*q == '\\') {
      if (!q[1]) return false;
      q++;
      char ch = *q;
      if (ch == 'u') {
        int d0 = hex_nibble(q[1]);
        int d1 = (d0 >= 0) ? hex_nibble(q[2]) : -1;
        int d2 = (d1 >= 0) ? hex_nibble(q[3]) : -1;
        int d3 = (d2 >= 0) ? hex_nibble(q[4]) : -1;
        if (d0 < 0 || d1 < 0 || d2 < 0 || d3 < 0) return false;
        unsigned int cp = ((unsigned int)d0 << 12) | ((unsigned int)d1 << 8) |
                          ((unsigned int)d2 << 4) | (unsigned int)d3;
        q += 4;
        if (cp < 0x80u) {
          if (len + 1 < cap) out[len++] = (char)cp;
        } else if (cp < 0x800u) {
          if (len + 2 < cap) {
            out[len++] = (char)(0xC0u | (cp >> 6));
            out[len++] = (char)(0x80u | (cp & 0x3Fu));
          }
        } else {
          if (len + 3 < cap) {
            out[len++] = (char)(0xE0u | (cp >> 12));
            out[len++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[len++] = (char)(0x80u | (cp & 0x3Fu));
          }
        }
      } else {
        if (ch == 'n') ch = '\n';
        else if (ch == 'r') ch = '\r';
        else if (ch == 't') ch = '\t';
        else if (ch == 'b') ch = '\b';
        else if (ch == 'f') ch = '\f';
        if (len + 1 < cap) out[len++] = ch;
      }
    } else {
      if (len + 1 < cap) out[len++] = *q;
    }
    q++;
  }
  if (*q != '"') return false;
  out[len] = '\0';
  return true;
}

bool modernwm_json_extract_int(const char *json, const char *key, int *out) {
  if (!json || !key || !out) return false;
  const char *q = json_find_key_value(json, key);
  if (!q) return false;
  if (!(*q == '-' || (*q >= '0' && *q <= '9'))) return false;
  errno = 0;
  char *endp = NULL;
  long v = strtol(q, &endp, 10);
  if (endp == q || errno == ERANGE || v < INT_MIN || v > INT_MAX) return false;
  if (*endp != '\0' && *endp != ',' && *endp != '}' && *endp != ']' &&
      *endp != ' ' && *endp != '\t' && *endp != '\r' && *endp != '\n') {
    return false;
  }
  *out = (int)v;
  return true;
}

const char *modernwm_wallpaper_mode_str(ModernwmWallpaperMode mode) {
  switch (mode) {
    case MODERNWM_WALLPAPER_FIT:     return "fit";
    case MODERNWM_WALLPAPER_STRETCH: return "stretch";
    case MODERNWM_WALLPAPER_CENTER:  return "center";
    case MODERNWM_WALLPAPER_TILE:    return "tile";
    case MODERNWM_WALLPAPER_SOLID:   return "solid";
    case MODERNWM_WALLPAPER_FILL:
    default:                       return "fill";
  }
}

ModernwmWallpaperMode modernwm_parse_wallpaper_mode(const char *str) {
  if (!str || !str[0]) return MODERNWM_WALLPAPER_FILL;
  if (strcasecmp(str, "fit") == 0 || strcasecmp(str, "contain") == 0) {
    return MODERNWM_WALLPAPER_FIT;
  }
  if (strcasecmp(str, "stretch") == 0) {
    return MODERNWM_WALLPAPER_STRETCH;
  }
  if (strcasecmp(str, "center") == 0 || strcasecmp(str, "centered") == 0) {
    return MODERNWM_WALLPAPER_CENTER;
  }
  if (strcasecmp(str, "tile") == 0 || strcasecmp(str, "tiled") == 0) {
    return MODERNWM_WALLPAPER_TILE;
  }
  if (strcasecmp(str, "solid") == 0 || strcasecmp(str, "color") == 0 ||
      strcasecmp(str, "none") == 0) {
    return MODERNWM_WALLPAPER_SOLID;
  }
  return MODERNWM_WALLPAPER_FILL;
}

static bool has_image_ext(const char *name) {
  const char *dot = strrchr(name, '.');
  if (!dot) return false;
  return strcasecmp(dot, ".png") == 0 ||
         strcasecmp(dot, ".jpg") == 0 ||
         strcasecmp(dot, ".jpeg") == 0 ||
         strcasecmp(dot, ".bmp") == 0 ||
         strcasecmp(dot, ".ppm") == 0 ||
         strcasecmp(dot, ".pgm") == 0;
}

static void scan_wallpaper_dir(const char *dir_path, int depth,
                               char out_paths[][512], int *count, int max_out) {
  if (!dir_path[0] || depth > 2 || *count >= max_out) return;
  DIR *d = opendir(dir_path);
  if (!d) return;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL && *count < max_out) {
    if (ent->d_name[0] == '.') continue;
    char full[512];
    int nw = snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
    if (nw < 0 || (size_t)nw >= sizeof(full)) continue;
    struct stat st;
    if (lstat(full, &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      scan_wallpaper_dir(full, depth + 1, out_paths, count, max_out);
    } else {
      bool is_reg = S_ISREG(st.st_mode);
      if (!is_reg && S_ISLNK(st.st_mode)) {
        struct stat tst;
        if (stat(full, &tst) == 0 && S_ISREG(tst.st_mode)) is_reg = true;
      }
      if (is_reg && has_image_ext(ent->d_name)) {
        bool dup = false;
        for (int i = 0; i < *count; i++) {
          if (strcmp(out_paths[i], full) == 0) {
            dup = true;
            break;
          }
        }
        if (!dup) {
          modernwm_safe_copy(out_paths[*count], 512, full);
          (*count)++;
        }
      }
    }
  }
  closedir(d);
}

static int cmp_path_str(const void *a, const void *b) {
  return strcasecmp((const char *)a, (const char *)b);
}

int modernwm_scan_wallpapers(char out_paths[][512], int max_out) {
  if (!out_paths || max_out <= 0) return 0;
  int count = 0;
  scan_wallpaper_dir("/usr/share/modernwm/wallpapers", 0, out_paths, &count, max_out);
  if (count == 0) {
    scan_wallpaper_dir("assets/wallpapers", 0, out_paths, &count, max_out);
  }
  const char *home = getenv("HOME");
  if (home && home[0]) {
    static const char *const k_sub[] = {"Pictures/Wallpapers", "Wallpapers", "Pictures"};
    for (size_t i = 0; i < sizeof(k_sub) / sizeof(k_sub[0]); i++) {
      char p[512];
      int nw = snprintf(p, sizeof(p), "%s/%s", home, k_sub[i]);
      if (nw > 0 && (size_t)nw < sizeof(p)) {
        scan_wallpaper_dir(p, 0, out_paths, &count, max_out);
      }
    }
  }
  scan_wallpaper_dir("/usr/share/backgrounds", 0, out_paths, &count, max_out);
  scan_wallpaper_dir("/usr/share/wallpapers", 0, out_paths, &count, max_out);
  if (count > 1) {
    qsort(out_paths, (size_t)count, 512, cmp_path_str);
  }
  return count;
}
