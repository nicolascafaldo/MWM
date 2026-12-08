/*
 * mclip — ModernWM Native Wayland Clipboard Persistence & History Manager
 *
 * Replaces wl-clipboard + cliphist with a single first-party C11 tool:
 *   - Uses wlr-data-control-unstable-v1 to observe and serve clipboard selections
 *   - Stores bounded text history in $XDG_STATE_HOME/modernwm/clipboard.db (0600)
 *   - Respects ModernWM workspace sandbox clipboard isolation (skips saving
 *     selections from isolated sandboxed workspaces, supports --sandbox-paste)
 *   - Supports --daemon, --copy, --copy-file, --paste, --list, --select N, --clear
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
#include "wlr-data-control-unstable-v1-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>

#define MCLIP_MAX_HISTORY 50
#define MCLIP_MAX_ENTRY_BYTES (256 * 1024)
#define MCLIP_READ_TIMEOUT_MS 1500

static volatile sig_atomic_t g_running = 1;
static void handle_sig(int sig) { (void)sig; g_running = 0; }

/* sigaction WITHOUT SA_RESTART so blocked syscalls return EINTR */
static void install_sig(int sig, void (*handler)(int)) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0; /* no SA_RESTART */
  sigaction(sig, &sa, NULL);
}

static int64_t monotonic_ms(void); /* defined below; used by ipc_query */

typedef struct {
  char **items;
  size_t count;
} MclipHistory;

typedef struct {
  struct wl_display *display;
  struct wl_registry *registry;
  struct wl_seat *seat;
  struct zwlr_data_control_manager_v1 *mgr;
  struct zwlr_data_control_device_v1 *dev;
  struct zwlr_data_control_source_v1 *src;

  /* per-offer tracking list (no single global pending_offer) */
  struct OfferInfo *offers;

  /* Serving mode payload */
  unsigned char *serve_data;
  size_t serve_len;
  bool serve_cancelled;

  /* Paste mode */
  bool paste_mode;
  bool paste_done;

  /* Daemon history */
  char db_path[512];
  MclipHistory hist;
} MclipApp;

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

static bool ipc_query(const char *cmd, char *out, size_t cap) {
  if (!out || cap == 0) return false;
  out[0] = '\0';
  const char *sock = getenv("MODERNWM_IPC_SOCK");
  if (!sock || !sock[0]) return false;
  /* verify socket type + UID ownership before connect() */
  struct stat sst;
  if (lstat(sock, &sst) != 0 || !S_ISSOCK(sst.st_mode) || sst.st_uid != getuid()) return false;
  char token[33];
  if (!ipc_load_token(sock, token, sizeof(token))) return false;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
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
    return false;
  }

  char req[320];
  int nw = snprintf(req, sizeof(req), "MWM1 %s %s\n", token, cmd);
  if (nw <= 0 || (size_t)nw >= sizeof(req) || send(fd, req, (size_t)nw, MSG_NOSIGNAL) != nw) {
    close(fd);
    return false;
  }

  /* Overall 300 ms read deadline (not per-recv): a peer dripping one byte
   * every <300 ms must not stall us indefinitely. Re-arm SO_RCVTIMEO with
   * the remaining budget before each recv. */
  size_t total = 0;
  int64_t deadline = monotonic_ms() + 300;
  while (total + 1 < cap) {
    int64_t rem = deadline - monotonic_ms();
    if (rem <= 0) break;
    struct timeval rtv = {.tv_sec = (time_t)(rem / 1000),
                          .tv_usec = (suseconds_t)((rem % 1000) * 1000)};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
    ssize_t n = recv(fd, out + total, cap - 1 - total, 0);
    if (n > 0) total += (size_t)n;
    else if (n < 0 && errno == EINTR) continue;
    else break;
  }
  out[total] = '\0';
  close(fd);
  return total > 0;
}

/* return pointer past a JSON string (opening quote at s), honoring backslash escapes */
static const char *json_str_end(const char *s) {
  if (!s || *s != '"') return s;
  for (const char *p = s + 1; *p; p++) {
    if (*p == '\\') { if (p[1]) p++; continue; }
    if (*p == '"') return p + 1;
  }
  return s + strlen(s);
}
/* return pointer past matching '}' (string + brace aware) */
static const char *json_obj_end(const char *s) {
  if (!s || *s != '{') return NULL;
  int depth = 0;
  for (const char *p = s; *p; p++) {
    if (*p == '"') { p = json_str_end(p); if (!*p) return NULL; p--; continue; }
    if (*p == '{') depth++;
    else if (*p == '}') { depth--; if (depth == 0) return p + 1; }
  }
  return NULL;
}

