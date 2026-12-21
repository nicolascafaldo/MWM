/*
 * mtrash — ModernWM Free Desktop Trash implementation
 *
 * Implements the XDG Trash specification ($XDG_DATA_HOME/Trash/):
 *   $XDG_DATA_HOME/Trash/files/   trashed file contents
 *   $XDG_DATA_HOME/Trash/info/    .trashinfo metadata (original path + deletion date)
 *
 * Operations:
 *   mtrash <file>...        move files to trash
 *   mtrash --empty          empty the trash
 *   mtrash --list           list trashed files
 *   mtrash --restore <file> restore a file from trash to its original location
 *
 * Designed to fail safely: on any failure, files are left in place rather than
 * being silently lost.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "../common/modernwm-common.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>

#define TRASH_FILES_DIR "files"
#define TRASH_INFO_DIR  "info"
#define TRASH_INFO_EXT  ".trashinfo"

static int g_verbose = 0;

static void log_info(const char *msg, const char *path) {
  if (g_verbose) fprintf(stderr, "[mtrash] %s%s%s\n", msg,
                         path ? ": " : "", path ? path : "");
}

static void log_err(const char *msg, const char *path, int err) {
  fprintf(stderr, "[mtrash:error] %s%s%s (%s)\n", msg,
          path ? ": " : "", path ? path : "", strerror(err));
}

/* Resolve the XDG trash root directory. Returns 0 on success, -1 on failure.
 * out must point to a buffer of at least cap bytes. */
static int trash_root(char *out, size_t cap) {
  if (!out || cap == 0) return -1;
  const char *xdg = getenv("XDG_DATA_HOME");
  const char *home  = getenv("HOME");
  char pwdbuf[460];

  if ((!xdg || xdg[0] != '/') && (!home || !home[0])) {
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_dir && pw->pw_dir[0]) {
      if ((size_t)snprintf(pwdbuf, sizeof(pwdbuf), "%s", pw->pw_dir) >=
          sizeof(pwdbuf))
        return -1;
      home = pwdbuf;
    } else {
      return -1;
    }
  }

  const char *base = (xdg && xdg[0] == '/') ? xdg : home;
  int n = snprintf(out, cap, "%s/Trash", base);
  if (n <= 0 || (size_t)n >= cap) return -1;
  return 0;
}

/* Ensure the trash directories exist, creating parents recursively. */
static int trash_ensure_dirs(void) {
  char root[1024];
  if (trash_root(root, sizeof(root)) != 0) return -1;

  /* Create root and parents recursively. */
  char tmp[1024];
  size_t root_len = strlen(root);
  if (root_len >= sizeof(tmp)) return -1;
  memcpy(tmp, root, root_len + 1);
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      (void)mkdir(tmp, 0700);
      *p = '/';
    }
  }
  if (mkdir(tmp, 0700) != 0 && errno != EEXIST) {
    log_err("cannot create trash root directory", root, errno);
    return -1;
  }

  char files_dir[1024];
  int n = snprintf(files_dir, sizeof(files_dir), "%s/%s", root, TRASH_FILES_DIR);
  if (n <= 0 || (size_t)n >= sizeof(files_dir)) return -1;
  if (mkdir(files_dir, 0700) != 0 && errno != EEXIST) {
    log_err("cannot create trash files directory", files_dir, errno);
    return -1;
  }

  char info_dir[1024];
  n = snprintf(info_dir, sizeof(info_dir), "%s/%s", root, TRASH_INFO_DIR);
  if (n <= 0 || (size_t)n >= sizeof(info_dir)) return -1;
  if (mkdir(info_dir, 0700) != 0 && errno != EEXIST) {
    log_err("cannot create trash info directory", info_dir, errno);
    return -1;
  }
  return 0;
}

/* Escape backslashes and newlines for .trashinfo value encoding (XDG spec). */
static size_t escape_value(const char *src, char *dst, size_t cap) {
  size_t j = 0;
  for (const char *s = src; *s && j + 1 < cap; s++) {
    if (*s == '\\' || *s == '\n') {
      if (j + 2 >= cap) break;
      dst[j++] = '\\';
      dst[j++] = *s;
    } else {
      dst[j++] = *s;
    }
  }
  dst[j] = '\0';
  return j;
}

