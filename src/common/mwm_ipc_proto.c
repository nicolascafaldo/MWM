#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "mwm_ipc_proto.h"
#include "modernwm-common.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <fcntl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

void mwm_jb_init(MwmJsonBuf *jb, char *storage, size_t cap) {
  if (!jb) return;
  jb->buf = storage;
  jb->len = 0;
  jb->cap = cap;
  jb->truncated = false;
  if (storage && cap > 0) {
    storage[0] = '\0';
  }
}

void mwm_jb_raw(MwmJsonBuf *jb, const char *s) {
  if (!jb || !jb->buf || jb->cap == 0 || !s) return;
  size_t n = strlen(s);
  if (jb->len + n >= jb->cap) {
    jb->truncated = true;
    size_t avail = (jb->cap - 1 > jb->len) ? (jb->cap - 1 - jb->len) : 0;
    if (avail > 0) {
      memcpy(jb->buf + jb->len, s, avail);
      jb->len += avail;
    }
    jb->buf[jb->len] = '\0';
    return;
  }
  memcpy(jb->buf + jb->len, s, n);
  jb->len += n;
  jb->buf[jb->len] = '\0';
}

void mwm_jb_ch(MwmJsonBuf *jb, char c) {
  if (!jb || !jb->buf || jb->cap == 0) return;
  if (jb->len + 1 >= jb->cap) {
    jb->truncated = true;
    return;
  }
  jb->buf[jb->len++] = c;
  jb->buf[jb->len] = '\0';
}

void mwm_jb_str(MwmJsonBuf *jb, const char *s) {
  mwm_jb_ch(jb, '"');
  if (s) {
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
      if (*p == '"') {
        mwm_jb_raw(jb, "\\\"");
      } else if (*p == '\\') {
        mwm_jb_raw(jb, "\\\\");
      } else if (*p == '\n') {
        mwm_jb_raw(jb, "\\n");
      } else if (*p == '\r') {
        mwm_jb_raw(jb, "\\r");
      } else if (*p == '\t') {
        mwm_jb_raw(jb, "\\t");
      } else if (*p < 0x20) {
        char esc[8];
        snprintf(esc, sizeof(esc), "\\u%04x", (unsigned int)*p);
        mwm_jb_raw(jb, esc);
      } else {
        mwm_jb_ch(jb, (char)*p);
      }
    }
  }
  mwm_jb_ch(jb, '"');
}

static void jb_sep(MwmJsonBuf *jb, bool *first) {
  if (first && !*first) mwm_jb_ch(jb, ',');
  if (first) *first = false;
}

void mwm_jb_kv_str(MwmJsonBuf *jb, bool *first, const char *k, const char *v) {
  jb_sep(jb, first);
  mwm_jb_str(jb, k);
  mwm_jb_ch(jb, ':');
  mwm_jb_str(jb, v ? v : "");
}

void mwm_jb_kv_bool(MwmJsonBuf *jb, bool *first, const char *k, bool v) {
  jb_sep(jb, first);
  mwm_jb_str(jb, k);
  mwm_jb_ch(jb, ':');
  mwm_jb_raw(jb, v ? "true" : "false");
}

void mwm_jb_kv_int(MwmJsonBuf *jb, bool *first, const char *k, int v) {
  jb_sep(jb, first);
  mwm_jb_str(jb, k);
  mwm_jb_ch(jb, ':');
  char tmp[32];
  snprintf(tmp, sizeof(tmp), "%d", v);
  mwm_jb_raw(jb, tmp);
}

void mwm_jb_kv_u32(MwmJsonBuf *jb, bool *first, const char *k, uint32_t v) {
  jb_sep(jb, first);
  mwm_jb_str(jb, k);
  mwm_jb_ch(jb, ':');
  char tmp[32];
  snprintf(tmp, sizeof(tmp), "%u", (unsigned int)v);
  mwm_jb_raw(jb, tmp);
}

