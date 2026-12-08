#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * waykey_cli.c — Unified command-line interface for the ModernWM waykey suite.
 *
 * Subcommands:
 *   waykey status
 *   waykey list
 *   waykey get <id | key=val...>
 *   waykey set <label> [key=val...] [--secret -]
 *   waykey delete <id>
 *   waykey lock
 *   waykey unlock [--stdin]
 *   waykey passwd
 *   waykey policy check <action_id> [--policy PATH] [--sandboxed] [--exe PATH] [--user NAME]
 *   waykey import-gnome
 */

#include "waykey_common.h"
#include "waykey_policy.h"

#include <errno.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <termios.h>
#include <unistd.h>

#ifdef WAYKEY_HAS_SYSTEMD
#include <systemd/sd-bus.h>
#endif

static const char *status_str(WaykeyCtrlStatus st) {
  switch (st) {
    case WAYKEY_CTRL_OK: return "ok";
    case WAYKEY_CTRL_ERR_LOCKED: return "vault is locked (run 'waykey unlock')";
    case WAYKEY_CTRL_ERR_BAD_AUTH: return "authentication failed (wrong password)";
    case WAYKEY_CTRL_ERR_NOT_FOUND: return "item not found";
    case WAYKEY_CTRL_ERR_DENIED: return "access denied";
    case WAYKEY_CTRL_ERR_INVALID: return "invalid request";
    default: return "cannot reach waykeyd (is waykeyd running?)";
  }
}

