/*
 * mshot — ModernWM Native Wayland Screenshot & Region Capture Utility
 *
 * Replaces grim + slurp with a single first-party C11 binary:
 *   - Full-output, active-window (--window), and interactive region (--region)
 *     capture via wlr-screencopy-unstable-v1 (supporting 8-bit and 10-bit/HDR formats)
 *   - Interactive crosshair + live W x H badge + tiled-window hover-snap overlay
 *     via wlr-layer-shell-unstable-v1 + Cairo + memfd_create + wl_buffer.release
 *   - PNG output to ~/Pictures/Screenshots/ or custom path, optional --copy via mclip,
 *     and optional desktop toast via mnotify --send.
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

#include "modernwm-common.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-screencopy-unstable-v1-client-protocol.h"

#include <cairo/cairo.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdarg.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#define MSHOT_MAX_OUTPUTS 8
#define MSHOT_MAX_WINDOWS 64
#define MSHOT_MAX_DIM 16384            /* clamp per-dimension sizes for shm safety */
#define MSHOT_CAPTURE_TIMEOUT_MS 10000 /* bounded capture timeout */

typedef struct {
  int x, y, w, h;
  bool focused;
} MshotRect;

typedef struct {
  struct wl_output *wl_out;
  uint32_t name_id;
  char name[64];
  int32_t x;      /* global/logical output origin X (wl_output.geometry) */
  int32_t y;      /* global/logical output origin Y (wl_output.geometry) */
  int32_t width;  /* pixel width (wl_output.mode CURRENT) */
  int32_t height; /* pixel height */
  int32_t scale;  /* HiDPI integer scale (wl_output.scale) */
} MshotOutput;

/* Double-buffered overlay slot (reuse persistent wl_shm pool) */
typedef struct {
  struct wl_buffer *buf;
  bool busy; /* compositor has not released yet */
} OvBuf;

typedef struct {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_compositor *compositor;
  struct wl_shm *shm;
  struct wl_seat *seat;
  struct wl_pointer *pointer;
  struct wl_keyboard *keyboard;
  struct zwlr_layer_shell_v1 *layer_shell;
  struct zwlr_screencopy_manager_v1 *screencopy;
  uint32_t screencopy_ver;

  MshotOutput outputs[MSHOT_MAX_OUTPUTS];
  int output_count;
  int chosen_idx;             /* index of chosen output in outputs[] */
  uint32_t chosen_name_id;    /* wl_output global name of chosen output */

  /* Window rectangles for --window and hover-snap */
  MshotRect windows[MSHOT_MAX_WINDOWS];
  int window_count;
  int hover_win;

  /* Region selector overlay state */
  struct wl_surface *sel_surface;
  struct zwlr_layer_surface_v1 *sel_layer;
  int sel_w, sel_h;
  bool sel_configured;
  bool sel_dragging;
  bool sel_done;
  bool sel_cancelled;
  int sel_x0, sel_y0, sel_x1, sel_y1;
  int cur_x, cur_y;

  /* Overlay double-buffering + frame throttling */
  struct wl_shm_pool *ov_pool;
  int ov_fd;
  void *ov_base;
  size_t ov_bufsize;       /* bytes per slot */
  int ov_w, ov_h, ov_stride;
  int ov_scale;            /* HiDPI scale used for overlay buffer */
  OvBuf ov[2];
  int ov_which;
  struct wl_callback *frame_cb;
  bool frame_pending;
  bool needs_redraw;

  /* Screencopy frame state */
  struct zwlr_screencopy_frame_v1 *frame;
  uint32_t buf_format;
  uint32_t buf_w;
  uint32_t buf_h;
  uint32_t buf_stride;
  int buf_priority;
  uint32_t frame_flags;
  bool frame_has_buffer;
  bool frame_copied;
  bool frame_ready;
  bool failed;
  struct wl_buffer *cap_buffer;
  void *cap_data;
  size_t cap_size;
} MshotApp;

static int create_shm_file(size_t size) {
  int fd = -1;
#ifdef MFD_CLOEXEC
  fd = memfd_create("mshot-shm", MFD_CLOEXEC);
#endif
  if (fd < 0) {
    char tmpl[] = "/tmp/mshot-shm-XXXXXX";
    fd = mkostemp(tmpl, O_CLOEXEC);
    if (fd < 0) return -1;
    unlink(tmpl);
  }
  if (ftruncate(fd, (off_t)size) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

/* volatile sig_atomic_t quit flag; SIGINT/SIGTERM handler (no SA_RESTART) */
static volatile sig_atomic_t g_quit = 0;
static void on_quit_signal(int sig) { (void)sig; g_quit = 1; }

/* snprintf() that fails on truncation; returns -1 if n<0 || n>=cap */
static int snprintf_checked(char *buf, size_t cap, const char *fmt, ...) {
  if (!buf || cap == 0) return -1;
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, cap, fmt, ap);
  va_end(ap);
  if (n < 0 || (size_t)n >= cap) return -1;
  return 0;
}

static void ensure_dir_p(const char *path) {
  char buf[512];
  size_t len = strlen(path);
  if (len == 0 || len >= sizeof(buf)) return;
  memcpy(buf, path, len + 1);
  for (char *p = buf + 1; *p; p++) {
    if (*p == '/') {
      *p = '\0';
      (void)mkdir(buf, 0700);
      *p = '/';
    }
  }
  (void)mkdir(buf, 0700);
}

static void spawn_helper(char *const argv[], bool wait_child) {
  pid_t pid = fork();
  if (pid < 0) return;
  if (pid == 0) {
    int null_fd = open("/dev/null", O_RDWR);
    if (null_fd >= 0) {
      dup2(null_fd, STDIN_FILENO);
      dup2(null_fd, STDOUT_FILENO);
      dup2(null_fd, STDERR_FILENO);
      if (null_fd > 2) close(null_fd);
    }
    execvp(argv[0], argv);
    _exit(127);
  }
  if (wait_child) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
  }
}

/* Skip a JSON string starting at `p` (p points at opening quote); returns
   pointer past closing quote, or `end`. Respects backslash escapes. */
static const char *json_skip_string(const char *p, const char *end) {
  if (p >= end || *p != '"') return p;
  p++;
  while (p < end) {
    if (*p == '\\') { p += 2; continue; }   /* skip escaped char incl \" */
    if (*p == '"') return p + 1;
    p++;
  }
  return end;
}

/* Find matching close brace for object starting at `*open`, skipping strings. */
static const char *json_match_object(const char *open, const char *end) {
  int depth = 0;
  const char *p = open;
  while (p < end) {
    if (*p == '"') { p = json_skip_string(p, end); continue; }
    if (*p == '{') { depth++; p++; continue; }
    if (*p == '}') { depth--; p++; if (depth <= 0) return p - 1; continue; }
    p++;
  }
  return NULL;
}

/* Find `key` at top level of a JSON object `[start,end)`, string-aware; returns
   pointer to value (past ':' + ws) or NULL. */