/* Format an ISO-8601 timestamp into buf (cap must be >= 21). */
static void iso_timestamp(char *buf, size_t cap) {
  time_t now = time(NULL);
  struct tm tm;
  gmtime_r(&now, &tm);
  int n = snprintf(buf, cap, "%04d-%02d-%02dT%02d:%02d:%02dZ",
                   tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                   tm.tm_hour, tm.tm_min, tm.tm_sec);
  if (n < 0 || (size_t)n >= cap) {
    if (cap > 0) buf[0] = '\0';
  }
}

/* Generate a unique trash filename to avoid collisions. */
static int trash_unique_name(const char *files_dir, const char *basename,
                             char *out, size_t cap) {
  if (!basename || !basename[0]) return -1;

  /* Try the plain basename first. */
  int n = snprintf(out, cap, "%s/%s", files_dir, basename);
  if (n <= 0 || (size_t)n >= cap) return -1;
  if (access(out, F_OK) != 0) return 0; /* available */

  /* Append a counter suffix before the extension. */
  char copy[1024];
  n = snprintf(copy, sizeof(copy), "%s", basename);
  if (n < 0 || (size_t)n >= sizeof(copy)) return -1;
  char *dot = strrchr(copy, '.');
  char stem[1024], ext[128];
  if (dot && dot != copy) {
    size_t stem_len = (size_t)(dot - copy);
    if (stem_len >= sizeof(stem)) return -1;
    memcpy(stem, copy, stem_len);
    stem[stem_len] = '\0';
    n = snprintf(ext, sizeof(ext), "%s", dot);
    if (n < 0 || (size_t)n >= sizeof(ext)) return -1;
  } else {
    n = snprintf(stem, sizeof(stem), "%s", copy);
    if (n < 0 || (size_t)n >= sizeof(stem)) return -1;
    ext[0] = '\0';
  }

  for (int i = 1; i < 10000; i++) {
    n = snprintf(out, cap, "%s/%s-%d%s", files_dir, stem, i, ext);
    if (n <= 0 || (size_t)n >= cap) return -1;
    if (access(out, F_OK) != 0) return 0; /* available */
  }
  return -1; /* exhausted */
}