/* Returns true if the currently active workspace is sandboxed with non-shared
 * clipboard. FAILS CLOSED: any IPC/parse/malloc failure, or no positively
 * identified active workspace, returns true (treat as isolated) so the caller
 * skips persisting the offer to the host history DB. Only a positively
 * identified active workspace with sandbox mode "off", or a sandboxed one with
 * clipboard "shared", returns false. */
static bool active_workspace_clipboard_is_isolated(void) {
  char buf[16384];
  if (!ipc_query("get_workspaces", buf, sizeof(buf))) return true;
  const char *p = buf;
  const char *end_all = buf + strlen(buf);
  /* Server wraps the list in {"workspaces":[...]}; seek the array inside the
   * outer object (mirror mbar's parse_ipc_workspaces). Scanning from the
   * first '{' would match the whole outer object and conflate every
   * workspace's active/sandbox flags into one blob. */
  if (*p == '{') {
    const char *wv = strstr(p, "\"workspaces\"");
    if (!wv) return true;
    const char *q = wv + strlen("\"workspaces\"");
    while (q < end_all && (*q == ' ' || *q == '\t' || *q == ':')) q++;
    if (q >= end_all || *q != '[') return true;
    p = q + 1;
  } else if (*p == '[') {
    p++;
  } else {
    return true;
  }
  while (p < end_all) {
    const char *obj_start = NULL;
    for (const char *q = p; q < end_all; q++) {
      if (*q == '"') { q = json_str_end(q); if (q >= end_all) break; q--; continue; }
      if (*q == ']') break; /* end of workspaces array: no active ws found */
      if (*q == '{') { obj_start = q; break; }
    }
    if (!obj_start) break;
    const char *end = json_obj_end(obj_start);
    if (!end) return true;
    size_t olen = (size_t)(end - obj_start);
    /* copy chunk (no fixed 1024 cutoff) */
    char *obj = (char *)malloc(olen + 1);
    if (!obj) return true;
    memcpy(obj, obj_start, olen); obj[olen] = '\0';
    bool is_active = (strstr(obj, "\"active\":true") != NULL || strstr(obj, "\"active\": true") != NULL);
    if (!is_active) { free(obj); p = end; continue; }
    bool mode_off = (strstr(obj, "\"sandbox_mode\":\"off\"") != NULL ||
                     strstr(obj, "\"sandbox_mode\": \"off\"") != NULL);
    bool sandboxed = (strstr(obj, "\"sandbox_mode\":\"ephemeral\"") != NULL ||
                      strstr(obj, "\"sandbox_mode\":\"persistent\"") != NULL ||
                      strstr(obj, "\"sandbox_mode\":\"unknown\"") != NULL ||
                      strstr(obj, "\"sandbox_mode\": \"ephemeral\"") != NULL ||
                      strstr(obj, "\"sandbox_mode\": \"persistent\"") != NULL ||
                      strstr(obj, "\"sandbox_mode\": \"unknown\"") != NULL);
    bool shared = (strstr(obj, "\"sandbox_clipboard\":\"shared\"") != NULL ||
                   strstr(obj, "\"sandbox_clipboard\": \"shared\"") != NULL);
    free(obj);
    if (mode_off) return false;
    if (!sandboxed) return true; /* active ws, mode missing/unrecognised: fail closed */
    return !shared;
  }
  return true; /* no active workspace positively identified: fail closed */
}

static bool resolve_db_path(char *out, size_t cap) {
  if (!out || cap == 0) return false;
  out[0] = '\0';
  const char *xdg = getenv("XDG_STATE_HOME");
  const char *home = getenv("HOME");
  char pwdbuf[460];
  if ((!xdg || xdg[0] != '/') && (!home || !home[0])) {
    /* fail closed rather than falling back to world-writable /tmp */
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_dir && pw->pw_dir[0]) {
      if (snprintf(pwdbuf, sizeof(pwdbuf), "%s", pw->pw_dir) >= (int)sizeof(pwdbuf)) return false;
      home = pwdbuf;
    } else {
      return false;
    }
  }
  char dir[460];
  int dn;
  if (xdg && xdg[0] == '/') dn = snprintf(dir, sizeof(dir), "%s/modernwm", xdg);
  else dn = snprintf(dir, sizeof(dir), "%s/.local/state/modernwm", home);
  if (dn <= 0 || (size_t)dn >= sizeof(dir)) return false; /* truncation */
  char tmp[460];
  if (snprintf(tmp, sizeof(tmp), "%s", dir) >= (int)sizeof(tmp)) return false;
  for (char *p = tmp + 1; *p; p++) {
    if (*p == '/') { *p = '\0'; (void)mkdir(tmp, 0700); *p = '/'; }
  }
  (void)mkdir(tmp, 0700);
  int on = snprintf(out, cap, "%s/clipboard.db", dir);
  if (on <= 0 || (size_t)on >= cap) { out[0] = '\0'; return false; }
  return true;
}