static const char *json_find_key(const char *start, const char *end,
                                 const char *key) {
  size_t klen = strlen(key);
  const char *p = start;
  int depth = 0;
  while (p < end) {
    if (*p == '"') {
      const char *q = json_skip_string(p, end);
      /* candidate key string at current depth */
      if (depth == 1 && (size_t)(q - p) >= klen + 2) {
        const char *kstart = p + 1;
        size_t kspan = (size_t)(q - p) - 2;
        if (kspan == klen && memcmp(kstart, key, klen) == 0) {
          const char *c = q;
          while (c < end && (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\r')) c++;
          if (c < end && *c == ':') {
            c++;
            while (c < end && (*c == ' ' || *c == '\t' || *c == '\n' || *c == '\r')) c++;
            return c;
          }
        }
      }
      p = q;
      continue;
    }
    if (*p == '{') { depth++; p++; continue; }
    if (*p == '}') { depth--; p++; continue; }
    p++;
  }
  return NULL;
}

static bool json_extract_int_bounded(const char *start, const char *end,
                                     const char *key, int *out) {
  const char *p = json_find_key(start, end, key);
  if (!p || p >= end) return false;
  errno = 0;
  char *ep = NULL;
  long v = strtol(p, &ep, 10);
  /* Reject ERANGE and any value that would truncate in the long->int cast */
  if (!ep || ep == p || ep > end || errno == ERANGE || v < INT_MIN || v > INT_MAX) return false;
  *out = (int)v;
  return true;
}

/* string-aware "focused":true check (not inside a string value) */
static bool json_extract_bool_bounded(const char *start, const char *end,
                                      const char *key, bool *out) {
  const char *p = json_find_key(start, end, key);
  if (!p || p >= end) return false;
  if (end - p >= 4 && memcmp(p, "true", 4) == 0) { *out = true; return true; }
  if (end - p >= 5 && memcmp(p, "false", 5) == 0) { *out = false; return true; }
  return false;
}

static long long now_ms(void); /* defined at end of file */

/* IPC session token (audit F4; see src/common/mwm_ipc_proto.h): the compositor
 * writes a 128-bit token 0600 next to the IPC socket
 * (modernwm-ipc-<pid>.token), or at $MODERNWM_IPC_TOKEN_FILE. Fail closed if
 * the file is missing, is not a private regular file owned by us, or does not
 * contain exactly 32 hex chars. */
static bool ipc_load_token(const char *sock, char *out, size_t cap) {
  if (!sock || !out || cap < 33) return false;
  char path[512];
  const char *ov = getenv("MODERNWM_IPC_TOKEN_FILE");
  if (ov && ov[0]) {
    if (strlen(ov) >= sizeof(path)) return false;
    memcpy(path, ov, strlen(ov) + 1);
  } else {
    size_t slen = strlen(sock);
    size_t base = slen;
    if (slen > 5 && strcmp(sock + slen - 5, ".sock") == 0) base = slen - 5;
    if (base + 7 > sizeof(path)) return false;
    memcpy(path, sock, base);
    memcpy(path + base, ".token", 7);
  }
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
      (st.st_mode & 0077) != 0) return false;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  char buf[80];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return false;
  buf[n] = '\0';
  size_t len = (size_t)n;
  while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
                     buf[len - 1] == ' ' || buf[len - 1] == '\t')) {
    buf[--len] = '\0';
  }
  if (len != 32) return false;
  for (size_t i = 0; i < 32; i++) {
    char c = buf[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
      return false;
    }
  }
  memcpy(out, buf, 33);
  return true;
}

static void query_ipc_windows(MshotApp *app) {
  app->window_count = 0;
  app->hover_win = -1;
  const char *sock = getenv("MODERNWM_IPC_SOCK");
  if (!sock || !sock[0]) return;
  /* require an existing socket owned by us before connecting */
  struct stat st;
  if (lstat(sock, &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != getuid()) return;
  char token[33];
  if (!ipc_load_token(sock, token, sizeof(token))) return;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return;
  struct timeval tv = {.tv_sec = 0, .tv_usec = 300000};
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(sock) >= sizeof(addr.sun_path) ||
      (snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock),
       connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0)) {
    close(fd);
    return;
  }
  char req[80];
  int req_len = snprintf(req, sizeof(req), "MWM1 %s get_windows\n", token);
  if (req_len <= 0 || (size_t)req_len >= sizeof(req) ||
      send(fd, req, (size_t)req_len, MSG_NOSIGNAL) != req_len) {
    close(fd);
    return;
  }
  char buf[16384];
  size_t total = 0;
  /* Overall 300 ms read deadline (not per-recv): a peer dripping one byte
   * every <300 ms must not stall us indefinitely. Re-arm SO_RCVTIMEO with
   * the remaining budget before each recv. */
  long long deadline = now_ms() + 300;
  while (total + 1 < sizeof(buf)) {
    long long rem = deadline - now_ms();
    if (rem <= 0) break;
    struct timeval rtv = {.tv_sec = (time_t)(rem / 1000),
                          .tv_usec = (suseconds_t)((rem % 1000) * 1000)};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    ssize_t n = recv(fd, buf + total, sizeof(buf) - 1 - total, 0);
    if (n > 0) total += (size_t)n;
    else if (n < 0 && errno == EINTR) continue;
    else break;
  }
  buf[total] = '\0';
  close(fd);

  /* scan objects with string-aware brace matching (titles may contain { } \") */
  const char *p = buf;
  while (app->window_count < MSHOT_MAX_WINDOWS) {
    const char *open = NULL;
    const char *scan = p;
    while (scan < buf + total) {
      if (*scan == '"') { scan = json_skip_string(scan, buf + total); continue; }
      if (*scan == '{') { open = scan; break; }
      scan++;
    }
    if (!open) break;
    const char *end = json_match_object(open, buf + total);
    if (!end) break;
    int x = 0, y = 0, w = 0, h = 0;
    /* Range-check IPC-supplied geometry BEFORE any x+w-style arithmetic:
     * dims are output-class (<= MSHOT_MAX_DIM) and coords are bounded to a
     * generous multi-output span, so downstream int adds cannot overflow. */
    if (json_extract_int_bounded(open, end, "x", &x) &&
        json_extract_int_bounded(open, end, "y", &y) &&
        json_extract_int_bounded(open, end, "width", &w) &&
        json_extract_int_bounded(open, end, "height", &h) &&
        w >= 4 && w <= MSHOT_MAX_DIM && h >= 4 && h <= MSHOT_MAX_DIM &&
        x >= -65536 && x <= 65536 && y >= -65536 && y <= 65536) {
      MshotRect *r = &app->windows[app->window_count++];
      r->x = x;
      r->y = y;
      r->w = w;
      r->h = h;
      bool focused = false;
      (void)json_extract_bool_bounded(open, end, "focused", &focused);
      r->focused = focused;
    }
    p = end + 1;
  }
}

/* x,y are output-local on the chosen output; window rects are global.
   Convert pointer to global before matching. */
static int find_hovered_window(const MshotApp *app, int x, int y) {
  const MshotOutput *ch = NULL;
  if (app->output_count > 0) {
    int idx = app->chosen_idx;
    if (idx < 0 || idx >= app->output_count) idx = 0;
    ch = &app->outputs[idx];
  }
  int ox = ch ? ch->x : 0;
  int oy = ch ? ch->y : 0;
  long long gx = (long long)x + (long long)ox, gy = (long long)y + (long long)oy;
  for (int i = 0; i < app->window_count; i++) {
    const MshotRect *r = &app->windows[i];
    if (gx >= r->x && gx < (long long)r->x + r->w &&
        gy >= r->y && gy < (long long)r->y + r->h) {
      return i;
    }
  }
  return -1;
}

/* chosen output accessor */
static MshotOutput *chosen_output(MshotApp *app) {
  if (app->output_count <= 0) return NULL;
  if (app->chosen_idx < 0 || app->chosen_idx >= app->output_count) app->chosen_idx = 0;
  return &app->outputs[app->chosen_idx];
}

/* logical output width in compositor coordinate space */
static int32_t output_logical_w(const MshotOutput *o) {
  int32_t s = o->scale > 0 ? o->scale : 1;
  return o->width > 0 ? o->width / s : 0;
}
static int32_t output_logical_h(const MshotOutput *o) {
  int32_t s = o->scale > 0 ? o->scale : 1;
  return o->height > 0 ? o->height / s : 0;
}

/* find output whose logical rect contains (x,y) global; -1 if none */
static int match_output_for_rect(MshotApp *app, int x, int y, int w, int h) {
  (void)w; (void)h;
  for (int i = 0; i < app->output_count; i++) {
    MshotOutput *o = &app->outputs[i];
    int32_t lw = output_logical_w(o);
    int32_t lh = output_logical_h(o);
    if (x >= o->x && (long long)x < (long long)o->x + lw &&
        y >= o->y && (long long)y < (long long)o->y + lh) return i;
  }
  /* fallback: output containing window center (int64: x/w are IPC-derived) */
  long long cx = (long long)x + w / 2, cy = (long long)y + h / 2;
  for (int i = 0; i < app->output_count; i++) {
    MshotOutput *o = &app->outputs[i];
    if (cx >= o->x && cx < (long long)o->x + output_logical_w(o) &&
        cy >= o->y && cy < (long long)o->y + output_logical_h(o)) return i;
  }
  return -1;
}