static bool read_secret_line(const char *prompt, bool force_stdin,
                             char *out, size_t out_sz, size_t *len_out) {
  if (!out || out_sz < 2 || !len_out) return false;
  *len_out = 0;
  out[0] = '\0';

  if (force_stdin || !isatty(STDIN_FILENO)) {
    size_t n = 0;
    while (n + 1 < out_sz) {
      ssize_t r = read(STDIN_FILENO, out + n, 1);
      if (r < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (r == 0) break;
      if (out[n] == '\n') break;
      n++;
    }
    if (n > 0 && out[n - 1] == '\r') n--;
    out[n] = '\0';
    *len_out = n;
    return n > 0;
  }

  struct termios oldt, newt;
  if (tcgetattr(STDIN_FILENO, &oldt) != 0) return false;
  newt = oldt;
  newt.c_lflag &= (tcflag_t)~(ECHO);

  if (prompt) {
    fputs(prompt, stderr);
    fflush(stderr);
  }
  if (tcsetattr(STDIN_FILENO, TCSANOW, &newt) != 0) return false;

  size_t n = 0;
  bool ok = true;
  while (n + 1 < out_sz) {
    ssize_t r = read(STDIN_FILENO, out + n, 1);
    if (r < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (r == 0) break;
    if (out[n] == '\n' || out[n] == '\r') break;
    n++;
  }

  (void)tcsetattr(STDIN_FILENO, TCSANOW, &oldt);
  if (prompt) {
    fputc('\n', stderr);
    fflush(stderr);
  }
  out[n] = '\0';
  *len_out = n;
  return ok && n > 0;
}

/* Wipe, munlock (resp was mlock()ed by waykey_ctrl_request) and free a reply buffer. */
static void free_resp(uint8_t *resp, size_t rlen) {
  if (!resp) return;
  waykey_secure_zero(resp, rlen + 1);
  waykey_unlock_mem(resp, rlen + 1);
  free(resp);
}

static int cmd_status(void) {
  uint8_t *resp = NULL;
  size_t rlen = 0;
  WaykeyCtrlStatus st = waykey_ctrl_request(getuid(), WAYKEY_CTRL_STATUS,
                                            NULL, 0, &resp, &rlen, 2500);
  if (st != WAYKEY_CTRL_OK) {
    fprintf(stderr, "waykey: %s\n", status_str(st));
    free_resp(resp, rlen);
    return 1;
  }
  if (resp && rlen > 0) {
    fwrite(resp, 1, rlen, stdout);
    if (resp[rlen - 1] != '\n') fputc('\n', stdout);
  }
  free_resp(resp, rlen);
  return 0;
}

static int cmd_lock(void) {
  WaykeyCtrlStatus st = waykey_ctrl_lock(getuid());
  if (st != WAYKEY_CTRL_OK) {
    fprintf(stderr, "waykey: lock failed: %s\n", status_str(st));
    return 1;
  }
  printf("waykey: vault locked\n");
  return 0;
}

static int cmd_unlock(int argc, char **argv) {
  bool from_stdin = false;
  const char *collection = "login";
  for (int i = 0; i < argc; i++) {
    if (strcmp(argv[i], "--stdin") == 0) {
      from_stdin = true;
    } else if (strcmp(argv[i], "--collection") == 0 && i + 1 < argc) {
      collection = argv[++i];
    }
  }
  if (!waykey_validate_collection_name(collection)) {
    fprintf(stderr, "waykey: invalid collection name\n");
    return 1;
  }

  char pw[WAYKEY_MAX_PASS_LEN + 1];
  memset(pw, 0, sizeof(pw));
  waykey_lock_mem(pw, sizeof(pw));
  size_t pw_len = 0;
  if (!read_secret_line("Keyring password: ", from_stdin, pw, sizeof(pw), &pw_len)) {
    waykey_secure_zero(pw, sizeof(pw));
    waykey_unlock_mem(pw, sizeof(pw));
    fprintf(stderr, "waykey: empty password\n");
    return 1;
  }

  WaykeyCtrlStatus st = waykey_ctrl_unlock(getuid(), collection, pw, pw_len);
  waykey_secure_zero(pw, sizeof(pw));
  waykey_unlock_mem(pw, sizeof(pw));
  if (st != WAYKEY_CTRL_OK) {
    fprintf(stderr, "waykey: unlock failed: %s\n", status_str(st));
    return 1;
  }
  printf("waykey: vault '%s' unlocked\n", collection);
  return 0;
}

static int cmd_passwd(void) {
  char oldpw[WAYKEY_MAX_PASS_LEN + 1];
  char pw1[WAYKEY_MAX_PASS_LEN + 1];
  char pw2[WAYKEY_MAX_PASS_LEN + 1];
  memset(oldpw, 0, sizeof(oldpw));
  memset(pw1, 0, sizeof(pw1));
  memset(pw2, 0, sizeof(pw2));
  waykey_lock_mem(oldpw, sizeof(oldpw));
  waykey_lock_mem(pw1, sizeof(pw1));
  waykey_lock_mem(pw2, sizeof(pw2));

  size_t lold = 0, l1 = 0, l2 = 0;
  if (!read_secret_line("Current keyring password: ", false, oldpw, sizeof(oldpw), &lold)) {
    waykey_secure_zero(oldpw, sizeof(oldpw));
    waykey_unlock_mem(oldpw, sizeof(oldpw));
    waykey_unlock_mem(pw1, sizeof(pw1));
    waykey_unlock_mem(pw2, sizeof(pw2));
    fprintf(stderr, "waykey: current password is empty\n");
    return 1;
  }

  WaykeyCtrlStatus ust = waykey_ctrl_unlock(getuid(), "login", oldpw, lold);
  if (ust != WAYKEY_CTRL_OK) {
    waykey_secure_zero(oldpw, sizeof(oldpw));
    waykey_unlock_mem(oldpw, sizeof(oldpw));
    waykey_unlock_mem(pw1, sizeof(pw1));
    waykey_unlock_mem(pw2, sizeof(pw2));
    fprintf(stderr, "waykey: current password verification failed: %s\n", status_str(ust));
    return 1;
  }
  /* Keep oldpw: the PASSWD request carries old||new and the daemon
   * re-verifies the old password before re-keying. */

  bool ok = read_secret_line("New keyring password: ", false, pw1, sizeof(pw1), &l1) &&
            read_secret_line("Confirm new password: ", false, pw2, sizeof(pw2), &l2);
  if (!ok || l1 != l2 || memcmp(pw1, pw2, l1) != 0) {
    waykey_secure_zero(oldpw, sizeof(oldpw));
    waykey_secure_zero(pw1, sizeof(pw1));
    waykey_secure_zero(pw2, sizeof(pw2));
    waykey_unlock_mem(oldpw, sizeof(oldpw));
    waykey_unlock_mem(pw1, sizeof(pw1));
    waykey_unlock_mem(pw2, sizeof(pw2));
    fprintf(stderr, "waykey: passwords do not match or are empty\n");
    return 1;
  }

  WaykeyCtrlStatus st = waykey_ctrl_passwd(getuid(), oldpw, lold, pw1, l1);
  waykey_secure_zero(oldpw, sizeof(oldpw));
  waykey_secure_zero(pw1, sizeof(pw1));
  waykey_secure_zero(pw2, sizeof(pw2));
  waykey_unlock_mem(oldpw, sizeof(oldpw));
  waykey_unlock_mem(pw1, sizeof(pw1));
  waykey_unlock_mem(pw2, sizeof(pw2));
  if (st != WAYKEY_CTRL_OK) {
    fprintf(stderr, "waykey: password change failed: %s\n", status_str(st));
    return 1;
  }
  printf("waykey: vault password updated\n");
  return 0;
}

static int cmd_list(void) {
  uint8_t *resp = NULL;
  size_t rlen = 0;
  WaykeyCtrlStatus st = waykey_ctrl_request(getuid(), WAYKEY_CTRL_LIST,
                                            NULL, 0, &resp, &rlen, 2500);
  if (st != WAYKEY_CTRL_OK) {
    fprintf(stderr, "waykey: list failed: %s\n", status_str(st));
    free_resp(resp, rlen);
    return 1;
  }
  if (rlen == 0) {
    printf("(no items in vault)\n");
  } else {
    printf("ID\tLABEL\tATTRIBUTES\n");
    fwrite(resp, 1, rlen, stdout);
  }
  free_resp(resp, rlen);
  return 0;
}

static int cmd_get(int argc, char **argv) {
  if (argc < 1) {
    fprintf(stderr, "Usage: waykey get <id | key=val [key2=val2 ...]>\n");
    return 1;
  }
  char query[2048];
  size_t qlen = 0;
  query[0] = '\0';
  for (int i = 0; i < argc; i++) {
    int n = snprintf(query + qlen, sizeof(query) - qlen, "%s%s",
                     i > 0 ? "\n" : "", argv[i]);
    if (n <= 0 || qlen + (size_t)n >= sizeof(query)) {
      fprintf(stderr, "waykey: query too long\n");
      return 1;
    }
    qlen += (size_t)n;
  }

  uint8_t *resp = NULL;
  size_t rlen = 0;
  WaykeyCtrlStatus st = waykey_ctrl_request(getuid(), WAYKEY_CTRL_GET,
                                            query, qlen, &resp, &rlen, 2500);
  if (st != WAYKEY_CTRL_OK) {
    fprintf(stderr, "waykey: get failed: %s\n", status_str(st));
    free_resp(resp, rlen);
    return 1;
  }
  if (resp && rlen > 0) {
    fwrite(resp, 1, rlen, stdout);
    if (isatty(STDOUT_FILENO) && resp[rlen - 1] != '\n') fputc('\n', stdout);
  }
  free_resp(resp, rlen);
  return 0;
}

static WaykeyCtrlStatus send_ctrl_set_item(const char *label,
                                           const char *content_type,
                                           const char *const *keys,
                                           const char *const *vals,
                                           uint16_t nattrs,
                                           const uint8_t *secret,
                                           uint32_t secret_len,
                                           char *id_out, size_t id_sz) {
  if (!label || secret_len > WAYKEY_MAX_SECRET_LEN) return WAYKEY_CTRL_ERR_INVALID;
  const char *ct = (content_type && content_type[0]) ? content_type : "text/plain";
  size_t total = strlen(label) + 1 + strlen(ct) + 1 + 2 + 4 + secret_len;
  for (uint16_t i = 0; i < nattrs; i++) {
    total += strlen(keys[i]) + 1 + strlen(vals[i]) + 1;
  }
  if (total > WAYKEY_MAX_CTRL_FRAME) return WAYKEY_CTRL_ERR_INVALID;

  uint8_t *buf = (uint8_t *)malloc(total);
  if (!buf) return WAYKEY_CTRL_ERR_GENERIC;
  waykey_lock_mem(buf, total);

  size_t pos = 0;
  size_t ll = strlen(label) + 1;
  memcpy(buf + pos, label, ll);
  pos += ll;
  size_t ctl = strlen(ct) + 1;
  memcpy(buf + pos, ct, ctl);
  pos += ctl;
  buf[pos++] = (uint8_t)((nattrs >> 8) & 0xFFU);
  buf[pos++] = (uint8_t)(nattrs & 0xFFU);
  for (uint16_t i = 0; i < nattrs; i++) {
    size_t kl = strlen(keys[i]) + 1;
    size_t vl = strlen(vals[i]) + 1;
    memcpy(buf + pos, keys[i], kl);
    pos += kl;
    memcpy(buf + pos, vals[i], vl);
    pos += vl;
  }
  buf[pos++] = (uint8_t)((secret_len >> 24) & 0xFFU);
  buf[pos++] = (uint8_t)((secret_len >> 16) & 0xFFU);
  buf[pos++] = (uint8_t)((secret_len >> 8) & 0xFFU);
  buf[pos++] = (uint8_t)(secret_len & 0xFFU);
  if (secret_len > 0 && secret) {
    memcpy(buf + pos, secret, secret_len);
    pos += secret_len;
  }

  uint8_t *resp = NULL;
  size_t rlen = 0;
  WaykeyCtrlStatus st = waykey_ctrl_request(getuid(), WAYKEY_CTRL_SET,
                                            buf, pos, &resp, &rlen, 3000);
  waykey_secure_zero(buf, total);
  waykey_unlock_mem(buf, total);
  free(buf);

  if (st == WAYKEY_CTRL_OK && id_out && id_sz > 0) {
    if (resp && rlen > 0) {
      size_t cp = rlen < id_sz - 1 ? rlen : id_sz - 1;
      memcpy(id_out, resp, cp);
      id_out[cp] = '\0';
    } else {
      id_out[0] = '\0';
    }
  }
  if (resp) {
    waykey_unlock_mem(resp, rlen + 1);
    free(resp);
  }
  return st;
}

static int cmd_set(int argc, char **argv) {
  if (argc < 1) {
    fprintf(stderr, "Usage: waykey set <label> [key=val ...] [--content-type TYPE] [--secret -]\n");
    return 1;
  }
  const char *label = argv[0];
  const char *content_type = "text/plain";
  bool force_stdin = false;
  const char *keys[64];
  const char *vals[64];
  char *copies[64];
  uint16_t nattrs = 0;
  memset(copies, 0, sizeof(copies));

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--secret") == 0 && i + 1 < argc) {
      if (strcmp(argv[i + 1], "-") == 0) force_stdin = true;
      i++;
      continue;
    }
    if (strcmp(argv[i], "--content-type") == 0 && i + 1 < argc) {
      content_type = argv[++i];
      continue;
    }
    char *eq = strchr(argv[i], '=');
    if (eq && eq > argv[i] && nattrs < 64) {
      char *cp = strdup(argv[i]);
      if (!cp) continue;
      char *ceq = strchr(cp, '=');
      *ceq = '\0';
      copies[nattrs] = cp;
      keys[nattrs] = cp;
      vals[nattrs] = ceq + 1;
      nattrs++;
    }
  }

  char *sec = (char *)calloc(1, WAYKEY_MAX_SECRET_LEN + 1);
  if (!sec) return 1;
  waykey_lock_mem(sec, WAYKEY_MAX_SECRET_LEN + 1);
  size_t slen = 0;
  if (!read_secret_line("Secret value: ", force_stdin, sec, WAYKEY_MAX_SECRET_LEN + 1, &slen)) {
    waykey_secure_zero(sec, WAYKEY_MAX_SECRET_LEN + 1);
    waykey_unlock_mem(sec, WAYKEY_MAX_SECRET_LEN + 1);
    free(sec);
    for (uint16_t i = 0; i < nattrs; i++) free(copies[i]);
    fprintf(stderr, "waykey: empty secret\n");
    return 1;
  }

  char id_buf[32] = "";
  WaykeyCtrlStatus st = send_ctrl_set_item(label, content_type, keys, vals, nattrs,
                                           (const uint8_t *)sec, (uint32_t)slen,
                                           id_buf, sizeof(id_buf));
  waykey_secure_zero(sec, WAYKEY_MAX_SECRET_LEN + 1);
  waykey_unlock_mem(sec, WAYKEY_MAX_SECRET_LEN + 1);
  free(sec);
  for (uint16_t i = 0; i < nattrs; i++) free(copies[i]);

  if (st != WAYKEY_CTRL_OK) {
    fprintf(stderr, "waykey: set failed: %s\n", status_str(st));
    return 1;
  }
  printf("waykey: stored item id=%s\n", id_buf[0] ? id_buf : "ok");
  return 0;
}