static void history_free(MclipHistory *h) {
  for (size_t i = 0; i < h->count; i++) free(h->items[i]);
  free(h->items);
  h->items = NULL;
  h->count = 0;
}

#define MCLIP_DB_MAGIC 0x4D434C50u  /* 'MCLP' */
#define MCLIP_DB_VERSION 1u
static void history_load(MclipHistory *h, const char *path) {
  history_free(h);
  if (!path || !path[0]) return;
  int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC); /* no symlink following */
  if (fd < 0) return;
  FILE *f = fdopen(fd, "rb");
  if (!f) { close(fd); return; }
  uint32_t magic = 0, version = 0, count = 0;
  if (fread(&magic, sizeof(magic), 1, f) != 1 || magic != MCLIP_DB_MAGIC ||
      fread(&version, sizeof(version), 1, f) != 1 || version != MCLIP_DB_VERSION ||
      fread(&count, sizeof(count), 1, f) != 1 || count > MCLIP_MAX_HISTORY) {
    fclose(f);
    return;
  }
  h->items = (char **)calloc(count, sizeof(char *));
  if (!h->items) {
    fclose(f);
    return;
  }
  for (uint32_t i = 0; i < count; i++) {
    uint32_t len = 0;
    if (fread(&len, sizeof(len), 1, f) != 1 || len == 0 || len > MCLIP_MAX_ENTRY_BYTES) break;
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) break;
    if (fread(buf, 1, len, f) != len) {
      free(buf);
      break;
    }
    buf[len] = '\0';
    h->items[h->count++] = buf;
  }
  fclose(f);
}

static bool history_save(const MclipHistory *h, const char *path) {
  if (!path || !path[0]) return false;
  size_t total = 3 * sizeof(uint32_t); /* magic + version + count */
  for (size_t i = 0; i < h->count; i++) total += sizeof(uint32_t) + strlen(h->items[i]);
  unsigned char *blob = (unsigned char *)malloc(total);
  if (!blob) return false;
  unsigned char *p = blob;
  uint32_t magic = MCLIP_DB_MAGIC, version = MCLIP_DB_VERSION, cnt = (uint32_t)h->count;
  memcpy(p, &magic, sizeof(magic)); p += sizeof(magic);
  memcpy(p, &version, sizeof(version)); p += sizeof(version);
  memcpy(p, &cnt, sizeof(cnt)); p += sizeof(cnt);
  for (size_t i = 0; i < h->count; i++) {
    uint32_t len = (uint32_t)strlen(h->items[i]);
    memcpy(p, &len, sizeof(len)); p += sizeof(len);
    memcpy(p, h->items[i], len); p += len;
  }
  bool ok = modernwm_write_file_atomic(path, (const char *)blob, total);
  free(blob);
  if (!ok) fprintf(stderr, "[mclip] history_save failed for '%s'\n", path);
  return ok;
}

static void history_push(MclipHistory *h, const char *text) {
  if (!text || !text[0]) return;
  for (size_t i = 0; i < h->count; i++) {
    if (strcmp(h->items[i], text) == 0) {
      if (i == 0) return;
      char *existing = h->items[i];
      memmove(&h->items[1], &h->items[0], i * sizeof(char *));
      h->items[0] = existing;
      return;
    }
  }
  char *dup = strdup(text);
  if (!dup) return;
  if (h->count == MCLIP_MAX_HISTORY) {
    free(h->items[h->count - 1]);
    memmove(&h->items[1], &h->items[0], (h->count - 1) * sizeof(char *));
    h->items[0] = dup;
  } else {
    char **next = (char **)realloc(h->items, (h->count + 1) * sizeof(char *));
    if (!next) {
      free(dup);
      return;
    }
    h->items = next;
    memmove(&h->items[1], &h->items[0], h->count * sizeof(char *));
    h->items[0] = dup;
    h->count++;
  }
}