void mwm_jb_kv_double(MwmJsonBuf *jb, bool *first, const char *k, double v) {
  jb_sep(jb, first);
  mwm_jb_str(jb, k);
  mwm_jb_ch(jb, ':');
  if (!isfinite(v)) v = 0.0;
  char tmp[48];
  snprintf(tmp, sizeof(tmp), "%.3f", v);
  mwm_jb_raw(jb, tmp);
}

static MwmIpcCmdKind map_cmd_name(const char *cmd) {
  if (!cmd || !cmd[0]) return MWM_IPC_CMD_INVALID;
  if (strcasecmp(cmd, "status") == 0 || strcasecmp(cmd, "get_status") == 0) return MWM_IPC_CMD_STATUS;
  if (strcasecmp(cmd, "workspaces") == 0 || strcasecmp(cmd, "get_workspaces") == 0) return MWM_IPC_CMD_WORKSPACES;
  if (strcasecmp(cmd, "outputs") == 0 || strcasecmp(cmd, "get_outputs") == 0) return MWM_IPC_CMD_OUTPUTS;
  if (strcasecmp(cmd, "output_set") == 0 || strcasecmp(cmd, "set_output") == 0) return MWM_IPC_CMD_OUTPUT_SET;
  if (strcasecmp(cmd, "reload") == 0) return MWM_IPC_CMD_RELOAD;
  if (strcasecmp(cmd, "wallpaper") == 0 || strcasecmp(cmd, "set_wallpaper") == 0) return MWM_IPC_CMD_WALLPAPER;
  if (strcasecmp(cmd, "workspace") == 0 || strcasecmp(cmd, "switch_workspace") == 0) return MWM_IPC_CMD_WORKSPACE_SWITCH;
  if (strcasecmp(cmd, "workspace_sandbox") == 0 || strcasecmp(cmd, "sandbox") == 0) return MWM_IPC_CMD_WORKSPACE_SANDBOX;
  if (strcasecmp(cmd, "sandbox_wipe") == 0 || strcasecmp(cmd, "wipe_vault") == 0) return MWM_IPC_CMD_SANDBOX_WIPE;
  if (strcasecmp(cmd, "backlight") == 0 || strcasecmp(cmd, "brightness") == 0) return MWM_IPC_CMD_BACKLIGHT;
  if (strcasecmp(cmd, "media") == 0 || strcasecmp(cmd, "mpris") == 0) return MWM_IPC_CMD_MEDIA;
  if (strcasecmp(cmd, "screenshot") == 0 || strcasecmp(cmd, "shot") == 0) return MWM_IPC_CMD_SCREENSHOT;
  if (strcasecmp(cmd, "lock") == 0) return MWM_IPC_CMD_LOCK;
  if (strcasecmp(cmd, "exec") == 0) return MWM_IPC_CMD_EXEC;
  return MWM_IPC_CMD_INVALID;
}

static bool extract_bool_field(const char *json, const char *key, bool *out) {
  if (!json || !key || !key[0] || !out) return false;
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
    const char *str_start = p + 1;
    p++;
    bool escaped = false;
    while (*p && *p != '"') {
      if (*p == '\\') {
        escaped = true;
        if (!p[1]) return false;
        p += 2;
      } else {
        p++;
      }
    }
    if (*p != '"') return false;
    size_t tok_len = (size_t)(p - str_start);
    p++;

    const char *q = p;
    while (*q && isspace((unsigned char)*q)) q++;
    if (*q == ':') {
      q++;
      while (*q && isspace((unsigned char)*q)) q++;
      if (!escaped && depth == 1 && tok_len == klen &&
          memcmp(str_start, key, klen) == 0) {
        if (strncmp(q, "true", 4) == 0 && !isalnum((unsigned char)q[4]) && q[4] != '_') {
          *out = true;
          return true;
        }
        if (strncmp(q, "false", 5) == 0 && !isalnum((unsigned char)q[5]) && q[5] != '_') {
          *out = false;
          return true;
        }
        return false;
      }
      p = q;
    }
  }
  return false;
}