/* Move a single file to the trash. Returns 0 on success, -1 on failure. */
static int trash_file(const char *path) {
  if (!path || !path[0]) return -1;

  /* Resolve absolute path. */
  char abs[4096];
  if (realpath(path, abs) == NULL) {
    /* File may not exist yet; try the path as-is. */
    if ((size_t)snprintf(abs, sizeof(abs), "%s", path) >= sizeof(abs)) {
      log_err("path too long", path, ENAMETOOLONG);
      return -1;
    }
  }

  struct stat st;
  if (lstat(abs, &st) != 0) {
    log_err("cannot stat file", abs, errno);
    return -1;
  }

  /* Don't trash directories recursively — XDG Trash is file-oriented. */
  if (S_ISDIR(st.st_mode)) {
    fprintf(stderr,
            "[mtrash:error] refusing to trash directory '%s' (use --recursive or remove manually)\n",
            abs);
    return -1;
  }

  if (trash_ensure_dirs() != 0) return -1;

  char root[1024];
  if (trash_root(root, sizeof(root)) != 0) return -1;

  char files_dir[1024];
  int n = snprintf(files_dir, sizeof(files_dir), "%s/%s", root, TRASH_FILES_DIR);
  if (n < 0 || (size_t)n >= sizeof(files_dir)) return -1;

  const char *base = basename(abs);
  char dest[4096];
  if (trash_unique_name(files_dir, base, dest, sizeof(dest)) != 0) {
    log_err("cannot generate unique trash name", abs, EEXIST);
    return -1;
  }

  /* Move the file (rename within same filesystem, fall back to copy+unlink). */
  if (rename(abs, dest) != 0) {
    /* Cross-filesystem: copy then unlink. */
    FILE *src = fopen(abs, "rb");
    if (!src) {
      log_err("cannot open source file", abs, errno);
      return -1;
    }
    FILE *dst = fopen(dest, "wb");
    if (!dst) {
      int e = errno;
      fclose(src);
      log_err("cannot create trash file", dest, e);
      return -1;
    }
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), src)) > 0) {
      if (fwrite(buf, 1, n, dst) != n) {
        int e = errno;
        fclose(src);
        fclose(dst);
        remove(dest);
        log_err("write error during trash copy", dest, e);
        return -1;
      }
    }
    int src_err = ferror(src);
    if (fclose(src) != 0 || src_err) {
      fclose(dst);
      remove(dest);
      log_err("read error during trash copy", abs, errno);
      return -1;
    }
    if (fclose(dst) != 0) {
      remove(dest);
      log_err("close error during trash copy", dest, errno);
      return -1;
    }
    if (unlink(abs) != 0) {
      int e = errno;
      /* Best-effort cleanup: remove the trash copy since source still exists. */
      remove(dest);
      log_err("cannot remove source file after copy", abs, e);
      return -1;
    }
  }

  /* Write .trashinfo metadata. Same base name as the trash file, per XDG spec. */
  char trash_base[1024];
  n = snprintf(trash_base, sizeof(trash_base), "%s", basename(dest));
  if (n < 0 || (size_t)n >= sizeof(trash_base)) return -1;

  char info_path[4096];
  n = snprintf(info_path, sizeof(info_path), "%s/%s/%s%s", root, TRASH_INFO_DIR,
               trash_base, TRASH_INFO_EXT);
  if (n < 0 || (size_t)n >= sizeof(info_path)) return -1;

  char ts[32];
  iso_timestamp(ts, sizeof(ts));

  char escaped_path[4096];
  escape_value(abs, escaped_path, sizeof(escaped_path));

  FILE *info = fopen(info_path, "wb");
  if (!info) {
    log_err("cannot create trash info file", info_path, errno);
    /* The file is already in Trash/files; info missing is not fatal but
       makes restoration harder. Continue. */
    return 0;
  }
  fprintf(info, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", escaped_path, ts);
  fclose(info);

  log_info("trashed", abs);
  return 0;
}

/* Empty the trash: remove all files and info entries. Returns count removed. */
static int trash_empty(void) {
  if (trash_ensure_dirs() != 0) return -1;

  char root[1024];
  if (trash_root(root, sizeof(root)) != 0) return -1;

  char files_dir[1024];
  int n = snprintf(files_dir, sizeof(files_dir), "%s/%s", root, TRASH_FILES_DIR);
  if (n < 0 || (size_t)n >= sizeof(files_dir)) return -1;
  char info_dir[1024];
  n = snprintf(info_dir, sizeof(info_dir), "%s/%s", root, TRASH_INFO_DIR);
  if (n < 0 || (size_t)n >= sizeof(info_dir)) return -1;

  int removed = 0;

  /* Remove everything under files/ (nftw handles depth-first). */
  DIR *d = opendir(files_dir);
  if (d) {
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
      if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
        continue;
      char p[4096];
      n = snprintf(p, sizeof(p), "%s/%s", files_dir, de->d_name);
      if (n < 0 || (size_t)n >= sizeof(p)) continue;
      if (remove(p) != 0 && errno != ENOENT)
        fprintf(stderr, "[mtrash:warning] cannot remove '%s': %s\n", p,
                strerror(errno));
      else
        removed++;
    }
    closedir(d);
  }

  /* Remove everything under info/. */
  d = opendir(info_dir);
  if (d) {
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
      if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
        continue;
      char p[4096];
      n = snprintf(p, sizeof(p), "%s/%s", info_dir, de->d_name);
      if (n < 0 || (size_t)n >= sizeof(p)) continue;
      if (remove(p) != 0 && errno != ENOENT)
        fprintf(stderr, "[mtrash:warning] cannot remove '%s': %s\n", p,
                strerror(errno));
      else
        removed++;
    }
    closedir(d);
  }

  return removed;
}