static int cmd_delete(int argc, char **argv) {
  if (argc < 1) {
    fprintf(stderr, "Usage: waykey delete <id>\n");
    return 1;
  }
  WaykeyCtrlStatus st = waykey_ctrl_request(getuid(), WAYKEY_CTRL_DELETE,
                                            argv[0], strlen(argv[0]), NULL, NULL, 2500);
  if (st != WAYKEY_CTRL_OK) {
    fprintf(stderr, "waykey: delete failed: %s\n", status_str(st));
    return 1;
  }
  printf("waykey: deleted item %s\n", argv[0]);
  return 0;
}

static int cmd_policy(int argc, char **argv) {
  if (argc < 2 || strcmp(argv[0], "check") != 0) {
    fprintf(stderr,
            "Usage: waykey policy check <action_id> [--policy PATH] [--sandboxed] [--exe PATH] [--user NAME]\n");
    return 1;
  }
  const char *action_id = argv[1];
  const char *policy_override = NULL;
  bool sandboxed = false;
  const char *caller_exe = NULL;
  const char *user_override = NULL;

  for (int i = 2; i < argc; i++) {
    if (strcmp(argv[i], "--policy") == 0 && i + 1 < argc) {
      policy_override = argv[++i];
    } else if (strcmp(argv[i], "--sandboxed") == 0) {
      sandboxed = true;
    } else if (strcmp(argv[i], "--exe") == 0 && i + 1 < argc) {
      caller_exe = argv[++i];
    } else if (strcmp(argv[i], "--user") == 0 && i + 1 < argc) {
      user_override = argv[++i];
    }
  }

  WaykeyPolicyEngine *eng = waykey_policy_new();
  if (!eng) return 1;

  char ppath[512] = "";
  if (policy_override && policy_override[0]) {
    snprintf(ppath, sizeof(ppath), "%s", policy_override);
  } else {
    (void)waykey_get_policy_path(ppath, sizeof(ppath));
  }

  if (ppath[0] && access(ppath, R_OK) == 0) {
    char err[256] = "";
    if (!waykey_policy_load_file(eng, ppath, err, sizeof(err))) {
      fprintf(stderr, "waykey: policy parse error in %s: %s\n", ppath, err);
      waykey_policy_free(eng);
      return 1;
    }
    printf("policy_file=%s (rules=%zu)\n", ppath, waykey_policy_rule_count(eng));
  } else {
    printf("policy_file=built-in-defaults\n");
  }

  struct passwd *pw = getpwuid(getuid());
  const char *user = user_override ? user_override : (pw && pw->pw_name ? pw->pw_name : "");
  WaykeyPolicyQuery q = {
      .action_id = action_id,
      .session_type = getenv("XDG_SESSION_TYPE") ? getenv("XDG_SESSION_TYPE") : "wayland",
      .username = user,
      .seat = getenv("XDG_SEAT") ? getenv("XDG_SEAT") : "seat0",
      .desktop = getenv("XDG_CURRENT_DESKTOP") ? getenv("XDG_CURRENT_DESKTOP") : "modernwm",
      .caller_exe = caller_exe ? caller_exe : "",
      .caller_sandboxed = sandboxed,
  };
  WaykeyPolicyVerdict v = waykey_policy_evaluate(eng, &q);
  printf("action=%s\ndecision=%s\nrisk=%s\naudit=%s\nreason=%s\n",
         action_id,
         v.decision == WAYKEY_POLICY_DENY ? "DENY" : "PROMPT",
         waykey_risk_label(v.risk),
         v.audit ? "yes" : "no",
         v.reason);
  waykey_policy_free(eng);
  return v.decision == WAYKEY_POLICY_DENY ? 2 : 0;
}