static int64_t monotonic_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000LL + (int64_t)ts.tv_nsec / 1000000LL;
}

static char *read_offer_text(MclipApp *app, struct zwlr_data_control_offer_v1 *offer,
                             const char *mime) {
  int fds[2];
  if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) < 0) return NULL;
  zwlr_data_control_offer_v1_receive(offer, mime, fds[1]);
  wl_display_flush(app->display);
  close(fds[1]);

  size_t cap = 4096;
  size_t len = 0;
  char *buf = (char *)malloc(cap);
  if (!buf) {
    close(fds[0]);
    return NULL;
  }

  int64_t deadline = monotonic_ms() + MCLIP_READ_TIMEOUT_MS;
  for (;;) {
    if (len + 1 >= MCLIP_MAX_ENTRY_BYTES) break;
    if (len + 1024 >= cap) {
      size_t ncap = cap * 2;
      if (ncap > MCLIP_MAX_ENTRY_BYTES) ncap = MCLIP_MAX_ENTRY_BYTES;
      char *nb = (char *)realloc(buf, ncap);
      if (!nb) break;
      buf = nb;
      cap = ncap;
    }
    int64_t rem = deadline - monotonic_ms();
    if (rem <= 0) break;

    struct pollfd pfd = {.fd = fds[0], .events = POLLIN};
    int pr = poll(&pfd, 1, (int)rem);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) break; /* Timed out waiting for client */

    ssize_t n = read(fds[0], buf + len, cap - 1 - len);
    if (n > 0) {
      len += (size_t)n;
    } else if (n == 0) {
      break;
    } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
  close(fds[0]);
  buf[len] = '\0';
  return buf;
}

/* ---- wlr-data-control listeners ---- */
typedef struct OfferInfo {
  struct zwlr_data_control_offer_v1 *offer;
  bool has_utf8;
  bool has_plain;
  char utf8_mime[64];   /* exact offered mime string */
  char plain_mime[32];
  struct OfferInfo *next;
} OfferInfo;

static void offer_mime(void *data, struct zwlr_data_control_offer_v1 *offer, const char *mime) {
  (void)offer;
  OfferInfo *info = (OfferInfo *)data;
  if (!info || !mime) return;
  /* prefer text/plain;charset=utf-8, then UTF8_STRING, then text/plain */
  if (strcmp(mime, "text/plain;charset=utf-8") == 0) {
    info->has_utf8 = true;
    snprintf(info->utf8_mime, sizeof(info->utf8_mime), "%s", "text/plain;charset=utf-8");
  } else if (strcmp(mime, "UTF8_STRING") == 0) {
    if (!info->has_utf8) {
      info->has_utf8 = true;
      snprintf(info->utf8_mime, sizeof(info->utf8_mime), "%s", "UTF8_STRING");
    }
  } else if (strcmp(mime, "text/plain") == 0) {
    info->has_plain = true;
    snprintf(info->plain_mime, sizeof(info->plain_mime), "%s", "text/plain");
  }
}

static const struct zwlr_data_control_offer_v1_listener k_offer_listener = {
    .offer = offer_mime,
};

static OfferInfo *offer_find(MclipApp *app, struct zwlr_data_control_offer_v1 *offer) {
  for (OfferInfo *it = app->offers; it; it = it->next)
    if (it->offer == offer) return it;
  return NULL;
}
static void offer_remove(MclipApp *app, OfferInfo *info) {
  OfferInfo **pp = &app->offers;
  while (*pp) { if (*pp == info) { *pp = info->next; return; } pp = &(*pp)->next; }
}
static void offer_drop(MclipApp *app, struct zwlr_data_control_offer_v1 *offer) {
  OfferInfo *info = offer_find(app, offer);
  if (info) { offer_remove(app, info); free(info); }
}

static void dev_data_offer(void *data, struct zwlr_data_control_device_v1 *dev,
                           struct zwlr_data_control_offer_v1 *offer) {
  (void)dev;
  MclipApp *app = (MclipApp *)data;
  if (!offer) return;
  OfferInfo *info = (OfferInfo *)calloc(1, sizeof(*info));
  if (!info) { zwlr_data_control_offer_v1_destroy(offer); return; }
  info->offer = offer;
  info->next = app->offers;
  app->offers = info;
  zwlr_data_control_offer_v1_add_listener(offer, &k_offer_listener, info);
}