MwmErr mwm_ipc_parse_request(const char *raw, size_t raw_len, MwmIpcRequest *out) {
  if (!raw || !out) return MWM_ERR_INVALID_ARG;
  memset(out, 0, sizeof(*out));
  if (raw_len == 0 || raw_len > MWM_IPC_MAX_MSG_BYTES) return MWM_ERR_BOUNDS;

  /* Reject embedded NUL bytes and disallowed control characters */
  for (size_t i = 0; i < raw_len; i++) {
    unsigned char ch = (unsigned char)raw[i];
    if (ch == '\0') return MWM_ERR_PARSE;
    if (ch < 0x20 && ch != '\n' && ch != '\r' && ch != '\t') {
      return MWM_ERR_PARSE;
    }
  }

  char buf[MWM_IPC_MAX_MSG_BYTES + 1];
  memcpy(buf, raw, raw_len);
  buf[raw_len] = '\0';

  const char *s = buf;
  while (*s && isspace((unsigned char)*s)) s++;
  if (!*s) return MWM_ERR_PARSE;

  if (*s == '{') {
    if (!modernwm_json_extract_str(s, "cmd", out->cmd_name, sizeof(out->cmd_name)) &&
        !modernwm_json_extract_str(s, "op", out->cmd_name, sizeof(out->cmd_name)) &&
        !modernwm_json_extract_str(s, "command", out->cmd_name, sizeof(out->cmd_name))) {
      return MWM_ERR_PARSE;
    }
    out->kind = map_cmd_name(out->cmd_name);
    if (out->kind == MWM_IPC_CMD_INVALID) return MWM_ERR_NOT_FOUND;

    if (!modernwm_json_extract_str(s, "arg", out->arg1, sizeof(out->arg1))) {
      if (!modernwm_json_extract_str(s, "target", out->arg1, sizeof(out->arg1))) {
        if (!modernwm_json_extract_str(s, "name", out->arg1, sizeof(out->arg1))) {
          (void)modernwm_json_extract_str(s, "path", out->arg1, sizeof(out->arg1));
        }
      }
    }
    if (!modernwm_json_extract_str(s, "mode", out->arg2, sizeof(out->arg2))) {
      (void)modernwm_json_extract_str(s, "action", out->arg2, sizeof(out->arg2));
    }
    (void)modernwm_json_extract_str(s, "extra", out->arg3, sizeof(out->arg3));
    if (modernwm_json_extract_int(s, "value", &out->int_val) ||
        modernwm_json_extract_int(s, "workspace", &out->int_val) ||
        modernwm_json_extract_int(s, "delta", &out->int_val)) {
      out->has_int_val = true;
    }
    if (extract_bool_field(s, "enabled", &out->bool_val) ||
        extract_bool_field(s, "net", &out->bool_val)) {
      out->has_bool_val = true;
    }
    return MWM_OK;
  }

  /* Plain whitespace-delimited command line fallback (e.g. "status", "backlight +5") */
  char copy[MWM_IPC_MAX_MSG_BYTES + 1];
  modernwm_safe_copy(copy, sizeof(copy), s);
  size_t clen = strlen(copy);
  while (clen > 0 && isspace((unsigned char)copy[clen - 1])) copy[--clen] = '\0';

  char *tok1 = copy;
  char *sp1 = strpbrk(tok1, " \t");
  char *rest = NULL;
  if (sp1) {
    *sp1 = '\0';
    rest = sp1 + 1;
    while (*rest == ' ' || *rest == '\t') rest++;
  }
  modernwm_safe_copy(out->cmd_name, sizeof(out->cmd_name), tok1);
  out->kind = map_cmd_name(out->cmd_name);
  if (out->kind == MWM_IPC_CMD_INVALID) return MWM_ERR_NOT_FOUND;

  if (rest && *rest) {
    if (out->kind == MWM_IPC_CMD_EXEC) {
      /* Preserve full command line in arg1, matching JSON exec semantics */
      modernwm_safe_copy(out->arg1, sizeof(out->arg1), rest);
    } else {
      char *sp2 = strpbrk(rest, " \t");
      if (sp2) {
        *sp2 = '\0';
        modernwm_safe_copy(out->arg1, sizeof(out->arg1), rest);
        char *r2 = sp2 + 1;
        while (*r2 == ' ' || *r2 == '\t') r2++;
        char *sp3 = strpbrk(r2, " \t");
        if (sp3) {
          *sp3 = '\0';
          modernwm_safe_copy(out->arg2, sizeof(out->arg2), r2);
          char *r3 = sp3 + 1;
          while (*r3 == ' ' || *r3 == '\t') r3++;
          if (*r3) modernwm_safe_copy(out->arg3, sizeof(out->arg3), r3);
        } else if (*r2) {
          modernwm_safe_copy(out->arg2, sizeof(out->arg2), r2);
        }
      } else {
        modernwm_safe_copy(out->arg1, sizeof(out->arg1), rest);
      }
    }
  }

  if (out->arg1[0]) {
    char *endp = NULL;
    long v = strtol(out->arg1, &endp, 10);
    if (endp && *endp == '\0' && v >= -1000000 && v <= 1000000) {
      out->int_val = (int)v;
      out->has_int_val = true;
    }
  }
  return MWM_OK;
}