/* ---- wl_output listener ---- */
static void out_geometry(void *data, struct wl_output *o, int32_t x, int32_t y,
                         int32_t pw, int32_t ph, int32_t sub, const char *make,
                         const char *model, int32_t transform) {
  (void)o; (void)pw; (void)ph; (void)sub; (void)make; (void)model; (void)transform;
  MshotOutput *mo = (MshotOutput *)data;
  mo->x = x;   /* global/logical output origin */
  mo->y = y;
}
static void out_mode(void *data, struct wl_output *o, uint32_t flags,
                     int32_t w, int32_t h, int32_t refresh) {
  (void)o; (void)refresh;
  MshotOutput *mo = (MshotOutput *)data;
  if ((flags & WL_OUTPUT_MODE_CURRENT) && w > 0 && w <= 32768 && h > 0 && h <= 32768) {
    mo->width = w;
    mo->height = h;
  }
}
static void out_done(void *data, struct wl_output *o) { (void)data; (void)o; }
static void out_scale(void *data, struct wl_output *o, int32_t factor) {
  (void)o;
  MshotOutput *mo = (MshotOutput *)data;
  /* HiDPI factors are small integers; anything absurd is treated as 1
   * rather than feeding an unbounded multiply downstream. */
  mo->scale = (factor >= 1 && factor <= 8) ? factor : 1;
}
static void out_name(void *data, struct wl_output *o, const char *name) {
  (void)o;
  MshotOutput *mo = (MshotOutput *)data;
  if (name) snprintf(mo->name, sizeof(mo->name), "%s", name);
}
static void out_description(void *data, struct wl_output *o, const char *desc) {
  (void)data; (void)o; (void)desc;
}

static const struct wl_output_listener k_output_listener = {
    .geometry = out_geometry,
    .mode = out_mode,
    .done = out_done,
    .scale = out_scale,
    .name = out_name,
    .description = out_description,
};

/* ---- Overlay buffer lifecycle (wait for compositor .release before destroy) ---- */
static void overlay_buf_release(void *data, struct wl_buffer *buf) {
  (void)buf;
  OvBuf *b = (OvBuf *)data;
  if (b) b->busy = false;   /* keep buffer for reuse; do not destroy */
}

static const struct wl_buffer_listener k_overlay_buf_listener = {
    .release = overlay_buf_release,
};

static void draw_dimension_badge(cairo_t *cr, int rx, int ry, int rw, int rh,
                                 int max_w, int max_h) {
  char badge[48];
  snprintf(badge, sizeof(badge), "%d x %d", rw, rh);
  cairo_select_font_face(cr, "monospace", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
  cairo_set_font_size(cr, 13.0);
  cairo_text_extents_t ext;
  cairo_text_extents(cr, badge, &ext);

  double bw = ext.width + 18.0;
  double bh = 24.0;
  double bx = (double)rx + 6.0;
  double by = (ry >= 32) ? ((double)ry - bh - 6.0) : ((double)ry + 6.0);
  if (bx + bw > max_w - 6.0) bx = max_w - bw - 6.0;
  if (bx < 6.0) bx = 6.0;
  if (by + bh > max_h - 6.0) by = max_h - bh - 6.0;
  if (by < 6.0) by = 6.0;

  cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
  cairo_set_source_rgba(cr, 0.05, 0.07, 0.11, 0.88);
  cairo_rectangle(cr, bx, by, bw, bh);
  cairo_fill(cr);

  cairo_set_source_rgba(cr, 0.22, 0.74, 0.97, 0.90);
  cairo_set_line_width(cr, 1.0);
  cairo_rectangle(cr, bx + 0.5, by + 0.5, bw - 1.0, bh - 1.0);
  cairo_stroke(cr);

  cairo_set_source_rgba(cr, 0.95, 0.97, 1.0, 0.98);
  cairo_move_to(cr, bx + 9.0, by + 16.5);
  cairo_show_text(cr, badge);
}

/* ---- Interactive region overlay rendering ---- */
/* Double-buffered reusable wl_shm pool. Rebuild when size/scale changes. */
static void destroy_overlay_buffers(MshotApp *app) {
  for (int i = 0; i < 2; i++) {
    if (app->ov[i].buf) { wl_buffer_destroy(app->ov[i].buf); app->ov[i].buf = NULL; }
    app->ov[i].busy = false;
  }
  if (app->ov_pool) { wl_shm_pool_destroy(app->ov_pool); app->ov_pool = NULL; }
  if (app->ov_base && app->ov_base != MAP_FAILED && app->ov_bufsize > 0) {
    munmap(app->ov_base, app->ov_bufsize * 2);
  }
  app->ov_base = NULL;
  if (app->ov_fd >= 0) { close(app->ov_fd); app->ov_fd = -1; }
  app->ov_bufsize = 0;
  app->ov_w = app->ov_h = app->ov_stride = 0;
  app->ov_scale = 1;
  app->ov_which = 0;
}

/* physical pw/ph derived from logical w/h * scale; int32 truncation safe */
static bool ensure_overlay_buffers(MshotApp *app, int w, int h, int scale) {
  /* Range-check BEFORE multiplying: the old code computed w*scale in int
   * first, so a huge scale overflowed (UB) before the range check ran. */
  if (w <= 0 || h <= 0 || w > MSHOT_MAX_DIM || h > MSHOT_MAX_DIM ||
      scale < 1 || scale > 8) return false;
  long long pw64 = (long long)w * (long long)scale;
  long long ph64 = (long long)h * (long long)scale;
  if (pw64 <= 0 || ph64 <= 0 || pw64 > INT32_MAX || ph64 > INT32_MAX) return false;
  int pw = (int)pw64, ph = (int)ph64;
  long stride = (long)pw * 4;
  if (stride <= 0 || stride > INT32_MAX) return false;
  size_t size = (size_t)stride * (size_t)ph;
  if (size == 0 || size > (size_t)(INT32_MAX / 2)) return false;  /* two slots */

  if (app->ov_pool && app->ov_w == pw && app->ov_h == ph &&
      app->ov_stride == (int)stride && app->ov_scale == scale && app->ov_bufsize == size) {
    return true;
  }
  destroy_overlay_buffers(app);

  int fd = create_shm_file(size * 2);
  if (fd < 0) return false;
  void *base = mmap(NULL, size * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (base == MAP_FAILED) { close(fd); return false; }
  memset(base, 0, size * 2);
  struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)(size * 2));
  if (!pool) { munmap(base, size * 2); close(fd); return false; }

  struct wl_buffer *b0 = wl_shm_pool_create_buffer(pool, 0, pw, ph, (int)stride, WL_SHM_FORMAT_ARGB8888);
  struct wl_buffer *b1 = wl_shm_pool_create_buffer(pool, (int32_t)size, pw, ph, (int)stride, WL_SHM_FORMAT_ARGB8888);
  if (!b0 || !b1) {
    if (b0) wl_buffer_destroy(b0);
    if (b1) wl_buffer_destroy(b1);
    wl_shm_pool_destroy(pool);
    munmap(base, size * 2);
    close(fd);
    return false;
  }
  wl_buffer_add_listener(b0, &k_overlay_buf_listener, &app->ov[0]);
  wl_buffer_add_listener(b1, &k_overlay_buf_listener, &app->ov[1]);
  app->ov_pool = pool;
  app->ov_fd = fd;
  app->ov_base = base;
  app->ov_bufsize = size;
  app->ov_w = pw; app->ov_h = ph; app->ov_stride = (int)stride; app->ov_scale = scale;
  app->ov[0].buf = b0; app->ov[0].busy = false;
  app->ov[1].buf = b1; app->ov[1].busy = false;
  app->ov_which = 0;
  return true;
}

static void draw_overlay_frame(MshotApp *app);

static const struct wl_callback_listener k_frame_cb_listener;
/* schedule redraw throttled by wl_surface_frame callbacks */
static void schedule_overlay_redraw(MshotApp *app) {
  if (!app->sel_surface || !app->sel_configured) return;
  app->needs_redraw = true;
  if (app->frame_cb) return;   /* a frame callback is already pending */
  struct wl_callback *cb = wl_surface_frame(app->sel_surface);
  if (!cb) return;
  app->frame_cb = cb;
  app->frame_pending = true;
  wl_callback_add_listener(cb, &k_frame_cb_listener, app);
  wl_surface_commit(app->sel_surface);  /* flush request; redraw in callback */
}

static void render_selection_overlay(MshotApp *app) {
  schedule_overlay_redraw(app);
}

static void on_overlay_frame_done(void *data, struct wl_callback *cb, uint32_t time) {
  (void)time;
  MshotApp *app = (MshotApp *)data;
  if (app->frame_cb == cb) app->frame_cb = NULL;
  app->frame_pending = false;
  wl_callback_destroy(cb);
  if (app->needs_redraw) {
    app->needs_redraw = false;
    draw_overlay_frame(app);
  }
}