/* List trashed files: print "original_path -> trash_path" per line. */
static int trash_list(void) {
  if (trash_ensure_dirs() != 0) return -1;

  char root[1024];
  if (trash_root(root, sizeof(root)) != 0) return -1;

  char info_dir[1024];
  int n = snprintf(info_dir, sizeof(info_dir), "%s/%s", root, TRASH_INFO_DIR);
  if (n < 0 || (size_t)n >= sizeof(info_dir)) return -1;

  DIR *d = opendir(info_dir);
  if (!d) {
    if (errno == ENOENT) return 0; /* no trash yet */
    log_err("cannot open trash info directory", info_dir, errno);
    return -1;
  }

  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    size_t len = strlen(de->d_name);
    if (len < sizeof(TRASH_INFO_EXT) ||
        strcmp(de->d_name + len - sizeof(TRASH_INFO_EXT) + 1, TRASH_INFO_EXT) != 0)
      continue;

    char info_path[4096];
    n = snprintf(info_path, sizeof(info_path), "%s/%s", info_dir, de->d_name);
    if (n < 0 || (size_t)n >= sizeof(info_path)) continue;

    FILE *f = fopen(info_path, "r");
    if (!f) continue;

    char orig_path[4096] = "";
    char line[4096];
    while (fgets(line, sizeof(line), f)) {
      if (strncmp(line, "Path=", 5) == 0) {
        /* Unescape value. */
        char *val = line + 5;
        char *nl = strchr(val, '\n');
        if (nl) *nl = '\0';
        char *dst = orig_path;
        for (char *s = val; *s && dst < orig_path + sizeof(orig_path) - 1; s++) {
          if (*s == '\\' && *(s + 1)) {
            s++;
            *dst++ = *s;
          } else {
            *dst++ = *s;
          }
        }
        *dst = '\0';
      }
    }
    fclose(f);

    /* Derive trash file path from info filename. */
    char trash_name[4096];
    n = snprintf(trash_name, sizeof(trash_name), "%.*s",
                 (int)(len - sizeof(TRASH_INFO_EXT) + 1), de->d_name);
    if (n < 0 || (size_t)n >= sizeof(trash_name)) continue;

    char files_dir[1024];
    n = snprintf(files_dir, sizeof(files_dir), "%s/%s", root, TRASH_FILES_DIR);
    if (n < 0 || (size_t)n >= sizeof(files_dir)) continue;
    char trash_path[4096];
    n = snprintf(trash_path, sizeof(trash_path), "%s/%s", files_dir, trash_name);
    if (n < 0 || (size_t)n >= sizeof(trash_path)) continue;

    printf("%s\t%s\n", orig_path[0] ? orig_path : "(unknown)",
           trash_path);
  }
  closedir(d);
  return 0;
}