MwmErr mwm_ipc_verify_peer_uid(int client_fd, uid_t expected_uid, pid_t *out_pid) {
  if (client_fd < 0) return MWM_ERR_INVALID_ARG;
#ifdef SO_PEERCRED
  struct ucred cred;
  socklen_t len = sizeof(cred);
  if (getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
    return MWM_ERR_AUTH;
  }
  if (cred.uid != expected_uid) {
    return MWM_ERR_AUTH;
  }
  /* pid 0 (or negative, which cannot occur) means the peer identity could
   * not be established -- e.g. a kernel-side socket. Fail closed (audit F4
   * minor): a pid of 0 would otherwise sail through the user-namespace
   * check downstream, which cannot stat /proc/0/ns/user. */
  if (cred.pid <= 0) {
    return MWM_ERR_AUTH;
  }
  if (out_pid) *out_pid = cred.pid;
  return MWM_OK;
#else
  (void)expected_uid;
  if (out_pid) *out_pid = -1;
  return MWM_ERR_UNSUPPORTED;
#endif
}

static long long ipc_mono_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

MwmErr mwm_ipc_read_bounded(int fd, char *buf, size_t cap, int timeout_ms, size_t *out_len) {
  if (fd < 0 || !buf || cap < 2 || !out_len) return MWM_ERR_INVALID_ARG;
  *out_len = 0;
  size_t total = 0;
  int eff_timeout = (timeout_ms < 0) ? 0 : timeout_ms;
  long long deadline_ms = ipc_mono_ms() + (long long)eff_timeout;

  while (total < cap - 1) {
    long long rem_ms = deadline_ms - ipc_mono_ms();
    if (rem_ms <= 0 && total > 0) break;
    int poll_wait = (rem_ms > 0) ? (int)rem_ms : 0;
    struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
    int pr = poll(&pfd, 1, poll_wait);
    if (pr == 0) {
      break;
    }
    if (pr < 0) {
      if (errno == EINTR) continue;
      return MWM_ERR_IO;
    }
    ssize_t n = read(fd, buf + total, (cap - 1) - total);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      return MWM_ERR_IO;
    }
    if (n == 0) break;
    total += (size_t)n;
    if (memchr(buf + (total - (size_t)n), '\n', (size_t)n) != NULL) {
      break;
    }
  }
  buf[total] = '\0';
  *out_len = total;
  return (total > 0) ? MWM_OK : MWM_ERR_PARSE;
}