static const struct wl_callback_listener k_frame_cb_listener = {
    .done = on_overlay_frame_done,
};

static void draw_overlay_frame(MshotApp *app) {
  if (!app->sel_configured || app->sel_w <= 0 || app->sel_h <= 0) return;
  int w = app->sel_w, h = app->sel_h;
  /* safe bounds: per-dim <= MSHOT_MAX_DIM, stride/size valid, int32 shm truncation safe */
  if (w > MSHOT_MAX_DIM || h > MSHOT_MAX_DIM) return;
  int scale = 1;
  MshotOutput *ch = chosen_output(app);
  if (ch && ch->scale > 0) scale = ch->scale;

  if (!ensure_overlay_buffers(app, w, h, scale)) return;

  int pw = app->ov_w, ph = app->ov_h, stride = app->ov_stride;
  size_t size = app->ov_bufsize;

  /* choose a free double-buffer slot */
  int slot = app->ov_which;
  if (app->ov[slot].busy) slot ^= 1;
  if (app->ov[slot].busy) { app->needs_redraw = true; return; }  /* both busy; defer */
  app->ov_which = slot ^ 1;

  unsigned char *data = (unsigned char *)app->ov_base + (size_t)slot * size;
  memset(data, 0, size);

  /* buffer physical pixels = pw x ph; cairo in physical space, draw logical scaled */
  cairo_surface_t *cs = cairo_image_surface_create_for_data(
      data, CAIRO_FORMAT_ARGB32, pw, ph, stride);
  if (!cs || cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {
    if (cs) cairo_surface_destroy(cs);
    app->needs_redraw = true;
    return;
  }
  cairo_t *cr = cairo_create(cs);
  if (!cr || cairo_status(cr) != CAIRO_STATUS_SUCCESS) {
    if (cr) cairo_destroy(cr);
    cairo_surface_destroy(cs);
    app->needs_redraw = true;
    return;
  }
  cairo_scale(cr, (double)scale, (double)scale);

  int ox = ch ? ch->x : 0, oy = ch ? ch->y : 0;   /* global->output-local */

  /* Translucent scrim */
  cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
  cairo_set_source_rgba(cr, 0.04, 0.06, 0.09, 0.42);
  cairo_paint(cr);

  if (app->sel_dragging) {
    int rx = app->sel_x0 < app->sel_x1 ? app->sel_x0 : app->sel_x1;
    int ry = app->sel_y0 < app->sel_y1 ? app->sel_y0 : app->sel_y1;
    int rw = abs(app->sel_x1 - app->sel_x0);
    int rh = abs(app->sel_y1 - app->sel_y0);

    if (rw > 0 && rh > 0) {
      cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
      cairo_rectangle(cr, rx, ry, rw, rh);
      cairo_fill(cr);

      if (rw >= 2 && rh >= 2) {
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        cairo_set_source_rgba(cr, 0.22, 0.74, 0.97, 0.95);
        cairo_set_line_width(cr, 2.0);
        cairo_rectangle(cr, rx + 1.0, ry + 1.0, rw - 2.0, rh - 2.0);
        cairo_stroke(cr);
      }
      draw_dimension_badge(cr, rx, ry, rw, rh, w, h);
    }
  } else {
    /* Optional hover-snap preview for tiled windows (convert global->output-local) */
    if (app->hover_win >= 0 && app->hover_win < app->window_count) {
      const MshotRect *wr = &app->windows[app->hover_win];
      int lx = wr->x - ox, ly = wr->y - oy;
      cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.0);
      cairo_rectangle(cr, lx, ly, wr->w, wr->h);
      cairo_fill(cr);
      cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
      cairo_set_source_rgba(cr, 0.90, 0.60, 0.14, 0.90);
      cairo_set_line_width(cr, 2.0);
      cairo_rectangle(cr, lx + 1.0, ly + 1.0, wr->w - 2.0, wr->h - 2.0);
      cairo_stroke(cr);
      draw_dimension_badge(cr, lx, ly, wr->w, wr->h, w, h);
    }

    /* Subtle crosshair guides */
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_set_source_rgba(cr, 0.85, 0.92, 1.0, 0.45);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, app->cur_x + 0.5, 0);
    cairo_line_to(cr, app->cur_x + 0.5, h);
    cairo_move_to(cr, 0, app->cur_y + 0.5);
    cairo_line_to(cr, w, app->cur_y + 0.5);
    cairo_stroke(cr);
  }

  cairo_destroy(cr);
  cairo_surface_flush(cs);
  cairo_surface_destroy(cs);

  struct wl_buffer *buf = app->ov[slot].buf;
  app->ov[slot].busy = true;
  wl_surface_set_buffer_scale(app->sel_surface, scale);
  wl_surface_attach(app->sel_surface, buf, 0, 0);
  wl_surface_damage_buffer(app->sel_surface, 0, 0, pw, ph);
  wl_surface_commit(app->sel_surface);
}

/* ---- Pointer / Keyboard listeners for region selector ---- */
static void ptr_enter(void *data, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *s, wl_fixed_t x, wl_fixed_t y) {
  (void)p; (void)serial; (void)s;
  MshotApp *app = (MshotApp *)data;
  app->cur_x = wl_fixed_to_int(x);
  app->cur_y = wl_fixed_to_int(y);
  app->hover_win = find_hovered_window(app, app->cur_x, app->cur_y);
  render_selection_overlay(app);
}
static void ptr_leave(void *data, struct wl_pointer *p, uint32_t serial,
                      struct wl_surface *s) {
  (void)data; (void)p; (void)serial; (void)s;
}
static void ptr_motion(void *data, struct wl_pointer *p, uint32_t time_ms,
                       wl_fixed_t x, wl_fixed_t y) {
  (void)p; (void)time_ms;
  MshotApp *app = (MshotApp *)data;
  app->cur_x = wl_fixed_to_int(x);
  app->cur_y = wl_fixed_to_int(y);
  if (app->sel_dragging) {
    app->sel_x1 = app->cur_x;
    app->sel_y1 = app->cur_y;
  } else {
    app->hover_win = find_hovered_window(app, app->cur_x, app->cur_y);
  }
  render_selection_overlay(app);
}
static void ptr_button(void *data, struct wl_pointer *p, uint32_t serial,
                       uint32_t time_ms, uint32_t button, uint32_t state) {
  (void)p; (void)serial; (void)time_ms;
  MshotApp *app = (MshotApp *)data;
  if (button == BTN_RIGHT && state == WL_POINTER_BUTTON_STATE_PRESSED) {
    app->sel_cancelled = true;
    app->sel_done = true;
    return;
  }
  if (button == BTN_LEFT) {
    if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
      app->sel_dragging = true;
      app->sel_x0 = app->cur_x;
      app->sel_y0 = app->cur_y;
      app->sel_x1 = app->cur_x;
      app->sel_y1 = app->cur_y;
      render_selection_overlay(app);
    } else if (state == WL_POINTER_BUTTON_STATE_RELEASED && app->sel_dragging) {
      app->sel_dragging = false;
      app->sel_x1 = app->cur_x;
      app->sel_y1 = app->cur_y;
      /* Single click without drag snaps to hovered window if available */
      if (abs(app->sel_x1 - app->sel_x0) < 4 && abs(app->sel_y1 - app->sel_y0) < 4 &&
          app->hover_win >= 0 && app->hover_win < app->window_count) {
        const MshotRect *wr = &app->windows[app->hover_win];
        /* hovered rects are global; sel coords are output-local on chosen output */
        MshotOutput *ch = chosen_output(app);
        int ox = ch ? ch->x : 0, oy = ch ? ch->y : 0;
        long long sx0 = (long long)wr->x - ox, sy0 = (long long)wr->y - oy;
        long long sx1 = (long long)wr->x + wr->w - ox;
        long long sy1 = (long long)wr->y + wr->h - oy;
        if (sx0 >= INT_MIN && sx0 <= INT_MAX && sy0 >= INT_MIN && sy0 <= INT_MAX &&
            sx1 >= INT_MIN && sx1 <= INT_MAX && sy1 >= INT_MIN && sy1 <= INT_MAX) {
          app->sel_x0 = (int)sx0;
          app->sel_y0 = (int)sy0;
          app->sel_x1 = (int)sx1;
          app->sel_y1 = (int)sy1;
        }
      }
      app->sel_done = true;
    }
  }
}
static void ptr_axis(void *d, struct wl_pointer *p, uint32_t t, uint32_t a, wl_fixed_t v) {
  (void)d; (void)p; (void)t; (void)a; (void)v;
}
static void ptr_frame(void *d, struct wl_pointer *p) { (void)d; (void)p; }
static void ptr_axis_source(void *d, struct wl_pointer *p, uint32_t s) { (void)d; (void)p; (void)s; }
static void ptr_axis_stop(void *d, struct wl_pointer *p, uint32_t t, uint32_t a) { (void)d; (void)p; (void)t; (void)a; }
static void ptr_axis_discrete(void *d, struct wl_pointer *p, uint32_t a, int32_t disc) { (void)d; (void)p; (void)a; (void)disc; }