/* Set while waykeyd has been told to release org.freedesktop.secrets for the import. */
static bool g_import_released_bus = false;

static int cmd_import_gnome_impl(void) {
#ifndef WAYKEY_HAS_SYSTEMD
  fprintf(stderr, "waykey: import-gnome requires systemd sd-bus support\n");
  return 1;
#else
  sd_bus *bus = NULL;
  if (sd_bus_open_user(&bus) < 0 || !bus) {
    fprintf(stderr, "waykey: failed to connect to D-Bus session bus\n");
    return 1;
  }

  /* If waykeyd currently owns org.freedesktop.secrets, ask it to release the bus name temporarily */
  bool released_waykeyd_bus = false;
  g_import_released_bus = false;
  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message *reply = NULL;
  uint32_t owner_pid = 0;
  int r = sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                             "org.freedesktop.DBus", "GetConnectionUnixProcessID",
                             &err, &reply, "s", "org.freedesktop.secrets");
  if (r >= 0 && reply) {
    (void)sd_bus_message_read(reply, "u", &owner_pid);
    sd_bus_message_unref(reply);
    reply = NULL;
    char exe[256] = "";
    if (owner_pid > 0 && waykey_get_pid_exe((pid_t)owner_pid, exe, sizeof(exe)) &&
        strstr(exe, "waykeyd") != NULL) {
      if (waykey_ctrl_request(getuid(), WAYKEY_CTRL_RELEASE_BUS, "1", 1, NULL, NULL, 2000) == WAYKEY_CTRL_OK) {
        released_waykeyd_bus = true;
        g_import_released_bus = true;
      }
    }
  }
  sd_bus_error_free(&err);

  /* Open plain session on external Secret Service (may D-Bus activate gnome-keyring-daemon) */
  sd_bus_message *open_call = NULL;
  r = sd_bus_message_new_method_call(bus, &open_call, "org.freedesktop.secrets",
                                     "/org/freedesktop/secrets",
                                     "org.freedesktop.Secret.Service", "OpenSession");
  if (r < 0) {
    if (released_waykeyd_bus) {
      (void)waykey_ctrl_request(getuid(), WAYKEY_CTRL_RELEASE_BUS, "0", 1, NULL, NULL, 2000);
    }
    sd_bus_unref(bus);
    return 1;
  }
  sd_bus_message_append(open_call, "s", "plain");
  sd_bus_message_open_container(open_call, 'v', "s");
  sd_bus_message_append(open_call, "s", "");
  sd_bus_message_close_container(open_call);

  reply = NULL;
  r = sd_bus_call(bus, open_call, 5000000ULL, &err, &reply);
  sd_bus_message_unref(open_call);
  if (r < 0 || !reply) {
    fprintf(stderr, "waykey: OpenSession on external Secret Service failed: %s\n",
            err.message ? err.message : strerror(-r));
    sd_bus_error_free(&err);
    if (released_waykeyd_bus) {
      (void)waykey_ctrl_request(getuid(), WAYKEY_CTRL_RELEASE_BUS, "0", 1, NULL, NULL, 2000);
    }
    sd_bus_unref(bus);
    return 1;
  }
  (void)sd_bus_message_skip(reply, "v");
  const char *ses_path = NULL;
  char ses_copy[256] = "";
  if (sd_bus_message_read(reply, "o", &ses_path) >= 0 && ses_path) {
    snprintf(ses_copy, sizeof(ses_copy), "%s", ses_path);
  }
  sd_bus_message_unref(reply);
  sd_bus_error_free(&err);
  if (!ses_copy[0]) {
    if (released_waykeyd_bus) {
      (void)waykey_ctrl_request(getuid(), WAYKEY_CTRL_RELEASE_BUS, "0", 1, NULL, NULL, 2000);
    }
    sd_bus_unref(bus);
    return 1;
  }

  /* Verify we are not accidentally talking to waykeyd itself */
  reply = NULL;
  if (sd_bus_call_method(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                         "org.freedesktop.DBus", "GetConnectionUnixProcessID",
                         NULL, &reply, "s", "org.freedesktop.secrets") >= 0 && reply) {
    uint32_t ext_pid = 0;
    (void)sd_bus_message_read(reply, "u", &ext_pid);
    sd_bus_message_unref(reply);
    char exe[256] = "";
    if (ext_pid > 0 && waykey_get_pid_exe((pid_t)ext_pid, exe, sizeof(exe)) &&
        strstr(exe, "waykeyd") != NULL) {
      fprintf(stderr, "waykey: no external Secret Service daemon (e.g. gnome-keyring-daemon) available\n");
      sd_bus_unref(bus);
      return 1; /* wrapper re-acquires the bus name */
    }
  }

  /* Read default collection path */
  reply = NULL;
  r = sd_bus_call_method(bus, "org.freedesktop.secrets", "/org/freedesktop/secrets",
                         "org.freedesktop.Secret.Service", "ReadAlias",
                         &err, &reply, "s", "default");
  char col_path[256] = "/org/freedesktop/secrets/collection/login";
  if (r >= 0 && reply) {
    const char *cp = NULL;
    if (sd_bus_message_read(reply, "o", &cp) >= 0 && cp && strcmp(cp, "/") != 0) {
      snprintf(col_path, sizeof(col_path), "%s", cp);
    }
    sd_bus_message_unref(reply);
  }
  sd_bus_error_free(&err);

  /* If source collection is locked, request unlock before enumerating secrets */
  int is_locked = 0;
  if (sd_bus_get_property_trivial(bus, "org.freedesktop.secrets", col_path,
                                  "org.freedesktop.Secret.Collection", "Locked",
                                  NULL, 'b', &is_locked) >= 0 && is_locked) {
    sd_bus_message *ucall = NULL;
    if (sd_bus_message_new_method_call(bus, &ucall, "org.freedesktop.secrets",
                                       "/org/freedesktop/secrets",
                                       "org.freedesktop.Secret.Service", "Unlock") >= 0) {
      sd_bus_message_open_container(ucall, 'a', "o");
      sd_bus_message_append(ucall, "o", col_path);
      sd_bus_message_close_container(ucall);
      sd_bus_message *urep = NULL;
      if (sd_bus_call(bus, ucall, 10000000ULL, NULL, &urep) >= 0 && urep) {
        (void)sd_bus_message_skip(urep, "ao");
        const char *pp = NULL;
        if (sd_bus_message_read(urep, "o", &pp) >= 0 && pp && strcmp(pp, "/") != 0) {
          (void)sd_bus_call_method(bus, "org.freedesktop.secrets", pp,
                                   "org.freedesktop.Secret.Prompt", "Prompt",
                                   NULL, NULL, "s", "");
          fprintf(stderr, "waykey: external keyring requested interactive unlock; unlock it and re-run if items are skipped.\n");
        }
        sd_bus_message_unref(urep);
      }
      sd_bus_message_unref(ucall);
    }
  }

  /* Fetch Items array from collection */
  reply = NULL;
  r = sd_bus_get_property(bus, "org.freedesktop.secrets", col_path,
                          "org.freedesktop.Secret.Collection", "Items",
                          &err, &reply, "ao");
  if (r < 0 || !reply) {
    fprintf(stderr, "waykey: could not read items from %s (%s)\n",
            col_path, err.message ? err.message : strerror(-r));
    sd_bus_error_free(&err);
    if (released_waykeyd_bus) {
      (void)waykey_ctrl_request(getuid(), WAYKEY_CTRL_RELEASE_BUS, "0", 1, NULL, NULL, 2000);
    }
    sd_bus_unref(bus);
    return 1;
  }

  size_t imported = 0;
  size_t skipped = 0;
  if (sd_bus_message_enter_container(reply, 'a', "o") >= 0) {
    const char *item_path = NULL;
    while (sd_bus_message_read(reply, "o", &item_path) > 0 && item_path) {
      char *label = NULL;
      (void)sd_bus_get_property_string(bus, "org.freedesktop.secrets", item_path,
                                       "org.freedesktop.Secret.Item", "Label", NULL, &label);

      /* Read Attributes */
      sd_bus_message *am = NULL;
      const char *keys[64];
      const char *vals[64];
      char *kown[64];
      char *vown[64];
      uint16_t nattrs = 0;
      if (sd_bus_get_property(bus, "org.freedesktop.secrets", item_path,
                              "org.freedesktop.Secret.Item", "Attributes",
                              NULL, &am, "a{ss}") >= 0 && am) {
        if (sd_bus_message_enter_container(am, 'a', "{ss}") >= 0) {
          while (nattrs < 64 && sd_bus_message_enter_container(am, 'e', "ss") > 0) {
            const char *ak = NULL, *av = NULL;
            if (sd_bus_message_read(am, "ss", &ak, &av) >= 0 && ak && av) {
              char *kd = strdup(ak);
              char *vd = strdup(av);
              if (!kd || !vd) {
                free(kd);
                free(vd);
              } else {
                kown[nattrs] = kd;
                vown[nattrs] = vd;
                keys[nattrs] = kd;
                vals[nattrs] = vd;
                nattrs++;
              }
            }
            sd_bus_message_exit_container(am);
          }
          sd_bus_message_exit_container(am);
        }
        sd_bus_message_unref(am);
      }

      /* Read Secret */
      sd_bus_message *sm = NULL;
      if (sd_bus_call_method(bus, "org.freedesktop.secrets", item_path,
                             "org.freedesktop.Secret.Item", "GetSecret",
                             NULL, &sm, "o", ses_copy) >= 0 && sm) {
        if (sd_bus_message_enter_container(sm, 'r', "oayays") >= 0) {
          const char *sp = NULL;
          const void *param = NULL, *val = NULL;
          size_t plen = 0, vlen = 0;
          const char *ct = NULL;
          if (sd_bus_message_read(sm, "o", &sp) >= 0 &&
              sd_bus_message_read_array(sm, 'y', &param, &plen) >= 0 &&
              sd_bus_message_read_array(sm, 'y', &val, &vlen) >= 0 &&
              sd_bus_message_read(sm, "s", &ct) >= 0 &&
              vlen <= WAYKEY_MAX_SECRET_LEN) {
            if (send_ctrl_set_item(label ? label : "Imported Secret",
                                   (ct && ct[0]) ? ct : "text/plain",
                                   keys, vals, nattrs,
                                   (const uint8_t *)val, (uint32_t)vlen,
                                   NULL, 0) == WAYKEY_CTRL_OK) {
              imported++;
            } else {
              skipped++;
            }
          } else {
            skipped++;
          }
          sd_bus_message_exit_container(sm);
        }
        sd_bus_message_unref(sm);
      } else {
        skipped++;
      }

      for (uint16_t i = 0; i < nattrs; i++) {
        free(kown[i]);
        free(vown[i]);
      }
      free(label);
    }
    sd_bus_message_exit_container(reply);
  }
  sd_bus_message_unref(reply);

  (void)sd_bus_call_method(bus, "org.freedesktop.secrets", ses_copy,
                           "org.freedesktop.Secret.Session", "Close",
                           NULL, NULL, "");
  sd_bus_unref(bus);
  if (released_waykeyd_bus) {
    (void)waykey_ctrl_request(getuid(), WAYKEY_CTRL_RELEASE_BUS, "0", 1, NULL, NULL, 2000);
  }
  printf("waykey: imported %zu items (%zu skipped)\n", imported, skipped);
  return 0;