MwmErr mwm_ipc_write_all(int fd, const char *buf, size_t len) {
  if (fd < 0 || (!buf && len > 0)) return MWM_ERR_INVALID_ARG;
  if (len == 0) return MWM_OK;
  const long long deadline_ms = ipc_mono_ms() + 2000LL;
  size_t off = 0;
  while (off < len) {
    long long rem_ms = deadline_ms - ipc_mono_ms();
    if (rem_ms <= 0) return MWM_ERR_IO;
    struct pollfd pfd = {.fd = fd, .events = POLLOUT, .revents = 0};
    int pr = poll(&pfd, 1, (int)rem_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      return MWM_ERR_IO;
    }
    if (pr == 0) return MWM_ERR_IO;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return MWM_ERR_IO;

    ssize_t n;
#ifdef MSG_NOSIGNAL
    n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
    if (n < 0 && errno == ENOTSOCK) {
      n = write(fd, buf + off, len - off);
    }
#else
    n = write(fd, buf + off, len - off);
#endif
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return MWM_ERR_IO;
    }
    if (n == 0) return MWM_ERR_IO;
    off += (size_t)n;
  }
  return MWM_OK;
}

/* ---------------- Per-session IPC token (audit F4) ---------------- */

MwmErr mwm_ipc_token_generate(char *out, size_t cap) {
  if (!out || cap < MWM_IPC_TOKEN_HEX_LEN + 1) return MWM_ERR_INVALID_ARG;
  unsigned char raw[MWM_IPC_TOKEN_HEX_LEN / 2];
  size_t off = 0;
  while (off < sizeof(raw)) {
    ssize_t n = getrandom(raw + off, sizeof(raw) - off, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return MWM_ERR_IO; /* fail closed: caller must not run unauthenticated */
    }
    if (n == 0) return MWM_ERR_IO;
    off += (size_t)n;
  }
  static const char hexd[] = "0123456789abcdef";
  for (size_t i = 0; i < sizeof(raw); i++) {
    out[i * 2] = hexd[(raw[i] >> 4) & 0xF];
    out[i * 2 + 1] = hexd[raw[i] & 0xF];
  }
  out[MWM_IPC_TOKEN_HEX_LEN] = '\0';
  return MWM_OK;
}

bool mwm_ipc_token_equal(const char *a, const char *b) {
  if (!a || !b) return false;
  size_t la = strlen(a), lb = strlen(b);
  size_t n = la > lb ? la : lb;
  unsigned int diff = (la != lb) ? 1u : 0u;
  for (size_t i = 0; i < n; i++) {
    unsigned char ca = (i < la) ? (unsigned char)a[i] : 0;
    unsigned char cb = (i < lb) ? (unsigned char)b[i] : 0;
    diff |= (unsigned int)(ca ^ cb);
  }
  return diff == 0;
}

MwmErr mwm_ipc_token_file_for_socket(const char *sock_path, char *out, size_t cap) {
  if (!out || cap == 0) return MWM_ERR_INVALID_ARG;
  out[0] = '\0';
  const char *override_path = getenv("MODERNWM_IPC_TOKEN_FILE");
  if (override_path && override_path[0]) {
    if (strlen(override_path) >= cap) return MWM_ERR_BOUNDS;
    memcpy(out, override_path, strlen(override_path) + 1);
    return MWM_OK;
  }
  if (!sock_path || !sock_path[0]) return MWM_ERR_INVALID_ARG;
  size_t slen = strlen(sock_path);
  const char *suffix = ".sock";
  size_t suffix_len = strlen(suffix);
  size_t base_len = slen;
  if (slen > suffix_len && strcmp(sock_path + slen - suffix_len, suffix) == 0) {
    base_len = slen - suffix_len;
  }
  const char *tsuffix = ".token";
  size_t tsuffix_len = strlen(tsuffix);
  if (base_len + tsuffix_len + 1 > cap) return MWM_ERR_BOUNDS;
  memcpy(out, sock_path, base_len);
  memcpy(out + base_len, tsuffix, tsuffix_len + 1);
  return MWM_OK;
}