static const struct wl_pointer_listener k_pointer_listener = {
    .enter = ptr_enter,
    .leave = ptr_leave,
    .motion = ptr_motion,
    .button = ptr_button,
    .axis = ptr_axis,
    .frame = ptr_frame,
    .axis_source = ptr_axis_source,
    .axis_stop = ptr_axis_stop,
    .axis_discrete = ptr_axis_discrete,
};

static void kbd_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int32_t fd, uint32_t sz) {
  (void)d; (void)k; (void)fmt; (void)sz;
  if (fd >= 0) close(fd);
}
static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys) {
  (void)d; (void)k; (void)s; (void)sf; (void)keys;
}
static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf) {
  (void)d; (void)k; (void)s; (void)sf;
}
static void kbd_key(void *data, struct wl_keyboard *k, uint32_t serial, uint32_t t,
                    uint32_t key, uint32_t state) {
  (void)k; (void)serial; (void)t;
  MshotApp *app = (MshotApp *)data;
  if (state == WL_KEYBOARD_KEY_STATE_PRESSED && key == KEY_ESC) {
    app->sel_cancelled = true;
    app->sel_done = true;
  }
}
static void kbd_modifiers(void *d, struct wl_keyboard *k, uint32_t s, uint32_t dep,
                          uint32_t lat, uint32_t lck, uint32_t grp) {
  (void)d; (void)k; (void)s; (void)dep; (void)lat; (void)lck; (void)grp;
}
static void kbd_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t del) {
  (void)d; (void)k; (void)r; (void)del;
}

static const struct wl_keyboard_listener k_keyboard_listener = {
    .keymap = kbd_keymap,
    .enter = kbd_enter,
    .leave = kbd_leave,
    .key = kbd_key,
    .modifiers = kbd_modifiers,
    .repeat_info = kbd_repeat,
};

static void seat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
  MshotApp *app = (MshotApp *)data;
  /* pointer */
  if (caps & WL_SEAT_CAPABILITY_POINTER) {
    if (!app->pointer) {
      app->pointer = wl_seat_get_pointer(seat);   /* NULL check */
      if (app->pointer) wl_pointer_add_listener(app->pointer, &k_pointer_listener, app);
    }
  } else if (app->pointer) {
    wl_pointer_release(app->pointer);             /* release when capability removed */
    app->pointer = NULL;
  }
  /* keyboard */
  if (caps & WL_SEAT_CAPABILITY_KEYBOARD) {
    if (!app->keyboard) {
      app->keyboard = wl_seat_get_keyboard(seat); /* NULL check */
      if (app->keyboard) wl_keyboard_add_listener(app->keyboard, &k_keyboard_listener, app);
    }
  } else if (app->keyboard) {
    wl_keyboard_release(app->keyboard);           /* release when capability removed */
    app->keyboard = NULL;
  }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }

static const struct wl_seat_listener k_seat_listener = {
    .capabilities = seat_caps,
    .name = seat_name,
};

/* ---- Layer surface listener ---- */
static void layer_configure(void *data, struct zwlr_layer_surface_v1 *ls,
                            uint32_t serial, uint32_t w, uint32_t h) {
  MshotApp *app = (MshotApp *)data;
  zwlr_layer_surface_v1_ack_configure(ls, serial);
  /* clamp dims to safe bounds (<= MSHOT_MAX_DIM, int32 range) */
  if (w > (uint32_t)MSHOT_MAX_DIM) w = (uint32_t)MSHOT_MAX_DIM;
  if (h > (uint32_t)MSHOT_MAX_DIM) h = (uint32_t)MSHOT_MAX_DIM;
  app->sel_w = (int)w;
  app->sel_h = (int)h;
  app->sel_configured = true;
  render_selection_overlay(app);
}
static void layer_closed(void *data, struct zwlr_layer_surface_v1 *ls) {
  (void)ls;
  MshotApp *app = (MshotApp *)data;
  app->sel_cancelled = true;
  app->sel_done = true;
}

static const struct zwlr_layer_surface_v1_listener k_layer_listener = {
    .configure = layer_configure,
    .closed = layer_closed,
};

/* ---- Screencopy frame listener (handles multi-format + 10-bit/HDR safely) ---- */
static int format_priority(uint32_t fmt, uint32_t *out_bpp) {
  switch (fmt) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:
      *out_bpp = 4;
      return 3;
    case WL_SHM_FORMAT_ABGR8888:
    case WL_SHM_FORMAT_XBGR8888:
      *out_bpp = 4;
      return 2;
    case WL_SHM_FORMAT_XRGB2101010:
    case WL_SHM_FORMAT_ARGB2101010:
    case WL_SHM_FORMAT_XBGR2101010:
    case WL_SHM_FORMAT_ABGR2101010:
      *out_bpp = 4;
      return 2;
    case WL_SHM_FORMAT_RGB888:
    case WL_SHM_FORMAT_BGR888:
      *out_bpp = 3;
      return 1;
    default:
      *out_bpp = 0;
      return 0;
  }
}

static void start_frame_copy(MshotApp *app, struct zwlr_screencopy_frame_v1 *frame) {
  if (app->frame_copied || app->failed) return;
  if (!app->frame_has_buffer) {
    app->failed = true;
    return;
  }
  /* validate sizes; int32 truncation guard for wl_shm */
  if (app->buf_w == 0 || app->buf_h == 0 || app->buf_stride == 0) { app->failed = true; return; }
  if (app->buf_w > (uint32_t)INT32_MAX || app->buf_h > (uint32_t)INT32_MAX ||
      app->buf_stride > (uint32_t)INT32_MAX) { app->failed = true; return; }
  if (app->buf_stride != 0 && app->buf_h > (uint32_t)INT32_MAX / app->buf_stride) {
    app->failed = true; return; /* pre-multiply overflow guard */
  }
  size_t size = (size_t)app->buf_stride * (size_t)app->buf_h;
  if (size == 0 || size > (size_t)INT32_MAX) { app->failed = true; return; }
  int fd = create_shm_file(size);
  if (fd < 0) {
    app->failed = true;
    return;
  }
  void *mem = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (mem == MAP_FAILED) {
    close(fd);
    app->failed = true;
    return;
  }
  struct wl_shm_pool *pool = wl_shm_create_pool(app->shm, fd, (int32_t)size);   /* NULL check */
  if (!pool) {
    munmap(mem, size);           /* clean up app->cap_data/shm on failure */
    close(fd);
    app->failed = true;
    return;
  }
  app->cap_buffer = wl_shm_pool_create_buffer(                                  /* NULL check */
      pool, 0, (int32_t)app->buf_w, (int32_t)app->buf_h,
      (int32_t)app->buf_stride, app->buf_format);
  wl_shm_pool_destroy(pool);
  close(fd);
  if (!app->cap_buffer) {
    munmap(mem, size);           /* clean up app->cap_data/shm on failure */
    app->cap_data = NULL;
    app->cap_size = 0;
    app->failed = true;
    return;
  }
  app->cap_data = mem;
  app->cap_size = size;
  app->frame_copied = true;
  zwlr_screencopy_frame_v1_copy(frame, app->cap_buffer);
}

static void frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame,
                         uint32_t format, uint32_t width, uint32_t height,
                         uint32_t stride) {
  MshotApp *app = (MshotApp *)data;
  if (app->frame_copied) return;

  uint32_t bpp = 0;
  int prio = format_priority(format, &bpp);
  if (prio == 0 || bpp == 0) return;

  if (width == 0 || height == 0 || width > 32768u || height > 32768u ||
      (uint64_t)stride < (uint64_t)width * bpp ||
      (uint64_t)stride * (uint64_t)height > (uint64_t)INT32_MAX) {
    return;
  }

  if (!app->frame_has_buffer || prio > app->buf_priority) {
    app->buf_format = format;
    app->buf_w = width;
    app->buf_h = height;
    app->buf_stride = stride;
    app->buf_priority = prio;
    app->frame_has_buffer = true;
  }

  /* Screencopy v1/v2 do not emit buffer_done — start copy immediately */
  if (app->screencopy_ver < 3) {
    start_frame_copy(app, frame);
  }
}