/* Restore a trashed file to its original location. */
static int trash_restore(const char *trash_name) {
  if (!trash_name || !trash_name[0]) return -1;

  if (trash_ensure_dirs() != 0) return -1;

  char root[1024];
  if (trash_root(root, sizeof(root)) != 0) return -1;

  char info_dir[1024];
  int n = snprintf(info_dir, sizeof(info_dir), "%s/%s", root, TRASH_INFO_DIR);
  if (n < 0 || (size_t)n >= sizeof(info_dir)) return -1;

  /* Build a list of candidate .trashinfo names to try:
   *   1. The name as-is (may already end in .trashinfo)
   *   2. The name with .trashinfo appended
   *   3. The name with its last extension stripped, then .trashinfo appended
   * This handles users passing either the trash file name or the original
   * basename. */
  char candidates[3][1024];
  int cand_count = 0;

  size_t tlen = strlen(trash_name);
  bool already_info = (tlen >= sizeof(TRASH_INFO_EXT) &&
                       strcmp(trash_name + tlen - sizeof(TRASH_INFO_EXT) + 1,
                              TRASH_INFO_EXT) == 0);

  if (already_info) {
    n = snprintf(candidates[cand_count++], sizeof(candidates[0]), "%s", trash_name);
    if (n < 0 || (size_t)n >= sizeof(candidates[0])) return -1;
  } else {
    n = snprintf(candidates[cand_count++], sizeof(candidates[0]), "%s%s", trash_name,
                 TRASH_INFO_EXT);
    if (n < 0 || (size_t)n >= sizeof(candidates[0])) return -1;
  }

  /* Strip last extension and try again. */
  char stem[1024];
  n = snprintf(stem, sizeof(stem), "%s", trash_name);
  if (n < 0 || (size_t)n >= sizeof(stem)) return -1;
  char *dot = strrchr(stem, '.');
  if (dot && dot != stem && already_info == false) {
    *dot = '\0';
    n = snprintf(candidates[cand_count++], sizeof(candidates[0]), "%s%s", stem,
                 TRASH_INFO_EXT);
    if (n < 0 || (size_t)n >= sizeof(candidates[0])) return -1;
  }

  /* Try each candidate info file. */
  char orig_path[4096];
  const char *matched_info = NULL;
  for (int c = 0; c < cand_count; c++) {
    char info_path[4096];
    n = snprintf(info_path, sizeof(info_path), "%s/%s", info_dir, candidates[c]);
    if (n < 0 || (size_t)n >= sizeof(info_path)) continue;
    FILE *f = fopen(info_path, "r");
    if (!f) continue;

    orig_path[0] = '\0';
    char line[4096];
    while (fgets(line, sizeof(line), f)) {
      if (strncmp(line, "Path=", 5) == 0) {
        char *val = line + 5;
        char *nl = strchr(val, '\n');
        if (nl) *nl = '\0';
        char *dst = orig_path;
        for (char *s = val; *s && dst < orig_path + sizeof(orig_path) - 1; s++) {
          if (*s == '\\' && *(s + 1)) {
            s++;
            *dst++ = *s;
          } else {
            *dst++ = *s;
          }
        }
        *dst = '\0';
      }
    }
    fclose(f);

    if (orig_path[0]) {
      matched_info = candidates[c];
      break;
    }
  }

  if (!matched_info) {
    fprintf(stderr, "[mtrash:error] no trash info for '%s'\n", trash_name);
    return -1;
  }

  if (!orig_path[0]) {
    fprintf(stderr, "[mtrash:error] trash info for '%s' has no Path\n", trash_name);
    return -1;
  }

  /* Source trash file path: derive from info name (strip .trashinfo). */
  char trash_file_name[1024];
  size_t minfo_len = strlen(matched_info);
  if (minfo_len >= sizeof(TRASH_INFO_EXT) &&
      strcmp(matched_info + minfo_len - sizeof(TRASH_INFO_EXT) + 1,
             TRASH_INFO_EXT) == 0) {
    n = snprintf(trash_file_name, sizeof(trash_file_name), "%.*s",
                 (int)(minfo_len - sizeof(TRASH_INFO_EXT) + 1), matched_info);
    if (n < 0 || (size_t)n >= sizeof(trash_file_name)) return -1;
  } else {
    n = snprintf(trash_file_name, sizeof(trash_file_name), "%s", matched_info);
    if (n < 0 || (size_t)n >= sizeof(trash_file_name)) return -1;
  }

  char files_dir[1024];
  n = snprintf(files_dir, sizeof(files_dir), "%s/%s", root, TRASH_FILES_DIR);
  if (n < 0 || (size_t)n >= sizeof(files_dir)) return -1;
  char trash_path[4096];
  n = snprintf(trash_path, sizeof(trash_path), "%s/%s", files_dir, trash_file_name);
  if (n < 0 || (size_t)n >= sizeof(trash_path)) return -1;

  /* If destination exists, fail (don't overwrite). */
  if (access(orig_path, F_OK) == 0) {
    fprintf(stderr,
            "[mtrash:error] destination '%s' already exists; not overwriting\n",
            orig_path);
    return -1;
  }

  /* Ensure destination directory exists. */
  char dest_dir[4096];
  n = snprintf(dest_dir, sizeof(dest_dir), "%s", orig_path);
  if (n < 0 || (size_t)n >= sizeof(dest_dir)) return -1;
  char *slash = strrchr(dest_dir, '/');
  if (slash) {
    *slash = '\0';
    char tmp[4096];
    n = snprintf(tmp, sizeof(tmp), "%s", dest_dir);
    if (n < 0 || (size_t)n >= sizeof(tmp)) return -1;
    for (char *p = tmp + 1; *p; p++) {
      if (*p == '/') {
        *p = '\0';
        mkdir(tmp, 0700);
        *p = '/';
      }
    }
    mkdir(tmp, 0700);
  }

  /* Restore: rename within same filesystem, fall back to copy+unlink. */
  if (rename(trash_path, orig_path) != 0) {
    if (errno != EXDEV) {
      int e = errno;
      log_err("cannot restore file", trash_path, e);
      return -1;
    }
    /* Cross-filesystem: copy then unlink. */
    FILE *src = fopen(trash_path, "rb");
    if (!src) {
      int e = errno;
      log_err("cannot open trash file for restore", trash_path, e);
      return -1;
    }
    FILE *dst = fopen(orig_path, "wb");
    if (!dst) {
      int e = errno;
      fclose(src);
      log_err("cannot create restored file", orig_path, e);
      return -1;
    }
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), src)) > 0) {
      if (fwrite(buf, 1, n, dst) != n) {
        int e = errno;
        fclose(src);
        fclose(dst);
        remove(orig_path);
        log_err("write error during restore", orig_path, e);
        return -1;
      }
    }
    int src_err = ferror(src);
    if (fclose(src) != 0 || src_err) {
      fclose(dst);
      remove(orig_path);
      log_err("read error during restore", trash_path, errno);
      return -1;
    }
    if (fclose(dst) != 0) {
      remove(orig_path);
      log_err("close error during restore", orig_path, errno);
      return -1;
    }
    if (unlink(trash_path) != 0) {
      int e = errno;
      log_err("cannot remove trash file after restore", trash_path, e);
      return -1;
    }
  }

  /* Remove the .trashinfo. */
  char info_path[4096];
  n = snprintf(info_path, sizeof(info_path), "%s/%s", info_dir, matched_info);
  if (n < 0 || (size_t)n >= sizeof(info_path)) return -1;
  remove(info_path);

  log_info("restored", orig_path);
  return 0;
}