MwmErr mwm_ipc_verify_authed_request(char *buf, size_t *len_io, const char *expected_token) {
  if (!buf || !len_io || !expected_token) return MWM_ERR_INVALID_ARG;
  size_t len = *len_io;
  if (strlen(expected_token) != MWM_IPC_TOKEN_HEX_LEN) return MWM_ERR_AUTH;
  /* Request offset: "MWM1 " + 32-char token + " ". Require at least one
   * request byte after it. */
  const size_t want = MWM_IPC_AUTH_PREFIX_LEN + MWM_IPC_TOKEN_HEX_LEN + 1;
  if (len <= want) return MWM_ERR_AUTH;
  if (memcmp(buf, MWM_IPC_AUTH_PREFIX, MWM_IPC_AUTH_PREFIX_LEN) != 0) return MWM_ERR_AUTH;
  if (buf[MWM_IPC_AUTH_PREFIX_LEN + MWM_IPC_TOKEN_HEX_LEN] != ' ') return MWM_ERR_AUTH;
  char presented[MWM_IPC_TOKEN_HEX_LEN + 1];
  memcpy(presented, buf + MWM_IPC_AUTH_PREFIX_LEN, MWM_IPC_TOKEN_HEX_LEN);
  presented[MWM_IPC_TOKEN_HEX_LEN] = '\0';
  if (!mwm_ipc_token_equal(presented, expected_token)) return MWM_ERR_AUTH;
  size_t rest = len - want;
  memmove(buf, buf + want, rest);
  buf[rest] = '\0';
  *len_io = rest;
  return MWM_OK;
}

/* ---- Client-side IPC helpers (audit F4) ------------------------------- */

static long long mwm_ipc_monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

/* A candidate socket must be UID-owned AND accept a real connect(); a stale
   socket from a dead compositor would otherwise break all client actions. */
static bool ipc_socket_owned_and_live(const char *path) {
  if (!path || !path[0]) return false;
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != getuid())
    return false;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%.107s", path);
  bool ok = (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
  close(fd);
  return ok;
}

MwmErr mwm_ipc_find_socket(char *out, size_t cap) {
  if (!out || cap == 0) return MWM_ERR_INVALID_ARG;
  out[0] = '\0';
  const char *env = getenv("MODERNWM_IPC_SOCK");
  if (env && env[0] && ipc_socket_owned_and_live(env)) {
    if (strlen(env) >= cap) return MWM_ERR_BOUNDS;
    memcpy(out, env, strlen(env) + 1);
    return MWM_OK;
  }
  /* No /tmp fallback: only the per-user XDG runtime directory is trusted. */
  const char *rt = getenv("XDG_RUNTIME_DIR");
  if (!rt || !rt[0]) return MWM_ERR_NOT_FOUND;
  DIR *d = opendir(rt);
  if (!d) return MWM_ERR_IO;
  struct dirent *ent;
  MwmErr err = MWM_ERR_NOT_FOUND;
  while ((ent = readdir(d)) != NULL) {
    if (strncmp(ent->d_name, "modernwm-ipc-", 13) != 0 ||
        !strstr(ent->d_name, ".sock"))
      continue;
    size_t rlen = strlen(rt);
    size_t nlen = strlen(ent->d_name);
    if (rlen + 1 + nlen >= cap || rlen + 1 + nlen >= 512) continue;
    char cand[512];
    memcpy(cand, rt, rlen);
    cand[rlen] = '/';
    memcpy(cand + rlen + 1, ent->d_name, nlen + 1);
    if (ipc_socket_owned_and_live(cand)) {
      memcpy(out, cand, rlen + 1 + nlen + 1);
      err = MWM_OK;
      break;
    }
  }
  closedir(d);
  return err;
}