static void frame_flags(void *data, struct zwlr_screencopy_frame_v1 *f, uint32_t flags) {
  (void)f;
  ((MshotApp *)data)->frame_flags = flags;
}
static void frame_ready(void *data, struct zwlr_screencopy_frame_v1 *f,
                        uint32_t sec_hi, uint32_t sec_lo, uint32_t nsec) {
  (void)f; (void)sec_hi; (void)sec_lo; (void)nsec;
  ((MshotApp *)data)->frame_ready = true;
}
static void frame_failed_cb(void *data, struct zwlr_screencopy_frame_v1 *f) {
  (void)f;
  ((MshotApp *)data)->failed = true;
}
static void frame_damage(void *d, struct zwlr_screencopy_frame_v1 *f,
                         uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
  (void)d; (void)f; (void)x; (void)y; (void)w; (void)h;
}
static void frame_linux_dmabuf(void *d, struct zwlr_screencopy_frame_v1 *f,
                               uint32_t fmt, uint32_t w, uint32_t h) {
  (void)d; (void)f; (void)fmt; (void)w; (void)h;
}
static void frame_buffer_done(void *data, struct zwlr_screencopy_frame_v1 *frame) {
  MshotApp *app = (MshotApp *)data;
  start_frame_copy(app, frame);
}

static const struct zwlr_screencopy_frame_v1_listener k_frame_listener = {
    .buffer = frame_buffer,
    .flags = frame_flags,
    .ready = frame_ready,
    .failed = frame_failed_cb,
    .damage = frame_damage,
    .linux_dmabuf = frame_linux_dmabuf,
    .buffer_done = frame_buffer_done,
};

/* ---- Registry listener ---- */
static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t ver) {
  MshotApp *app = (MshotApp *)data;
  if (strcmp(iface, wl_compositor_interface.name) == 0) {
    if (app->compositor) return;                 /* singleton duplicate guard */
    app->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, ver < 4 ? ver : 4);
  } else if (strcmp(iface, wl_shm_interface.name) == 0) {
    if (app->shm) return;
    app->shm = wl_registry_bind(reg, name, &wl_shm_interface, 1);
  } else if (strcmp(iface, wl_seat_interface.name) == 0 && !app->seat) {
    app->seat = wl_registry_bind(reg, name, &wl_seat_interface, ver < 5 ? ver : 5);
    if (app->seat) wl_seat_add_listener(app->seat, &k_seat_listener, app);
  } else if (strcmp(iface, zwlr_layer_shell_v1_interface.name) == 0) {
    if (app->layer_shell) return;
    app->layer_shell = wl_registry_bind(reg, name, &zwlr_layer_shell_v1_interface, 1);
  } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
    if (app->screencopy) return;
    app->screencopy_ver = ver < 3 ? ver : 3;
    app->screencopy = wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface,
                                       app->screencopy_ver);
  } else if (strcmp(iface, wl_output_interface.name) == 0 && app->output_count < MSHOT_MAX_OUTPUTS) {
    MshotOutput *mo = &app->outputs[app->output_count++];
    memset(mo, 0, sizeof(*mo));
    mo->name_id = name;
    mo->scale = 1;
    mo->wl_out = wl_registry_bind(reg, name, &wl_output_interface, ver < 4 ? ver : 4);
    if (mo->wl_out) wl_output_add_listener(mo->wl_out, &k_output_listener, mo);
  }
}

/* output hot-unplug: remove stale wl_output and fix chosen tracking */
static void reg_global_remove(void *data, struct wl_registry *r, uint32_t name) {
  (void)r;
  MshotApp *app = (MshotApp *)data;
  uint32_t chosen_id = (app->chosen_idx >= 0 && app->chosen_idx < app->output_count)
                       ? app->outputs[app->chosen_idx].name_id : UINT32_MAX;
  for (int i = 0; i < app->output_count; i++) {
    if (app->outputs[i].name_id == name) {
      if (app->outputs[i].wl_out) wl_output_destroy(app->outputs[i].wl_out);
      for (int j = i; j + 1 < app->output_count; j++) app->outputs[j] = app->outputs[j + 1];
      app->output_count--;
      memset(&app->outputs[app->output_count], 0, sizeof(app->outputs[app->output_count]));
      break;
    }
  }
  /* restore chosen index by stable name id */
  app->chosen_idx = 0;
  for (int i = 0; i < app->output_count; i++) {
    if (app->outputs[i].name_id == chosen_id) { app->chosen_idx = i; break; }
  }
  destroy_overlay_buffers(app);   /* overlay target may have changed */
}

static const struct wl_registry_listener k_reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

static cairo_status_t png_stream_write(void *closure, const unsigned char *data, unsigned int length) {
  int fd = *(int *)closure;
  size_t off = 0;
  while (off < length) {
    ssize_t wr = write(fd, data + off, length - off);
    if (wr < 0) { if (errno == EINTR) continue; return CAIRO_STATUS_WRITE_ERROR; }
    if (wr == 0) return CAIRO_STATUS_WRITE_ERROR;
    off += (size_t)wr;
  }
  return CAIRO_STATUS_SUCCESS;
}