static void usage(const char *prog) {
  fprintf(stderr,
          "Usage: %s <file>...        move files to trash\n"
          "       %s --empty          empty the trash\n"
          "       %s --list           list trashed files\n"
          "       %s --restore <file> restore a file from trash\n"
          "       %s --verbose        enable verbose output\n",
          prog, prog, prog, prog, prog);
}

int main(int argc, char *argv[]) {
  const char *prog = argv[0] ? basename(argv[0]) : "mtrash";

  int i = 1;
  bool do_empty = false, do_list = false, do_restore = false;
  const char *restore_target = NULL;
  int file_count = 0;
  const char *files[256];

  while (i < argc) {
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      usage(prog);
      return 0;
    } else if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0) {
      g_verbose = 1;
      i++;
    } else if (strcmp(argv[i], "--empty") == 0) {
      do_empty = true;
      i++;
    } else if (strcmp(argv[i], "--list") == 0) {
      do_list = true;
      i++;
    } else if (strcmp(argv[i], "--restore") == 0) {
      do_restore = true;
      if (i + 1 >= argc) {
        fprintf(stderr, "[mtrash:error] --restore requires a file argument\n");
        usage(prog);
        return 2;
      }
      restore_target = argv[i + 1];
      i += 2;
    } else if (argv[i][0] == '-') {
      fprintf(stderr, "[mtrash:error] unknown option '%s'\n", argv[i]);
      usage(prog);
      return 2;
    } else {
      if (file_count >= (int)(sizeof(files) / sizeof(files[0]))) {
        fprintf(stderr, "[mtrash:error] too many files\n");
        return 2;
      }
      files[file_count++] = argv[i];
      i++;
    }
  }

  int rc = 0;

  if (do_restore) {
    if (restore_target == NULL) {
      fprintf(stderr, "[mtrash:error] --restore requires a file argument\n");
      return 2;
    }
    if (trash_restore(restore_target) != 0) rc = 1;
  } else if (do_empty) {
    int removed = trash_empty();
    if (removed < 0) rc = 1;
    else if (g_verbose)
      fprintf(stderr, "[mtrash] emptied %d item(s)\n", removed);
  } else if (do_list) {
    if (trash_list() != 0) rc = 1;
  } else if (file_count > 0) {
    for (int j = 0; j < file_count; j++) {
      if (trash_file(files[j]) != 0) rc = 1;
    }
  } else {
    usage(prog);
    return 2;
  }

  return rc;
}