MwmErr mwm_ipc_load_token(const char *sock, char *out, size_t cap) {
  if (!sock || !out || cap < MWM_IPC_TOKEN_HEX_LEN + 1)
    return MWM_ERR_INVALID_ARG;
  char path[512];
  const char *ov = getenv("MODERNWM_IPC_TOKEN_FILE");
  if (ov && ov[0]) {
    if (strlen(ov) >= sizeof(path)) return MWM_ERR_BOUNDS;
    memcpy(path, ov, strlen(ov) + 1);
  } else {
    size_t slen = strlen(sock);
    size_t base = slen;
    if (slen > 5 && strcmp(sock + slen - 5, ".sock") == 0) base = slen - 5;
    if (base + 7 > sizeof(path)) return MWM_ERR_BOUNDS;
    memcpy(path, sock, base);
    memcpy(path + base, ".token", 7);
  }
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
      (st.st_mode & 0077) != 0)
    return MWM_ERR_PERM;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return MWM_ERR_IO;
  char buf[80];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return MWM_ERR_IO;
  buf[n] = '\0';
  size_t len = (size_t)n;
  while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r' ||
                     buf[len - 1] == ' ' || buf[len - 1] == '\t'))
    buf[--len] = '\0';
  if (len != MWM_IPC_TOKEN_HEX_LEN) return MWM_ERR_AUTH;
  for (size_t i = 0; i < MWM_IPC_TOKEN_HEX_LEN; i++) {
    char c = buf[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
          (c >= 'A' && c <= 'F')))
      return MWM_ERR_AUTH;
  }
  memcpy(out, buf, MWM_IPC_TOKEN_HEX_LEN + 1);
  return MWM_OK;
}

MwmErr mwm_ipc_send_request(const char *cmd, char *reply, size_t reply_cap) {
  if (!cmd || !cmd[0]) return MWM_ERR_INVALID_ARG;
  if (reply && reply_cap > 0) reply[0] = '\0';
  /* Reject control bytes that would split the request line or inject commands. */
  for (const unsigned char *p = (const unsigned char *)cmd; *p; p++) {
    if (*p < 0x20u || *p == 0x7Fu) return MWM_ERR_INVALID_ARG;
  }
  char sock[512];
  MwmErr err = mwm_ipc_find_socket(sock, sizeof(sock));
  if (err != MWM_OK) return err;
  char token[MWM_IPC_TOKEN_HEX_LEN + 1];
  err = mwm_ipc_load_token(sock, token, sizeof(token));
  if (err != MWM_OK) return err;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return MWM_ERR_IO;
  struct timeval tv = {.tv_sec = 0, .tv_usec = 300000};
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (strlen(sock) >= sizeof(addr.sun_path)) { close(fd); return MWM_ERR_BOUNDS; }
  snprintf(addr.sun_path, sizeof(addr.sun_path), "%.107s", sock);
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    close(fd);
    return MWM_ERR_IO;
  }
  char req[MWM_IPC_AUTH_PREFIX_LEN + MWM_IPC_TOKEN_HEX_LEN + 1 + MWM_IPC_MAX_MSG_BYTES + 1];
  int nw = snprintf(req, sizeof(req), "%s%s %s\n", MWM_IPC_AUTH_PREFIX, token, cmd);
  if (nw <= 0 || (size_t)nw >= sizeof(req)) { close(fd); return MWM_ERR_BOUNDS; }
  size_t off = 0;
  while (off < (size_t)nw) {
    ssize_t wn = send(fd, req + off, (size_t)nw - off, MSG_NOSIGNAL);
    if (wn < 0) { if (errno == EINTR) continue; close(fd); return MWM_ERR_IO; }
    off += (size_t)wn;
  }
  bool got_reply = false;
  if (reply && reply_cap > 1) {
    long long deadline_ms = 0;
    {
      struct timespec ts;
      if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        deadline_ms = (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL + 300LL;
    }
    size_t roff = 0;
    while (roff + 1 < reply_cap) {
      long long rem_ms = deadline_ms - mwm_ipc_monotonic_ms();
      if (rem_ms <= 0) break;
      struct timeval rtv = {.tv_sec = (time_t)(rem_ms / 1000),
                            .tv_usec = (suseconds_t)((rem_ms % 1000) * 1000)};
      (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof(rtv));
      ssize_t rn = recv(fd, reply + roff, reply_cap - 1 - roff, 0);
      if (rn <= 0) break;
      roff += (size_t)rn;
      if (memchr(reply + roff - (size_t)rn, '\n', (size_t)rn)) { got_reply = true; break; }
    }
    reply[roff] = '\0';
  }
  close(fd);
  return got_reply ? MWM_OK : MWM_ERR_IO;
}