#endif
}

static int cmd_import_gnome(void) {
  int rc = cmd_import_gnome_impl();
  /* Single exit point: always hand the bus name back to waykeyd if we released it. */
  if (g_import_released_bus) {
    (void)waykey_ctrl_request(getuid(), WAYKEY_CTRL_RELEASE_BUS, "0", 1, NULL, NULL, 2000);
    g_import_released_bus = false;
  }
  return rc;
}

static int cmd_sync_env(void) {
  WaykeyCtrlStatus st = waykey_ctrl_sync_env(getuid(),
                                             getenv("WAYLAND_DISPLAY"),
                                             getenv("DBUS_SESSION_BUS_ADDRESS"),
                                             getenv("XDG_SESSION_ID"));
  if (st != WAYKEY_CTRL_OK) {
    fprintf(stderr, "waykey: sync-env failed: %s\n", status_str(st));
    return 1;
  }
  return 0;
}

static void print_usage(void) {
  printf(
      "waykey — ModernWM unified Polkit agent & Secret Service CLI\n"
      "\n"
      "Usage:\n"
      "  waykey status                                Show waykeyd Polkit & vault status\n"
      "  waykey sync-env                              Push WAYLAND_DISPLAY/DBUS/XDG_SESSION_ID to waykeyd\n"
      "  waykey list                                  List items in the unlocked login vault\n"
      "  waykey get <id | key=val ...>                Print a secret value to stdout\n"
      "  waykey set <label> [key=val ...] [--secret -] Store or update a secret\n"
      "  waykey delete <id>                           Delete an item by numeric ID\n"
      "  waykey lock                                  Lock vault and wipe keys from RAM\n"
      "  waykey unlock [--stdin]                      Unlock the login vault\n"
      "  waykey passwd                                Re-key vault with a new password\n"
      "  waykey policy check <action_id> [options]    Evaluate Polkit risk & guard policy\n"
      "  waykey import-gnome                          Migrate unlocked items via org.freedesktop.secrets\n");
}

int main(int argc, char **argv) {
  (void)prctl(PR_SET_DUMPABLE, 0);

  if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
    print_usage();
    return 0;
  }

  const char *cmd = argv[1];
  if (strcmp(cmd, "status") == 0) return cmd_status();
  if (strcmp(cmd, "sync-env") == 0) return cmd_sync_env();
  if (strcmp(cmd, "lock") == 0) return cmd_lock();
  if (strcmp(cmd, "unlock") == 0) return cmd_unlock(argc - 2, argv + 2);
  if (strcmp(cmd, "passwd") == 0) return cmd_passwd();
  if (strcmp(cmd, "list") == 0) return cmd_list();
  if (strcmp(cmd, "get") == 0) return cmd_get(argc - 2, argv + 2);
  if (strcmp(cmd, "set") == 0) return cmd_set(argc - 2, argv + 2);
  if (strcmp(cmd, "delete") == 0) return cmd_delete(argc - 2, argv + 2);
  if (strcmp(cmd, "policy") == 0) return cmd_policy(argc - 2, argv + 2);
  if (strcmp(cmd, "import-gnome") == 0) return cmd_import_gnome();

  fprintf(stderr, "waykey: unknown subcommand '%s'\n", cmd);
  print_usage();
  return 1;
}
