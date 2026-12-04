#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "mwm_ipc_proto.h"
#include "modernwm-common.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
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

static bool ipc_is_owned_socket(const char *path) {
  if (!path || !path[0]) return false;
  struct stat st;
  if (lstat(path, &st) != 0) return false;
  return S_ISSOCK(st.st_mode) && st.st_uid == geteuid();
}

static int ipc_connect_verified(const char *path) {
  if (!ipc_is_owned_socket(path)) return -1;
  struct sockaddr_un sa;
  memset(&sa, 0, sizeof(sa));
  if (strlen(path) >= sizeof(sa.sun_path)) return -1;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  sa.sun_family = AF_UNIX;
  memcpy(sa.sun_path, path, strlen(path) + 1);
  if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
    close(fd);
    return -1;
  }
  if (mwm_ipc_verify_peer_uid(fd, geteuid(), NULL) != MWM_OK) {
    close(fd);
    return -1;
  }
  return fd;
}

bool mwm_ipc_find_socket(char *out, size_t cap) {
  if (!out || cap < 2) return false;
  out[0] = '\0';

  const char *env = getenv("MODERNWM_IPC_SOCK");
  if (env && env[0]) {
    int fd = ipc_connect_verified(env);
    if (fd >= 0) {
      close(fd);
      modernwm_safe_copy(out, cap, env);
      return true;
    }
  }

  const char *rt = getenv("XDG_RUNTIME_DIR");
  char fallback_rt[64];
  if (!rt || rt[0] != '/') {
    snprintf(fallback_rt, sizeof(fallback_rt), "/run/user/%u", (unsigned int)geteuid());
    rt = fallback_rt;
  }

  DIR *d = opendir(rt);
  if (!d) return false;
  char best[256] = {0};
  time_t best_mt = 0;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strncmp(ent->d_name, "modernwm-ipc-", 13) != 0) continue;
    size_t nl = strlen(ent->d_name);
    if (nl < 18 || strcmp(ent->d_name + nl - 5, ".sock") != 0) continue;
    char cand[256];
    int nw = snprintf(cand, sizeof(cand), "%s/%s", rt, ent->d_name);
    if (nw < 0 || (size_t)nw >= sizeof(cand)) continue;
    struct stat st;
    if (lstat(cand, &st) != 0 || !S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) continue;
    if (st.st_mtime >= best_mt) {
      int fd = ipc_connect_verified(cand);
      if (fd >= 0) {
        close(fd);
        best_mt = st.st_mtime;
        modernwm_safe_copy(best, sizeof(best), cand);
      }
    }
  }
  closedir(d);

  if (!best[0]) return false;
  modernwm_safe_copy(out, cap, best);
  return true;
}

MwmErr mwm_ipc_client_call_path(const char *sock_path_arg, const char *cmd,
                                char *reply_out, size_t reply_cap, int timeout_ms) {
  if (!cmd || !cmd[0]) return MWM_ERR_INVALID_ARG;
  if (reply_out && reply_cap > 0) reply_out[0] = '\0';

  /* Reject embedded newlines/NUL-adjacent control bytes that could smuggle commands */
  size_t cmd_len = strlen(cmd);
  if (cmd_len >= MWM_IPC_MAX_MSG_BYTES) return MWM_ERR_BOUNDS;
  for (size_t i = 0; i < cmd_len; i++) {
    unsigned char ch = (unsigned char)cmd[i];
    if (ch == '\r' || ch == '\n' || (ch < 0x20 && ch != '\t')) return MWM_ERR_PARSE;
  }

  char sock_path[256];
  if (sock_path_arg && sock_path_arg[0]) {
    modernwm_safe_copy(sock_path, sizeof(sock_path), sock_path_arg);
  } else if (!mwm_ipc_find_socket(sock_path, sizeof(sock_path))) {
    return MWM_ERR_NOT_FOUND;
  }
  int fd = ipc_connect_verified(sock_path);
  if (fd < 0) return MWM_ERR_IO;

  char wire[MWM_IPC_MAX_MSG_BYTES + 2];
  memcpy(wire, cmd, cmd_len);
  wire[cmd_len] = '\n';
  wire[cmd_len + 1] = '\0';

  MwmErr werr = mwm_ipc_write_all(fd, wire, cmd_len + 1);
  if (werr != MWM_OK) {
    close(fd);
    return werr;
  }
  shutdown(fd, SHUT_WR);

  if (!reply_out || reply_cap < 2) {
    close(fd);
    return MWM_OK;
  }

  int eff_timeout = (timeout_ms > 0) ? timeout_ms : 1500;
  long long deadline_ms = ipc_mono_ms() + (long long)eff_timeout;
  size_t total = 0;
  while (total + 1 < reply_cap) {
    long long rem_ms = deadline_ms - ipc_mono_ms();
    if (rem_ms <= 0) break;
    struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
    int pr = poll(&pfd, 1, (int)rem_ms);
    if (pr < 0) {
      if (errno == EINTR) continue;
      close(fd);
      reply_out[total] = '\0';
      return MWM_ERR_IO;
    }
    if (pr == 0) break;
    ssize_t n = read(fd, reply_out + total, (reply_cap - 1) - total);
    if (n < 0) {
      if (errno == EINTR) continue;
      close(fd);
      reply_out[total] = '\0';
      return MWM_ERR_IO;
    }
    if (n == 0) break;
    total += (size_t)n;
  }
  close(fd);
  reply_out[total] = '\0';
  return (total > 0) ? MWM_OK : MWM_ERR_IO;
}

MwmErr mwm_ipc_client_call(const char *cmd, char *reply_out, size_t reply_cap, int timeout_ms) {
  return mwm_ipc_client_call_path(NULL, cmd, reply_out, reply_cap, timeout_ms);
}