static int save_captured_png(const MshotApp *app, const char *out_path) {
  uint32_t bpp = 0;
  if (format_priority(app->buf_format, &bpp) == 0 || bpp == 0) return -1;
  if (!app->cap_data || app->buf_w == 0 || app->buf_h == 0 ||
      app->buf_w > 32768u || app->buf_h > 32768u ||
      (size_t)app->buf_stride < (size_t)app->buf_w * (size_t)bpp ||
      (size_t)app->buf_stride * (size_t)app->buf_h > app->cap_size) {
    return -1;
  }

  int w = (int)app->buf_w;
  int h = (int)app->buf_h;
  int dst_stride = cairo_format_stride_for_width(CAIRO_FORMAT_ARGB32, w);
  if (dst_stride <= 0) return -1;
  unsigned char *pixels = (unsigned char *)calloc((size_t)h, (size_t)dst_stride);
  if (!pixels) return -1;

  bool y_inv = (app->frame_flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
  const unsigned char *src_base = (const unsigned char *)app->cap_data;

  for (int y = 0; y < h; y++) {
    int sy = y_inv ? (h - 1 - y) : y;
    const unsigned char *row = src_base + (size_t)sy * app->buf_stride;
    uint32_t *dst = (uint32_t *)(pixels + (size_t)y * (size_t)dst_stride);
    for (int x = 0; x < w; x++) {
      if (bpp == 3) {
        uint8_t c0 = row[(size_t)x * 3 + 0];
        uint8_t c1 = row[(size_t)x * 3 + 1];
        uint8_t c2 = row[(size_t)x * 3 + 2];
        if (app->buf_format == WL_SHM_FORMAT_RGB888) {
          dst[x] = (0xFFu << 24) | ((uint32_t)c2 << 16) | ((uint32_t)c1 << 8) | (uint32_t)c0;
        } else {
          dst[x] = (0xFFu << 24) | ((uint32_t)c0 << 16) | ((uint32_t)c1 << 8) | (uint32_t)c2;
        }
        continue;
      }

      /* Use memcpy to avoid UBSan alignment faults on arbitrary strides */
      uint32_t p = 0;
      memcpy(&p, row + (size_t)x * 4, sizeof(p));

      switch (app->buf_format) {
        case WL_SHM_FORMAT_XBGR8888:
        case WL_SHM_FORMAT_ABGR8888: {
          uint8_t r = (uint8_t)(p & 0xFFu);
          uint8_t g = (uint8_t)((p >> 8) & 0xFFu);
          uint8_t b = (uint8_t)((p >> 16) & 0xFFu);
          dst[x] = (0xFFu << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
          break;
        }
        case WL_SHM_FORMAT_XRGB2101010:
        case WL_SHM_FORMAT_ARGB2101010: {
          uint8_t r = (uint8_t)(((p >> 20) & 0x3FFu) >> 2);
          uint8_t g = (uint8_t)(((p >> 10) & 0x3FFu) >> 2);
          uint8_t b = (uint8_t)((p & 0x3FFu) >> 2);
          dst[x] = (0xFFu << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
          break;
        }
        case WL_SHM_FORMAT_XBGR2101010:
        case WL_SHM_FORMAT_ABGR2101010: {
          uint8_t r = (uint8_t)((p & 0x3FFu) >> 2);
          uint8_t g = (uint8_t)(((p >> 10) & 0x3FFu) >> 2);
          uint8_t b = (uint8_t)(((p >> 20) & 0x3FFu) >> 2);
          dst[x] = (0xFFu << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | (uint32_t)b;
          break;
        }
        default:
          dst[x] = p | 0xFF000000u;
          break;
      }
    }
  }

  cairo_surface_t *cs = cairo_image_surface_create_for_data(
      pixels, CAIRO_FORMAT_ARGB32, w, h, dst_stride);
  if (!cs || cairo_surface_status(cs) != CAIRO_STATUS_SUCCESS) {
    if (cs) cairo_surface_destroy(cs);
    free(pixels);
    return -1;
  }

  /* safe output: open O_CREAT|O_EXCL|O_NOFOLLOW 0600 (no symlink follow, no clobber)
     + cairo_surface_write_to_png_stream instead of cairo_surface_write_to_png */
  int out_fd = open(out_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (out_fd < 0) { cairo_surface_destroy(cs); free(pixels); return -1; }

  cairo_status_t st = cairo_surface_write_to_png_stream(cs, png_stream_write, &out_fd);
  /* close + fsync best-effort; propagate close error */
  int close_rc = close(out_fd);
  cairo_surface_destroy(cs);
  free(pixels);
  if (close_rc != 0) return -1;
  return st == CAIRO_STATUS_SUCCESS ? 0 : -1;
}

/* bounded-timeout dispatch: prepare_read + poll + read_events + dispatch_pending */
static int mshot_dispatch(struct wl_display *d, int timeout_ms) {
  while (wl_display_prepare_read(d) != 0) {
    if (wl_display_dispatch_pending(d) < 0) return -1;
  }
  if (wl_display_flush(d) < 0 && errno != EAGAIN) { wl_display_cancel_read(d); return -1; }
  struct pollfd pfd = { wl_display_get_fd(d), POLLIN, 0 };
  int pr;
  do { pr = poll(&pfd, 1, timeout_ms); } while (pr < 0 && errno == EINTR);
  if (pr < 0) { wl_display_cancel_read(d); return -1; }
  if (pr == 0) { wl_display_cancel_read(d); return 0; }       /* timeout, no events */
  if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) { wl_display_cancel_read(d); return -1; }
  if (wl_display_read_events(d) < 0) return -1;
  return wl_display_dispatch_pending(d);
}

/* centralized proxy teardown on all exit paths */
static void cleanup(MshotApp *app) {
  if (!app) return;
  if (app->frame_cb) { wl_callback_destroy(app->frame_cb); app->frame_cb = NULL; }
  if (app->frame) { zwlr_screencopy_frame_v1_destroy(app->frame); app->frame = NULL; }
  if (app->cap_buffer) { wl_buffer_destroy(app->cap_buffer); app->cap_buffer = NULL; }
  if (app->cap_data && app->cap_size > 0) { munmap(app->cap_data, app->cap_size); app->cap_data = NULL; app->cap_size = 0; }
  if (app->sel_layer) { zwlr_layer_surface_v1_destroy(app->sel_layer); app->sel_layer = NULL; }
  if (app->sel_surface) { wl_surface_destroy(app->sel_surface); app->sel_surface = NULL; }
  destroy_overlay_buffers(app);
  if (app->pointer) { wl_pointer_release(app->pointer); app->pointer = NULL; }
  if (app->keyboard) { wl_keyboard_release(app->keyboard); app->keyboard = NULL; }
  if (app->seat) { wl_seat_release(app->seat); app->seat = NULL; }
  for (int i = 0; i < app->output_count; i++) {
    if (app->outputs[i].wl_out) { wl_output_destroy(app->outputs[i].wl_out); app->outputs[i].wl_out = NULL; }
  }
  app->output_count = 0;
  if (app->layer_shell) { zwlr_layer_shell_v1_destroy(app->layer_shell); app->layer_shell = NULL; }
  if (app->screencopy) { zwlr_screencopy_manager_v1_destroy(app->screencopy); app->screencopy = NULL; }
  if (app->shm) { wl_shm_destroy(app->shm); app->shm = NULL; }
  if (app->compositor) { wl_compositor_destroy(app->compositor); app->compositor = NULL; }
  if (app->registry) { wl_registry_destroy(app->registry); app->registry = NULL; }
  if (app->display) { wl_display_disconnect(app->display); app->display = NULL; }
}

/* EINTR-safe nanosleep retry */
static void sleep_retry(struct timespec ts) {
  struct timespec rem = ts;
  while (nanosleep(&rem, &rem) != 0 && errno == EINTR) {}
}

static void print_usage(void) {
  printf("Usage: mshot [OPTIONS]\n\n"
         "Native ModernWM Wayland screenshot utility (replaces grim + slurp).\n\n"
         "Options:\n"
         "  --full               Capture full output (default)\n"
         "  --region             Interactive crosshair region selection (click to snap window)\n"
         "  --window             Capture currently focused window via ModernWM IPC\n"
         "  --output NAME        Target specific output name (e.g. DP-1)\n"
         "  --out PATH           Output PNG path (default: ~/Pictures/Screenshots/modernwm-TIMESTAMP.png)\n"
         "  --cursor             Include cursor in capture\n"
         "  --copy               Copy saved PNG image to clipboard via mclip\n"
         "  --no-notify          Disable completion desktop notification\n"
         "  -h, --help           Show this help\n"
         "  -v, --version        Show version\n");
}

static long long now_ms(void);

int main(int argc, char **argv) {
  /* SIGPIPE ignore; install SIGINT/SIGTERM handlers (no SA_RESTART) */
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_IGN;
  sigaction(SIGPIPE, &sa, NULL);
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_quit_signal;
  sa.sa_flags = 0;                 /* no SA_RESTART */
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);

  bool region_mode = false;
  bool window_mode = false;
  bool include_cursor = false;
  bool copy_clip = false;
  bool do_notify = true;
  const char *target_output = NULL;
  const char *out_arg = NULL;

  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (strcmp(a, "-h") == 0 || strcmp(a, "--help") == 0) {
      print_usage();
      return 0;
    } else if (strcmp(a, "-v") == 0 || strcmp(a, "--version") == 0) {
      printf("mshot %s\n", MODERNWM_VERSION);
      return 0;
    } else if (strcmp(a, "--full") == 0) {
      region_mode = false;
      window_mode = false;
    } else if (strcmp(a, "--region") == 0) {
      region_mode = true;
      window_mode = false;
    } else if (strcmp(a, "--window") == 0) {
      window_mode = true;
      region_mode = false;
    } else if (strcmp(a, "--cursor") == 0) {
      include_cursor = true;
    } else if (strcmp(a, "--copy") == 0) {
      copy_clip = true;
    } else if (strcmp(a, "--no-notify") == 0) {
      do_notify = false;
    } else if (strcmp(a, "--output") == 0 && i + 1 < argc) {
      target_output = argv[++i];
    } else if ((strcmp(a, "--out") == 0 || strcmp(a, "-o") == 0) && i + 1 < argc) {
      out_arg = argv[++i];
    } else {
      fprintf(stderr, "[mshot] Unknown option: %s\n", a);
      return 2;
    }
  }

  MshotApp app;
  memset(&app, 0, sizeof(app));
  app.hover_win = -1;
  app.ov_fd = -1;
  app.chosen_idx = 0;
  app.display = wl_display_connect(NULL);
  if (!app.display) {
    fprintf(stderr, "[mshot] Failed to connect to Wayland display.\n");
    return 1;
  }
  app.registry = wl_display_get_registry(app.display);
  if (!app.registry) { fprintf(stderr, "[mshot] wl_display_get_registry failed.\n"); cleanup(&app); return 1; }
  wl_registry_add_listener(app.registry, &k_reg_listener, &app);
  wl_display_roundtrip(app.display);
  wl_display_roundtrip(app.display);

  if (!app.shm || !app.screencopy || app.output_count == 0) {
    fprintf(stderr, "[mshot] Compositor does not expose wlr-screencopy-v1 or outputs.\n");
    cleanup(&app);
    return 1;
  }

  /* unmatched explicitly requested --output => clear diagnostic + non-zero */
  if (target_output && target_output[0]) {
    int found = -1;
    for (int i = 0; i < app.output_count; i++) {
      if (strcmp(app.outputs[i].name, target_output) == 0) { found = i; break; }
    }
    if (found < 0) {
      fprintf(stderr, "[mshot] Requested --output '%s' not found.\n", target_output);
      cleanup(&app);
      return 1;
    }
    app.chosen_idx = found;
    app.chosen_name_id = app.outputs[found].name_id;
  } else {
    app.chosen_idx = 0;
    app.chosen_name_id = app.outputs[0].name_id;
  }

  int rx = 0, ry = 0, rw = 0, rh = 0;
  bool use_region = false;

  if (window_mode) {
    query_ipc_windows(&app);
    const MshotRect *foc = NULL;
    for (int i = 0; i < app.window_count; i++) {
      if (app.windows[i].focused) { foc = &app.windows[i]; break; }
    }
    /* --window with no focused window or IPC failure => error, not full output */
    if (!foc || foc->w < 4 || foc->h < 4) {
      fprintf(stderr, "[mshot] --window requested but no focused window could be resolved.\n");
      cleanup(&app);
      return 1;
    }
    int gx = foc->x, gy = foc->y, gw = foc->w, gh = foc->h;
    /* match output containing the window; chosen becomes that output */
    int oi = match_output_for_rect(&app, gx, gy, gw, gh);
    if (oi >= 0) app.chosen_idx = oi;
    MshotOutput *ch = chosen_output(&app);
    int ox = ch ? ch->x : 0, oy = ch ? ch->y : 0;
    /* subtract output origin before output-local capture_output_region
     * (int64 intermediate: a hostile wl_output origin must not overflow) */
    long long lrx = (long long)gx - ox, lry = (long long)gy - oy;
    if (lrx < INT_MIN || lrx > INT_MAX || lry < INT_MIN || lry > INT_MAX) {
      fprintf(stderr, "[mshot] --window rect out of range.\n");
      cleanup(&app);
      return 1;
    }
    rx = (int)lrx; ry = (int)lry; rw = gw; rh = gh;
    use_region = true;
  } else if (region_mode) {
    if (!app.compositor || !app.layer_shell) {
      fprintf(stderr, "[mshot] Region mode requires wlr-layer-shell-v1.\n");
      cleanup(&app);
      return 1;
    }
    query_ipc_windows(&app);

    app.sel_surface = wl_compositor_create_surface(app.compositor);   /* NULL check */
    if (!app.sel_surface) {
      fprintf(stderr, "[mshot] wl_compositor_create_surface failed.\n");
      cleanup(&app); return 1;
    }
    MshotOutput *ch = chosen_output(&app);
    app.sel_layer = zwlr_layer_shell_v1_get_layer_surface(            /* NULL check */
        app.layer_shell, app.sel_surface, ch ? ch->wl_out : NULL,
        ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "modernwm-mshot");
    if (!app.sel_layer) {
      fprintf(stderr, "[mshot] zwlr_layer_shell_v1_get_layer_surface failed.\n");
      cleanup(&app); return 1;
    }
    zwlr_layer_surface_v1_set_anchor(app.sel_layer,
        ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM |
        ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT);
    zwlr_layer_surface_v1_set_exclusive_zone(app.sel_layer, -1);
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        app.sel_layer, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE);
    zwlr_layer_surface_v1_add_listener(app.sel_layer, &k_layer_listener, &app);
    wl_surface_commit(app.sel_surface);

    /* bounded dispatch + signal-aware */
    long long start = now_ms();
    while (!app.sel_done && !g_quit) {
      if (mshot_dispatch(app.display, 200) < 0) break;
      if (now_ms() - start > MSHOT_CAPTURE_TIMEOUT_MS) break;   /* bounded */
    }

    destroy_overlay_buffers(&app);
    if (app.frame_cb) { wl_callback_destroy(app.frame_cb); app.frame_cb = NULL; }
    zwlr_layer_surface_v1_destroy(app.sel_layer); app.sel_layer = NULL;
    wl_surface_destroy(app.sel_surface); app.sel_surface = NULL;
    wl_display_roundtrip(app.display);

    if (app.sel_cancelled || g_quit) { cleanup(&app); return 0; }

    rx = app.sel_x0 < app.sel_x1 ? app.sel_x0 : app.sel_x1;
    ry = app.sel_y0 < app.sel_y1 ? app.sel_y0 : app.sel_y1;
    rw = abs(app.sel_x1 - app.sel_x0);
    rh = abs(app.sel_y1 - app.sel_y0);
    if (rw < 4 || rh < 4) { cleanup(&app); return 0; }
    use_region = true;

    /* wl_display_roundtrip to sync unmap; EINTR-safe short settle delay */
    wl_display_roundtrip(app.display);
    struct timespec ts = { 0, 35000000L };
    sleep_retry(ts);
  }

  MshotOutput *chosen = chosen_output(&app);
  if (!chosen) { fprintf(stderr, "[mshot] no usable output.\n"); cleanup(&app); return 1; }

  if (use_region) {
    app.frame = zwlr_screencopy_manager_v1_capture_output_region(   /* NULL check */
        app.screencopy, include_cursor ? 1 : 0, chosen->wl_out, rx, ry, rw, rh);
  } else {
    app.frame = zwlr_screencopy_manager_v1_capture_output(          /* NULL check */
        app.screencopy, include_cursor ? 1 : 0, chosen->wl_out);
  }
  if (!app.frame) {
    fprintf(stderr, "[mshot] screencopy frame creation failed.\n");
    cleanup(&app); return 1;
  }
  zwlr_screencopy_frame_v1_add_listener(app.frame, &k_frame_listener, &app);

  /* bounded capture loop + signal handling */
  {
    long long start = now_ms();
    while (!app.frame_ready && !app.failed && !g_quit) {
      if (mshot_dispatch(app.display, 200) < 0) break;
      if (now_ms() - start > MSHOT_CAPTURE_TIMEOUT_MS) { app.failed = true; break; }
    }
  }

  int rc = 1;
  char out_path[512];
  if (out_arg && out_arg[0]) {
    if (snprintf_checked(out_path, sizeof(out_path), "%s", out_arg) != 0) {   /* truncation check */
      fprintf(stderr, "[mshot] output path too long.\n");
      cleanup(&app); return 1;
    }
  } else {
    /* refuse world-writable /tmp fallback */
    const char *home = getenv("HOME");
    if (!home || !home[0]) {
      fprintf(stderr, "[mshot] HOME is unset; refusing /tmp fallback. Set HOME or use --out.\n");
      cleanup(&app); return 1;
    }
    char dir[400];
    if (snprintf_checked(dir, sizeof(dir), "%s/Pictures/Screenshots", home) != 0) {  /* truncation check */
      fprintf(stderr, "[mshot] screenshot directory path too long.\n");
      cleanup(&app); return 1;
    }
    ensure_dir_p(dir);
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char ts_buf[32];
    strftime(ts_buf, sizeof(ts_buf), "%Y%m%d-%H%M%S", &tm_now);
    if (snprintf_checked(out_path, sizeof(out_path), "%s/modernwm-%s.png", dir, ts_buf) != 0) {  /* truncation check */
      fprintf(stderr, "[mshot] output path too long.\n");
      cleanup(&app); return 1;
    }
  }

  if (app.frame_ready && !app.failed) {
    if (save_captured_png(&app, out_path) == 0) {
      printf("%s\n", out_path);
      rc = 0;
      if (copy_clip) {
        char *clip_argv[] = { "mclip", "--copy-file", out_path, "image/png", NULL };
        spawn_helper(clip_argv, true);
      }
      if (do_notify) {
        char *notif_argv[] = {
            "mnotify", "--send", "Screenshot Saved", out_path,
            "--app", "mshot", "--timeout", "3500", NULL };
        spawn_helper(notif_argv, true);
      }
    } else {
      fprintf(stderr, "[mshot] Failed to write PNG '%s'.\n", out_path);
    }
  } else {
    fprintf(stderr, "[mshot] Screencopy capture failed.\n");
  }

  cleanup(&app);
  return rc;
}

/* monotonic ms helper */
static long long now_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}