static void dev_selection(void *data, struct zwlr_data_control_device_v1 *dev,
                          struct zwlr_data_control_offer_v1 *offer) {
  (void)dev;
  MclipApp *app = (MclipApp *)data;
  if (!offer) {
    if (app->paste_mode) app->paste_done = true;
    return;
  }
  OfferInfo *info = offer_find(app, offer);
  const char *mime = NULL;
  if (info) {
    if (info->has_utf8 && info->utf8_mime[0]) mime = info->utf8_mime;
    else if (info->has_plain && info->plain_mime[0]) mime = info->plain_mime;
  }
  if (mime) {
    /* Persistence (daemon) is gated by the fail-closed active-workspace check
     * above. --paste intentionally bypasses that check: cross-domain refusal
     * for paste is enforced compositor-side, where mwm_clipboard_sync_for_focus
     * clears a selection whose tagged owner domain may not transfer to the
     * newly focused window before a host client can read it. Data-control
     * offers carry no owner metadata and there is no IPC query for the
     * compositor's clip_owner_ws, so mclip cannot re-check owner domain here.
     * Residual: a selection set by an unfocused client while a host window is
     * already focused is tagged with the focused domain compositor-side (see
     * selection_source_caller_domain) and is not caught by either gate. */
    if (app->paste_mode || !active_workspace_clipboard_is_isolated()) {
      char *txt = read_offer_text(app, offer, mime);
      if (txt) {
        if (app->paste_mode) {
          (void)fwrite(txt, 1, strlen(txt), stdout);
          fflush(stdout);
        } else if (txt[0]) {
          history_push(&app->hist, txt);
          history_save(&app->hist, app->db_path);
        }
        free(txt);
      }
    }
  }
  zwlr_data_control_offer_v1_destroy(offer);
  offer_drop(app, offer);
  if (app->paste_mode) app->paste_done = true;
}

static void dev_finished(void *data, struct zwlr_data_control_device_v1 *dev) {
  (void)dev;
  MclipApp *app = (MclipApp *)data;
  app->paste_done = true;
  g_running = 0;
}

static void dev_primary_selection(void *data, struct zwlr_data_control_device_v1 *dev,
                                  struct zwlr_data_control_offer_v1 *offer) {
  (void)dev;
  MclipApp *app = (MclipApp *)data;
  if (offer) {
    zwlr_data_control_offer_v1_destroy(offer);
    offer_drop(app, offer);
  }
}

static const struct zwlr_data_control_device_v1_listener k_dev_listener = {
    .data_offer = dev_data_offer,
    .selection = dev_selection,
    .finished = dev_finished,
    .primary_selection = dev_primary_selection,
};

static void src_send(void *data, struct zwlr_data_control_source_v1 *src,
                     const char *mime, int32_t fd) {
  (void)src; (void)mime;
  MclipApp *app = (MclipApp *)data;
  /* nonblocking + bounded poll deadline so a stalled recipient can't hang us */
  int fl = fcntl(fd, F_GETFL, 0);
  if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  size_t sent = 0;
  int64_t deadline = monotonic_ms() + 1000;
  while (sent < app->serve_len) {
    ssize_t w = write(fd, app->serve_data + sent, app->serve_len - sent);
    if (w > 0) { sent += (size_t)w; continue; }
    if (w < 0 && errno == EINTR) continue;
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      int64_t rem = deadline - monotonic_ms();
      if (rem <= 0) break;
      struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
      int pr = poll(&pfd, 1, (int)rem);
      if (pr <= 0) break;
      continue;
    }
    break;
  }
  close(fd);
}

static void src_cancelled(void *data, struct zwlr_data_control_source_v1 *src) {
  (void)src;
  ((MclipApp *)data)->serve_cancelled = true;
}

static const struct zwlr_data_control_source_v1_listener k_src_listener = {
    .send = src_send,
    .cancelled = src_cancelled,
};

static void reg_global(void *data, struct wl_registry *reg, uint32_t name,
                       const char *iface, uint32_t ver) {
  MclipApp *app = (MclipApp *)data;
  if (strcmp(iface, wl_seat_interface.name) == 0 && !app->seat) {
    app->seat = wl_registry_bind(reg, name, &wl_seat_interface, 1);
  } else if (strcmp(iface, zwlr_data_control_manager_v1_interface.name) == 0) {
    app->mgr = wl_registry_bind(reg, name, &zwlr_data_control_manager_v1_interface,
                                ver < 2 ? ver : 2);
  }
}
static void reg_global_remove(void *d, struct wl_registry *r, uint32_t n) {
  (void)d; (void)r; (void)n;
}

static const struct wl_registry_listener k_reg_listener = {
    .global = reg_global,
    .global_remove = reg_global_remove,
};

/* standard libwayland read pattern + poll; returns false on error */
static bool wl_pump(MclipApp *app, int timeout_ms) {
  while (wl_display_prepare_read(app->display) != 0) {
    if (wl_display_dispatch_pending(app->display) < 0) return false;
  }
  if (wl_display_flush(app->display) < 0 && errno != EAGAIN) {
    wl_display_cancel_read(app->display);
    return false;
  }
  int fd = wl_display_get_fd(app->display);
  struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
  int pr;
  do { pr = poll(&pfd, 1, timeout_ms); } while (pr < 0 && errno == EINTR && g_running);
  if (pr < 0) { wl_display_cancel_read(app->display); return false; }
  if (pr > 0 && (pfd.revents & POLLIN)) {
    if (wl_display_read_events(app->display) < 0) return false;
  } else {
    wl_display_cancel_read(app->display);
    if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP))) return false;
  }
  if (wl_display_dispatch_pending(app->display) < 0) return false;
  return true;
}

static void mclip_disconnect(MclipApp *app) {
  /* drop any unconsumed offers */
  while (app->offers) {
    OfferInfo *n = app->offers->next;
    if (app->offers->offer) zwlr_data_control_offer_v1_destroy(app->offers->offer);
    free(app->offers);
    app->offers = n;
  }
  if (app->dev) { zwlr_data_control_device_v1_destroy(app->dev); app->dev = NULL; }
  if (app->src) { zwlr_data_control_source_v1_destroy(app->src); app->src = NULL; }
  if (app->mgr) { zwlr_data_control_manager_v1_destroy(app->mgr); app->mgr = NULL; }
  if (app->seat) { wl_seat_destroy(app->seat); app->seat = NULL; }
  if (app->registry) { wl_registry_destroy(app->registry); app->registry = NULL; }
  if (app->display) { wl_display_disconnect(app->display); app->display = NULL; }
}

static int connect_data_control(MclipApp *app) {
  app->display = wl_display_connect(NULL);
  if (!app->display) {
    fprintf(stderr, "[mclip] Failed to connect to Wayland display.\n");
    return -1;
  }
  app->registry = wl_display_get_registry(app->display);
  wl_registry_add_listener(app->registry, &k_reg_listener, app);
  wl_display_roundtrip(app->display);
  if (!app->seat || !app->mgr) {
    fprintf(stderr, "[mclip] Compositor does not expose wlr-data-control-v1.\n");
    mclip_disconnect(app);
    return -1;
  }
  app->dev = zwlr_data_control_manager_v1_get_data_device(app->mgr, app->seat);
  if (!app->dev) {
    fprintf(stderr, "[mclip] zwlr_data_control_manager_v1_get_data_device failed.\n");
    mclip_disconnect(app);
    return -1;
  }
  return 0;
}

static int serve_payload(MclipApp *app, const unsigned char *data, size_t len, const char *mime) {
  if (connect_data_control(app) < 0) return 1;
  app->serve_data = (unsigned char *)malloc(len + 1);
  if (!app->serve_data) { mclip_disconnect(app); return 1; }
  memcpy(app->serve_data, data, len);
  app->serve_len = len;

  app->src = zwlr_data_control_manager_v1_create_data_source(app->mgr);
  if (!app->src) {
    fprintf(stderr, "[mclip] zwlr_data_control_manager_v1_create_data_source failed.\n");
    free(app->serve_data); app->serve_data = NULL;
    mclip_disconnect(app);
    return 1;
  }
  zwlr_data_control_source_v1_add_listener(app->src, &k_src_listener, app);
  zwlr_data_control_source_v1_offer(app->src, mime);
  if (strcmp(mime, "text/plain;charset=utf-8") == 0) {
    zwlr_data_control_source_v1_offer(app->src, "text/plain");
    zwlr_data_control_source_v1_offer(app->src, "UTF8_STRING");
  }
  zwlr_data_control_device_v1_set_selection(app->dev, app->src);
  wl_display_flush(app->display);

  /* Double-fork and detach stdio to /dev/null so command substitutions never hang
   * waiting for EOF and no zombie child is left behind. */
  pid_t pid = fork();
  if (pid < 0) {
    free(app->serve_data); app->serve_data = NULL;
    mclip_disconnect(app);
    return 1;
  }
  if (pid > 0) {
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    free(app->serve_data); app->serve_data = NULL;
    while (app->offers) { OfferInfo *n = app->offers->next; free(app->offers); app->offers = n; }
    /* Do NOT send zwlr_data_control_*_destroy on the shared socket — the forked
     * background daemon owns those Wayland objects and serves the selection. */
    if (app->display) {
      wl_display_disconnect(app->display);
      app->display = NULL;
    }
    return 0;
  }

  setsid();
  pid_t pid2 = fork();
  if (pid2 < 0) _exit(1);
  if (pid2 > 0) _exit(0);

  int devnull = open("/dev/null", O_RDWR);
  if (devnull >= 0) {
    dup2(devnull, STDIN_FILENO);
    dup2(devnull, STDOUT_FILENO);
    dup2(devnull, STDERR_FILENO);
    if (devnull > STDERR_FILENO) close(devnull);
  }

  while (g_running && !app->serve_cancelled && wl_pump(app, -1)) {}

  free(app->serve_data); app->serve_data = NULL;
  mclip_disconnect(app);
  _exit(0);
}

static void print_usage(void) {
  printf("Usage: mclip [MODE]\n\n"
         "Native ModernWM Wayland clipboard manager (replaces wl-clipboard + cliphist).\n\n"
         "Modes:\n"
         "  --daemon                  Watch clipboard and persist history\n"
         "  --copy [TEXT]             Copy TEXT (or stdin if omitted) to clipboard\n"
         "  --copy-file PATH [MIME]   Copy file bytes (e.g. image/png) to clipboard\n"
         "  --paste                   Print current clipboard text to stdout\n"
         "  --sandbox-paste           Request one-way host-to-sandbox clipboard paste via IPC\n"
         "  --list                    List saved clipboard history entries\n"
         "  --select INDEX            Promote history entry INDEX (0-based) to clipboard\n"
         "  --clear                   Clear saved clipboard history\n"
         "  -h, --help                Show this help\n");
}

int main(int argc, char **argv) {
  install_sig(SIGINT, handle_sig);
  install_sig(SIGTERM, handle_sig);
  { struct sigaction sa; memset(&sa,0,sizeof(sa)); sa.sa_handler=SIG_IGN; sigaction(SIGPIPE,&sa,NULL); }

  MclipApp app;
  memset(&app, 0, sizeof(app));
  if (!resolve_db_path(app.db_path, sizeof(app.db_path))) app.db_path[0] = '\0';

  if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
    print_usage();
    return 0;
  }

  if (strcmp(argv[1], "--clear") == 0) {
    (void)unlink(app.db_path);
    return 0;
  }

  if (strcmp(argv[1], "--sandbox-paste") == 0) {
    char resp[256];
    if (ipc_query("sandbox_clipboard_paste", resp, sizeof(resp)) &&
        (strstr(resp, "\"ok\":true") || strstr(resp, "\"ok\": true"))) {
      return 0;
    }
    fprintf(stderr, "[mclip] One-way sandbox paste failed or unavailable.\n");
    return 1;
  }

  if (strcmp(argv[1], "--list") == 0) {
    history_load(&app.hist, app.db_path);
    for (size_t i = 0; i < app.hist.count; i++) {
      printf("%zu\t", i);
      for (const char *p = app.hist.items[i]; *p && (p - app.hist.items[i]) < 96; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '\n' || c == '\r' || c == '\t') putchar(' ');
        else if (c >= 0x20 && c != 0x7F) putchar((int)c);
      }
      putchar('\n');
    }
    history_free(&app.hist);
    return 0;
  }

  if (strcmp(argv[1], "--select") == 0) {
    if (argc < 3 || !argv[2][0] || argv[2][0] == '-') {
      fprintf(stderr, "[mclip] --select requires a non-negative history INDEX argument.\n");
      return 2;
    }
    char *endp = NULL;
    errno = 0;
    unsigned long raw_idx = strtoul(argv[2], &endp, 10);
    if (errno != 0 || !endp || *endp != '\0') {
      fprintf(stderr, "[mclip] Invalid history index '%s'.\n", argv[2]);
      return 2;
    }
    size_t idx = (size_t)raw_idx;
    history_load(&app.hist, app.db_path);
    if (idx >= app.hist.count) {
      fprintf(stderr, "[mclip] History index %zu out of range.\n", idx);
      history_free(&app.hist);
      return 1;
    }
    int rc = serve_payload(&app, (const unsigned char *)app.hist.items[idx],
                           strlen(app.hist.items[idx]), "text/plain;charset=utf-8");
    history_free(&app.hist);
    return rc;
  }

  if (strcmp(argv[1], "--copy") == 0) {
    if (argc >= 3) {
      size_t tlen = strlen(argv[2]);
      if (tlen > MCLIP_MAX_ENTRY_BYTES) {
        fprintf(stderr, "[mclip] --copy TEXT truncated to %d bytes\n", MCLIP_MAX_ENTRY_BYTES);
        tlen = MCLIP_MAX_ENTRY_BYTES;
      }
      return serve_payload(&app, (const unsigned char *)argv[2], tlen,
                           "text/plain;charset=utf-8");
    }
    size_t cap = 4096, len = 0;
    unsigned char *buf = (unsigned char *)malloc(cap);
    if (!buf) return 1;
    for (;;) {
      if (len >= MCLIP_MAX_ENTRY_BYTES) break;
      if (len + 1024 >= cap && cap < MCLIP_MAX_ENTRY_BYTES) {
        size_t ncap = cap * 2;
        if (ncap > MCLIP_MAX_ENTRY_BYTES) ncap = MCLIP_MAX_ENTRY_BYTES;
        unsigned char *nb = (unsigned char *)realloc(buf, ncap);
        if (!nb) break;
        buf = nb;
        cap = ncap;
      }
      if (len >= cap) break;
      ssize_t n = read(STDIN_FILENO, buf + len, cap - len);
      if (n > 0) len += (size_t)n;
      else if (n < 0 && errno == EINTR) continue;
      else break;
    }
    bool truncated = false;
    if (len >= MCLIP_MAX_ENTRY_BYTES) {
      /* check whether there was more input we dropped */
      char extra;
      ssize_t m = read(STDIN_FILENO, &extra, 1);
      if (m > 0 || (m < 0 && errno != EINTR && errno != EAGAIN)) truncated = true;
    }
    if (truncated) fprintf(stderr, "[mclip] stdin truncated to %d bytes\n", MCLIP_MAX_ENTRY_BYTES);
    int rc = serve_payload(&app, buf, len, "text/plain;charset=utf-8");
    free(buf);
    return rc;
  }

  if (strcmp(argv[1], "--copy-file") == 0) {
    if (argc < 3) {
      fprintf(stderr, "[mclip] --copy-file requires a PATH argument.\n");
      return 2;
    }
    const char *path = argv[2];
    const char *mime = argc >= 4 ? argv[3] : "application/octet-stream";
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      fprintf(stderr, "[mclip] Cannot open '%s': %s\n", path, strerror(errno));
      return 1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || st.st_size > 16 * 1024 * 1024) {
      close(fd);
      return 1;
    }
    size_t sz = (size_t)st.st_size;
    unsigned char *buf = (unsigned char *)malloc(sz);
    if (!buf) {
      close(fd);
      return 1;
    }
    size_t total = 0;
    while (total < sz) {
      ssize_t r = read(fd, buf + total, sz - total);
      if (r > 0) total += (size_t)r;
      else if (r < 0 && errno == EINTR) continue;
      else break;
    }
    close(fd);
    int rc = (total > 0) ? serve_payload(&app, buf, total, mime) : 1;
    free(buf);
    return rc;
  }

  if (strcmp(argv[1], "--paste") == 0) {
    app.paste_mode = true;
    if (connect_data_control(&app) < 0) return 1;
    zwlr_data_control_device_v1_add_listener(app.dev, &k_dev_listener, &app);
    wl_display_roundtrip(app.display);
    /* bounded timeout if compositor never emits a selection event */
    int64_t deadline = monotonic_ms() + 1500;
    while (!app.paste_done && g_running) {
      int64_t rem = deadline - monotonic_ms();
      if (rem <= 0) break;
      if (!wl_pump(&app, (int)rem)) break;
    }
    mclip_disconnect(&app);
    return 0;
  }

  if (strcmp(argv[1], "--daemon") == 0) {
    history_load(&app.hist, app.db_path);
    if (connect_data_control(&app) < 0) {
      history_free(&app.hist);
      return 1;
    }
    zwlr_data_control_device_v1_add_listener(app.dev, &k_dev_listener, &app);
    while (g_running && wl_pump(&app, -1)) {}
    mclip_disconnect(&app);
    history_free(&app.hist);
    return 0;
  }

  fprintf(stderr, "[mclip] Unknown mode: %s\n", argv[1]);
  return 2;
}
