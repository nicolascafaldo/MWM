/*
 * waykeyd.c — Unified ModernWM Native Polkit Authentication Agent &
 * Freedesktop Secret Service (org.freedesktop.secrets) Daemon.
 *
 * One memory-hardened C11 process (PR_SET_DUMPABLE=0) multiplexing:
 *   1. System sd-bus: org.freedesktop.PolicyKit1.AuthenticationAgent
 *      (with setuid polkit-agent-helper-1 PAM pipe + JSON policy risk guard)
 *   2. Session sd-bus: org.freedesktop.secrets
 *      (dh-ietf1024-sha256-aes128-cbc-pkcs7 only; "plain" sessions are
 *      rejected — see the F9 note at ss_open_session — + Argon2id/AES-256-GCM vault)
 *   3. Local 0600 SO_PEERCRED control socket ($XDG_RUNTIME_DIR/waykey/control.sock)
 *      for pam_waykey.so, mlock lock/re-unlock sync, and waykey CLI
 *   4. Built-in Dark Ash zwlr-layer-shell-v1 overlay UI (waykey_ui)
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

#include "waykey_common.h"
#include "waykey_policy.h"
#include "waykey_ui.h"
#include "waykey_vault.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <systemd/sd-bus.h>
#include <systemd/sd-login.h>
#include <time.h>
#include <unistd.h>

#define WAYKEY_POLKIT_PATH       "/org/modernwm/Waykey/PolkitAgent"
#define WAYKEY_LOGIN_COL_PATH    "/org/freedesktop/secrets/collection/login"
#define WAYKEY_ALIAS_DEF_PATH    "/org/freedesktop/secrets/aliases/default"
#define WAYKEY_MAX_SESSIONS      64
#define WAYKEY_MAX_QUEUE         16
#define WAYKEY_MAX_RETRIES       5
#define WAYKEY_MAX_PENDING_PR    32
/* Control-socket vault-unlock rate limit (F7): after this many consecutive
 * failures, impose a cooldown that doubles per further failure from the base
 * delay, capped. A successful unlock resets both counter and cooldown. */
#define WAYKEY_UNLOCK_FAIL_THRESHOLD   5
#define WAYKEY_UNLOCK_BASE_COOLDOWN_SEC 1L
#define WAYKEY_UNLOCK_MAX_COOLDOWN_SEC  60L

typedef struct {
  bool active;
  uint64_t id;
  char path[96];
  char owner[128];
  bool encrypted; /* always true for active sessions: "plain" is rejected (F9) */
  uint8_t aes_key[WAYKEY_AES128_KEY_LEN];
} SecretSession;

typedef struct {
  bool active;
  char path[96];
  char owner[128];
  bool is_create;
  char **req_paths;
  size_t n_req_paths;
} PendingPrompt;

typedef enum {
  PROMPT_KIND_POLKIT = 0,
  PROMPT_KIND_KEYRING = 1,
  PROMPT_KIND_SEARCH_UNLOCK = 2,
} PromptKind;

typedef struct {
  PromptKind kind;

  /* Polkit fields */
  sd_bus_message *polkit_msg;
  char cookie[256];
  char action_id[256];
  char message[512];
  char caller_info[384];
  WaykeyRiskLevel risk;
  char identities[WAYKEY_UI_MAX_IDENTITIES][64];
  int identity_count;
  int selected_identity;

  /* Keyring prompt fields */
  uint64_t prompt_id;
  char prompt_path[96];
  char owner[128]; /* D-Bus unique sender that created the prompt (F6) */
  char requester_info[256];
  bool is_create;
  char **req_paths;
  size_t n_req_paths;

  /* Deferred SearchItems unlock fields */
  sd_bus_message *search_msg;
  bool search_is_service;
  WaykeyAttr *search_attrs;
  size_t search_n_attrs;
} QueuedPrompt;

typedef struct {
  sd_bus *sys_bus;
  sd_bus *ses_bus;
  bool enable_polkit;
  bool enable_secrets;
  bool bus_released;
  bool ses_bus_claimed;
  bool polkit_registered;
  struct timespec last_bus_retry;
  /* Rate-limit state for name-claim failure warnings (see ensure_buses) */
  struct timespec last_claim_warn;
  int last_claim_warn_rc;
  /* Rate-limit state for sd_bus_open_user failure warnings (see ensure_buses) */
  struct timespec last_open_warn;
  int last_open_warn_rc;
  char session_id[128];

  WaykeyPolicyEngine *policy;
  WaykeyVault *login_vault;

  int ctrl_fd;
  char ctrl_sock_path[256];

  SecretSession sessions[WAYKEY_MAX_SESSIONS];
  uint64_t next_session_id;
  uint64_t next_prompt_id;
  PendingPrompt pending_prompts[WAYKEY_MAX_PENDING_PR];

  QueuedPrompt queue[WAYKEY_MAX_QUEUE];
  int queue_count;

  bool has_active;
  QueuedPrompt active;
  WaykeyUi *ui;

  /* Polkit setuid helper process */
  pid_t helper_pid;
  int helper_in_fd;
  int helper_out_fd;
  char helper_line_buf[1024];
  size_t helper_line_len;
  int retry_count;

  /* Control-socket UNLOCK rate limit (F7): consecutive-failure counter and
   * cooldown deadline on CLOCK_MONOTONIC (zero = no cooldown). */
  int unlock_fail_count;
  struct timespec unlock_cooldown_until;
} WaykeyDaemon;

static void free_path_list(char **paths, size_t n) {
  if (!paths) return;
  for (size_t i = 0; i < n; i++) free(paths[i]);
  free(paths);
}

static void free_attr_list(WaykeyAttr *attrs, size_t n);

static void free_prompt_owned(QueuedPrompt *qp) {
  if (!qp) return;
  if (qp->polkit_msg) {
    sd_bus_message_unref(qp->polkit_msg);
    qp->polkit_msg = NULL;
  }
  if (qp->search_msg) {
    sd_bus_message_unref(qp->search_msg);
    qp->search_msg = NULL;
  }
  free_path_list(qp->req_paths, qp->n_req_paths);
  qp->req_paths = NULL;
  qp->n_req_paths = 0;
  if (qp->search_attrs) {
    free_attr_list(qp->search_attrs, qp->search_n_attrs);
    free(qp->search_attrs);
    qp->search_attrs = NULL;
    qp->search_n_attrs = 0;
  }
}

static void clear_pending_prompt(PendingPrompt *pp) {
  if (!pp) return;
  free_path_list(pp->req_paths, pp->n_req_paths);
  memset(pp, 0, sizeof(*pp));
}

static PendingPrompt *find_pending_prompt(WaykeyDaemon *d, const char *path) {
  if (!path || !path[0]) return NULL;
  for (int i = 0; i < WAYKEY_MAX_PENDING_PR; i++) {
    if (d->pending_prompts[i].active && strcmp(d->pending_prompts[i].path, path) == 0) {
      return &d->pending_prompts[i];
    }
  }
  return NULL;
}

static bool record_pending_prompt(WaykeyDaemon *d, const char *path, const char *owner,
                                  bool is_create, char **req_paths, size_t n_req_paths) {
  int slot = -1;
  for (int i = 0; i < WAYKEY_MAX_PENDING_PR; i++) {
    if (!d->pending_prompts[i].active) { slot = i; break; }
  }
  if (slot < 0) {
    slot = 0;
    clear_pending_prompt(&d->pending_prompts[0]);
  }
  PendingPrompt *pp = &d->pending_prompts[slot];
  memset(pp, 0, sizeof(*pp));
  pp->active = true;
  snprintf(pp->path, sizeof(pp->path), "%s", path ? path : "");
  if (owner) snprintf(pp->owner, sizeof(pp->owner), "%s", owner);
  pp->is_create = is_create;
  pp->req_paths = req_paths;
  pp->n_req_paths = n_req_paths;
  return true;
}

/* CSPRNG bytes for prompt IDs (F6): getrandom(2), /dev/urandom fallback. */
static bool fill_random_daemon(uint8_t *out, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = getrandom(out + got, len - got, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      if (errno != ENOSYS) break;
      /* ENOSYS (ancient kernel): fall back to /dev/urandom below. */
      int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
      if (fd < 0) return false;
      while (got < len) {
        ssize_t r = read(fd, out + got, len - got);
        if (r < 0) {
          if (errno == EINTR) continue;
          close(fd);
          return false;
        }
        if (r == 0) {
          close(fd);
          return false;
        }
        got += (size_t)r;
      }
      close(fd);
      return true;
    }
    got += (size_t)n;
  }
  return got == len;
}

/*
 * Allocate an unpredictable prompt object path (F6): sequential ids under
 * /org/freedesktop/secrets/prompt/ were guessable by any bus client, letting
 * it race Prompt.Run/Dismiss on another client's prompt. The path is
 * "p<seq><16 hex from the CSPRNG>" (hex only: '-' is not a valid D-Bus
 * object-path character). Fails closed if randomness is unavailable.
 */
static bool make_prompt_path(WaykeyDaemon *d, char *out, size_t out_sz) {
  static const char hexd[] = "0123456789abcdef";
  for (int attempt = 0; attempt < 8; attempt++) {
    uint8_t rnd[8];
    if (!fill_random_daemon(rnd, sizeof(rnd))) return false;
    char suffix[17];
    for (size_t i = 0; i < sizeof(rnd); i++) {
      suffix[2 * i] = hexd[rnd[i] >> 4];
      suffix[2 * i + 1] = hexd[rnd[i] & 0x0F];
    }
    suffix[16] = '\0';
    uint64_t seq = ++d->next_prompt_id;
    int n = snprintf(out, out_sz, "/org/freedesktop/secrets/prompt/p%lu%s",
                     (unsigned long)seq, suffix);
    if (n <= 0 || (size_t)n >= out_sz) return false;
    if (find_pending_prompt(d, out)) continue;
    if (d->has_active && d->active.kind == PROMPT_KIND_KEYRING &&
        strcmp(d->active.prompt_path, out) == 0) {
      continue;
    }
    bool queued_collision = false;
    for (int i = 0; i < d->queue_count; i++) {
      if (d->queue[i].kind == PROMPT_KIND_KEYRING &&
          strcmp(d->queue[i].prompt_path, out) == 0) {
        queued_collision = true;
        break;
      }
    }
    if (!queued_collision) return true;
  }
  return false;
}

/*
 * Owner (creating D-Bus sender) of a live prompt path, or NULL if no live
 * prompt (pending, queued, or active) matches. Used by Prompt.Run/Dismiss
 * ownership checks and by the prompt fallback finder (F6).
 */
static const char *live_prompt_owner(const WaykeyDaemon *d, const char *path) {
  if (!path || !path[0]) return NULL;
  for (int i = 0; i < WAYKEY_MAX_PENDING_PR; i++) {
    if (d->pending_prompts[i].active && strcmp(d->pending_prompts[i].path, path) == 0) {
      return d->pending_prompts[i].owner[0] ? d->pending_prompts[i].owner : NULL;
    }
  }
  if (d->has_active && d->active.kind == PROMPT_KIND_KEYRING &&
      strcmp(d->active.prompt_path, path) == 0) {
    return d->active.owner[0] ? d->active.owner : NULL;
  }
  for (int i = 0; i < d->queue_count; i++) {
    if (d->queue[i].kind == PROMPT_KIND_KEYRING &&
        strcmp(d->queue[i].prompt_path, path) == 0) {
      return d->queue[i].owner[0] ? d->queue[i].owner : NULL;
    }
  }
  return NULL;
}

static void emit_collection_signals(WaykeyDaemon *d, bool lock_changed, bool items_changed,
                                    bool label_changed, const char *created_item,
                                    const char *deleted_item, const char *changed_item) {
  if (!d || !d->ses_bus) return;
  static const char *const col_paths[2] = {WAYKEY_LOGIN_COL_PATH, WAYKEY_ALIAS_DEF_PATH};

  (void)sd_bus_emit_signal(d->ses_bus, "/org/freedesktop/secrets",
                           "org.freedesktop.Secret.Service", "CollectionChanged",
                           "o", WAYKEY_LOGIN_COL_PATH);
  for (int i = 0; i < 2; i++) {
    if (created_item && created_item[0]) {
      (void)sd_bus_emit_signal(d->ses_bus, col_paths[i], "org.freedesktop.Secret.Collection",
                               "ItemCreated", "o", created_item);
    }
    if (deleted_item && deleted_item[0]) {
      (void)sd_bus_emit_signal(d->ses_bus, col_paths[i], "org.freedesktop.Secret.Collection",
                               "ItemDeleted", "o", deleted_item);
    }
    if (changed_item && changed_item[0]) {
      (void)sd_bus_emit_signal(d->ses_bus, col_paths[i], "org.freedesktop.Secret.Collection",
                               "ItemChanged", "o", changed_item);
    }
    const char *props[5];
    int np = 0;
    if (lock_changed) props[np++] = "Locked";
    if (items_changed) props[np++] = "Items";
    if (label_changed) props[np++] = "Label";
    if (items_changed || label_changed || changed_item) props[np++] = "Modified";
    props[np] = NULL;
    if (np > 0) {
      (void)sd_bus_emit_properties_changed_strv(d->ses_bus, col_paths[i],
                                                "org.freedesktop.Secret.Collection",
                                                (char **)props);
    }
  }
}

static int send_search_reply(WaykeyDaemon *d, sd_bus_message *m, bool is_service,
                             const WaykeyAttr *query, size_t n_query) {
  if (!d || !d->ses_bus || !m) return -EINVAL;
  sd_bus_message *reply = NULL;
  if (sd_bus_message_new_method_return(m, &reply) < 0 || !reply) return -ENOMEM;

  sd_bus_message_open_container(reply, 'a', "o");
  if (d->login_vault && d->login_vault->unlocked && d->login_vault->n_items > 0) {
    size_t cap = d->login_vault->n_items;
    uint64_t *ids = (uint64_t *)malloc(cap * sizeof(uint64_t));
    if (ids) {
      size_t found = waykey_vault_search(d->login_vault, query, n_query, ids, cap);
      for (size_t i = 0; i < found && i < cap; i++) {
        char p[128];
        snprintf(p, sizeof(p), "%s/%lu", WAYKEY_LOGIN_COL_PATH, (unsigned long)ids[i]);
        sd_bus_message_append(reply, "o", p);
      }
      free(ids);
    }
  }
  sd_bus_message_close_container(reply);

  if (is_service) {
    sd_bus_message_open_container(reply, 'a', "o");
    sd_bus_message_close_container(reply);
  }

  int r = sd_bus_send(d->ses_bus, reply, NULL);
  sd_bus_message_unref(reply);
  return r >= 0 ? 1 : r;
}

static volatile sig_atomic_t g_running = 1;

/* Strict unsigned parse: whole string must be digits, no overflow, no trailing garbage. */
static bool parse_u64_strict(const char *str, uint64_t *out) {
  if (!str || !*str || *str == '-' || *str == '+' || isspace((unsigned char)*str)) return false;
  errno = 0;
  char *end = NULL;
  unsigned long long v = strtoull(str, &end, 10);
  if (errno != 0 || end == str || *end != '\0') return false;
  *out = (uint64_t)v;
  return true;
}

/* True if the current process user belongs to group gid. */
static bool identity_in_group(gid_t gid) {
  if (getgid() == gid || getegid() == gid) return true;
  int n = getgroups(0, NULL);
  if (n <= 0) return false;
  gid_t *list = (gid_t *)calloc((size_t)n, sizeof(gid_t));
  if (!list) return false;
  bool found = false;
  int got = getgroups(n, list);
  for (int i = 0; i < got; i++) if (list[i] == gid) { found = true; break; }
  free(list);
  return found;
}

static void on_signal(int sig) {
  (void)sig;
  g_running = 0;
}

static bool bus_caller_is_sandboxed(sd_bus_message *m, pid_t *pid_out) {
  if (pid_out) *pid_out = 0;
  sd_bus_creds *creds = NULL;
  if (sd_bus_query_sender_creds(m, SD_BUS_CREDS_PID, &creds) < 0 || !creds) {
    return true;
  }
  pid_t pid = 0;
  int r = sd_bus_creds_get_pid(creds, &pid);
  sd_bus_creds_unref(creds);
  if (r < 0 || pid <= 0) {
    return true;
  }
  if (pid_out) *pid_out = pid;
  return waykey_is_pid_sandboxed(pid);
}

/*
 * Sandbox gate for read-only property getters (F6). Getters receive the
 * reply message being built, which does not reliably carry the requester,
 * so attribute the caller via sd_bus_get_current_message() (the request
 * being dispatched). Fail closed (deny) when the caller cannot be
 * attributed to a non-sandboxed PID.
 */
static int prop_sandbox_gate(sd_bus *bus, sd_bus_message *reply, sd_bus_error *ret_error) {
  sd_bus_message *who = bus ? sd_bus_get_current_message(bus) : NULL;
  if (!who) who = reply;
  if (!who || bus_caller_is_sandboxed(who, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot access host keyring");
  }
  return 0;
}

/*
 * Authenticate a system-bus sender as polkitd (F2). The vtable methods are
 * UNPRIVILEGED, so without this check any local user could forge
 * BeginAuthentication/CancelAuthentication calls. Sender creds come from the
 * bus broker (kernel-verified): require the polkitd uid and a live PID, and
 * fail closed when creds cannot be obtained. The broker may omit the UID from
 * the message creds, so request SD_BUS_CREDS_AUGMENT to let sd-bus resolve it
 * from the kernel-verified sender PID. Only root-held processes can present
 * uid 0.
 */
static bool bus_sender_is_polkitd(sd_bus_message *m) {
  sd_bus_creds *creds = NULL;
  if (sd_bus_query_sender_creds(m, SD_BUS_CREDS_UID | SD_BUS_CREDS_PID | SD_BUS_CREDS_AUGMENT,
                                &creds) < 0 ||
      !creds) {
    return false;
  }
  uid_t uid = (uid_t)-1;
  pid_t pid = 0;
  int ruid = sd_bus_creds_get_uid(creds, &uid);
  int rpid = sd_bus_creds_get_pid(creds, &pid);
  sd_bus_creds_unref(creds);
  if (ruid < 0 || rpid < 0 || pid <= 0) return false;
  /* polkitd runs as root on some distros and as its own unprivileged
   * "polkitd" user on others (e.g. Fedora), so accept either. */
  if (uid == 0) return true;
  static uid_t polkitd_uid;
  static bool polkitd_uid_resolved;
  if (!polkitd_uid_resolved) {
    struct passwd *pw = getpwnam("polkitd");
    polkitd_uid = pw ? pw->pw_uid : (uid_t)-1;
    polkitd_uid_resolved = true;
  }
  return polkitd_uid != (uid_t)-1 && uid == polkitd_uid;
}

static const char *find_polkit_helper_bin(void) {
  static const char *const candidates[] = {
      "/usr/libexec/polkit-1/polkit-agent-helper-1",
      "/usr/lib/polkit-1/polkit-agent-helper-1",
      "/usr/lib/policykit-1/polkit-agent-helper-1",
      NULL,
  };
  for (int i = 0; candidates[i]; i++) {
    if (access(candidates[i], X_OK) == 0) return candidates[i];
  }
  return NULL;
}

/* ------------------------------------------------------------------ *
 * Polkit Helper Subprocess Lifecycle
 * ------------------------------------------------------------------ */

static void stop_polkit_helper(WaykeyDaemon *d) {
  if (d->helper_in_fd >= 0) {
    close(d->helper_in_fd);
    d->helper_in_fd = -1;
  }
  if (d->helper_out_fd >= 0) {
    close(d->helper_out_fd);
    d->helper_out_fd = -1;
  }
  if (d->helper_pid > 0) {
    kill(d->helper_pid, SIGTERM);
    bool reaped = false;
    for (int i = 0; i < 50; i++) { /* ~500 ms bounded wait */
      pid_t w = waitpid(d->helper_pid, NULL, WNOHANG);
      if (w == d->helper_pid || (w < 0 && errno != EINTR)) { reaped = true; break; }
      usleep(10000);
    }
    if (!reaped) {
      kill(d->helper_pid, SIGKILL);
      while (waitpid(d->helper_pid, NULL, 0) < 0 && errno == EINTR) {}
    }
    d->helper_pid = 0;
  }
  d->helper_line_len = 0;
}

static bool start_polkit_helper(WaykeyDaemon *d, const char *username, const char *cookie) {
  stop_polkit_helper(d);
  const char *helper = find_polkit_helper_bin();
  if (!helper || !username || !username[0] || !cookie || !cookie[0]) {
    fprintf(stderr, "[waykeyd:error] polkit-agent-helper-1 not found or invalid args\n");
    return false;
  }

  int to_child[2] = {-1, -1};
  int from_child[2] = {-1, -1};
  if (pipe2(to_child, O_CLOEXEC) != 0) return false;
  if (pipe2(from_child, O_CLOEXEC) != 0) {
    close(to_child[0]);
    close(to_child[1]);
    return false;
  }

  pid_t pid = fork();
  if (pid < 0) {
    close(to_child[0]); close(to_child[1]);
    close(from_child[0]); close(from_child[1]);
    return false;
  }
  if (pid == 0) {
    dup2(to_child[0], STDIN_FILENO);
    dup2(from_child[1], STDOUT_FILENO);
    dup2(from_child[1], STDERR_FILENO);
    if (to_child[0] > STDERR_FILENO) close(to_child[0]);
    if (to_child[1] > STDERR_FILENO) close(to_child[1]);
    if (from_child[0] > STDERR_FILENO) close(from_child[0]);
    if (from_child[1] > STDERR_FILENO) close(from_child[1]);
    for (int fd = STDERR_FILENO + 1; fd < 1024; fd++) close(fd);
    execl(helper, helper, username, (char *)NULL);
    _exit(127);
  }

  close(to_child[0]);
  close(from_child[1]);
  (void)fcntl(to_child[1], F_SETFD, FD_CLOEXEC);
  (void)fcntl(from_child[0], F_SETFD, FD_CLOEXEC);
  (void)fcntl(from_child[0], F_SETFL, O_NONBLOCK);

  d->helper_pid = pid;
  d->helper_in_fd = to_child[1];
  d->helper_out_fd = from_child[0];
  d->helper_line_len = 0;

  /* Send cookie + newline as first line per polkit-agent-helper-1 protocol */
  char line[300];
  int n = snprintf(line, sizeof(line), "%s\n", cookie);
  if (n <= 0 || !waykey_write_all_fd(d->helper_in_fd, line, (size_t)n, 2000)) {
    stop_polkit_helper(d);
    return false;
  }
  return true;
}

/* ------------------------------------------------------------------ *
 * Unified Prompt Queue & Active Overlay Lifecycle
 * ------------------------------------------------------------------ */

static void emit_keyring_prompt_completed(WaykeyDaemon *d, const char *prompt_path,
                                          bool dismissed, bool unlocked_ok,
                                          bool is_create, char **req_paths, size_t n_req_paths) {
  if (!d->ses_bus || !prompt_path || !prompt_path[0]) return;
  sd_bus_message *sig = NULL;
  if (sd_bus_message_new_signal(d->ses_bus, &sig, prompt_path,
                                "org.freedesktop.Secret.Prompt", "Completed") < 0) {
    return;
  }
  sd_bus_message_append(sig, "b", dismissed ? 1 : 0);
  if (is_create) {
    sd_bus_message_open_container(sig, 'v', "o");
    sd_bus_message_append(sig, "o", (!dismissed && unlocked_ok) ? WAYKEY_LOGIN_COL_PATH : "/");
    sd_bus_message_close_container(sig);
  } else {
    sd_bus_message_open_container(sig, 'v', "ao");
    sd_bus_message_open_container(sig, 'a', "o");
    if (!dismissed && unlocked_ok) {
      if (req_paths && n_req_paths > 0) {
        for (size_t i = 0; i < n_req_paths; i++) {
          if (req_paths[i] && req_paths[i][0]) {
            sd_bus_message_append(sig, "o", req_paths[i]);
          }
        }
      } else {
        sd_bus_message_append(sig, "o", WAYKEY_LOGIN_COL_PATH);
      }
    }
    sd_bus_message_close_container(sig);
    sd_bus_message_close_container(sig);
  }
  (void)sd_bus_send(d->ses_bus, sig, NULL);
  sd_bus_message_unref(sig);
}

static void finish_active_prompt(WaykeyDaemon *d, bool success, bool cancelled) {
  if (!d->has_active) return;

  stop_polkit_helper(d);
  if (d->ui) {
    waykey_ui_close(d->ui);
    d->ui = NULL;
  }

  if (d->active.kind == PROMPT_KIND_POLKIT) {
    if (d->active.polkit_msg) {
      if (success) {
        (void)sd_bus_reply_method_return(d->active.polkit_msg, "");
      } else if (cancelled) {
        (void)sd_bus_reply_method_errorf(d->active.polkit_msg,
                                         "org.freedesktop.PolicyKit1.Error.Cancelled",
                                         "Authentication cancelled by user");
      } else {
        (void)sd_bus_reply_method_errorf(d->active.polkit_msg,
                                         "org.freedesktop.PolicyKit1.Error.Failed",
                                         "Authentication failed");
      }
    }
  } else if (d->active.kind == PROMPT_KIND_SEARCH_UNLOCK) {
    if (d->active.search_msg) {
      (void)send_search_reply(d, d->active.search_msg, d->active.search_is_service,
                              d->active.search_attrs, d->active.search_n_attrs);
    }
  } else {
    emit_keyring_prompt_completed(d, d->active.prompt_path, cancelled || !success, success,
                                  d->active.is_create, d->active.req_paths, d->active.n_req_paths);
  }

  free_prompt_owned(&d->active);
  memset(&d->active, 0, sizeof(d->active));
  d->has_active = false;
  d->retry_count = 0;
}

static void activate_next_prompt(WaykeyDaemon *d);

static void resolve_queued_keyring_prompts(WaykeyDaemon *d) {
  if (!d || !d->login_vault || !d->login_vault->unlocked) return;
  if (d->has_active && d->active.kind != PROMPT_KIND_POLKIT) {
    finish_active_prompt(d, true, false);
  }
  int i = 0;
  while (i < d->queue_count) {
    if (d->queue[i].kind != PROMPT_KIND_POLKIT) {
      QueuedPrompt qp = d->queue[i];
      if (i + 1 < d->queue_count) {
        memmove(&d->queue[i], &d->queue[i + 1], (size_t)(d->queue_count - i - 1) * sizeof(QueuedPrompt));
      }
      d->queue_count--;
      if (qp.kind == PROMPT_KIND_SEARCH_UNLOCK && qp.search_msg) {
        (void)send_search_reply(d, qp.search_msg, qp.search_is_service,
                                qp.search_attrs, qp.search_n_attrs);
      } else {
        emit_keyring_prompt_completed(d, qp.prompt_path, false, true,
                                      qp.is_create, qp.req_paths, qp.n_req_paths);
      }
      free_prompt_owned(&qp);
    } else {
      i++;
    }
  }
  if (!d->has_active && d->queue_count > 0) {
    activate_next_prompt(d);
  }
}

static void activate_next_prompt(WaykeyDaemon *d) {
  if (d->has_active || d->queue_count <= 0) return;

  d->active = d->queue[0];
  if (d->queue_count > 1) {
    memmove(&d->queue[0], &d->queue[1], (size_t)(d->queue_count - 1) * sizeof(QueuedPrompt));
  }
  d->queue_count--;
  d->has_active = true;
  d->retry_count = 0;

  WaykeyUiSpec spec;
  memset(&spec, 0, sizeof(spec));
  if (d->active.kind == PROMPT_KIND_POLKIT) {
    spec.mode = WAYKEY_UI_MODE_POLKIT;
    spec.risk = d->active.risk;
    snprintf(spec.title, sizeof(spec.title), "Authentication Required");
    snprintf(spec.message, sizeof(spec.message), "%s",
             d->active.message[0] ? d->active.message : d->active.action_id);
    snprintf(spec.action_id, sizeof(spec.action_id), "%s", d->active.action_id);
    snprintf(spec.caller_info, sizeof(spec.caller_info), "%s", d->active.caller_info);
    snprintf(spec.prompt_label, sizeof(spec.prompt_label), "Password:");
    spec.waiting_input = false; /* Wait for PAM_PROMPT from polkit-agent-helper-1 */
    spec.identity_count = d->active.identity_count;
    spec.selected_identity = d->active.selected_identity;
    for (int i = 0; i < d->active.identity_count && i < WAYKEY_UI_MAX_IDENTITIES; i++) {
      snprintf(spec.identities[i], sizeof(spec.identities[i]), "%s", d->active.identities[i]);
    }

    d->ui = waykey_ui_open(&spec);
    if (!d->ui) {
      fprintf(stderr, "[waykeyd:error] Failed to open Wayland layer-shell overlay for Polkit\n");
      finish_active_prompt(d, false, true);
      return;
    }

    const char *uname = (d->active.identity_count > 0)
                            ? d->active.identities[d->active.selected_identity]
                            : "root";
    if (!start_polkit_helper(d, uname, d->active.cookie)) {
      finish_active_prompt(d, false, false);
      return;
    }
  } else {
    spec.mode = WAYKEY_UI_MODE_KEYRING;
    spec.risk = WAYKEY_RISK_NORMAL;
    snprintf(spec.title, sizeof(spec.title), "Unlock ModernWM Keyring");
    snprintf(spec.message, sizeof(spec.message),
             "Enter your passphrase to unlock the '%s' vault.",
             d->login_vault ? d->login_vault->label : "Login");
    snprintf(spec.caller_info, sizeof(spec.caller_info), "%s", d->active.requester_info);
    snprintf(spec.prompt_label, sizeof(spec.prompt_label), "Keyring Passphrase:");
    spec.echo_input = false;
    spec.waiting_input = true;

    d->ui = waykey_ui_open(&spec);
    if (!d->ui) {
      fprintf(stderr, "[waykeyd:error] Failed to open Wayland overlay for Keyring unlock\n");
      finish_active_prompt(d, false, true);
      return;
    }
  }
}

static void handle_helper_line(WaykeyDaemon *d, const char *line) {
  if (!d->has_active || d->active.kind != PROMPT_KIND_POLKIT) return;

  if (strncmp(line, "PAM_PROMPT_ECHO_OFF ", 20) == 0) {
    waykey_ui_set_prompt(d->ui, line + 20, false, true);
  } else if (strcmp(line, "PAM_PROMPT_ECHO_OFF") == 0) {
    waykey_ui_set_prompt(d->ui, "Password:", false, true);
  } else if (strncmp(line, "PAM_PROMPT_ECHO_ON ", 19) == 0) {
    waykey_ui_set_prompt(d->ui, line + 19, true, true);
  } else if (strncmp(line, "PAM_TEXT_INFO ", 14) == 0) {
    waykey_ui_set_info(d->ui, line + 14);
  } else if (strncmp(line, "PAM_ERROR_MSG ", 14) == 0) {
    waykey_ui_set_error(d->ui, line + 14);
  } else if (strcmp(line, "SUCCESS") == 0) {
    finish_active_prompt(d, true, false);
    activate_next_prompt(d);
  } else if (strcmp(line, "FAILURE") == 0) {
    d->retry_count++;
    if (d->retry_count >= WAYKEY_MAX_RETRIES) {
      finish_active_prompt(d, false, false);
      activate_next_prompt(d);
    } else {
      waykey_ui_set_error(d->ui, "Authentication failed — please try again.");
      const char *uname = (d->active.identity_count > 0)
                              ? d->active.identities[d->active.selected_identity]
                              : "root";
      if (!start_polkit_helper(d, uname, d->active.cookie)) {
        finish_active_prompt(d, false, false);
        activate_next_prompt(d);
      }
    }
  }
}

static void drain_polkit_helper(WaykeyDaemon *d) {
  if (d->helper_out_fd < 0) return;
  char chunk[512];
  for (;;) {
    pid_t orig_pid = d->helper_pid;
    ssize_t n = read(d->helper_out_fd, chunk, sizeof(chunk));
    if (n > 0) {
      for (ssize_t i = 0; i < n; i++) {
        char c = chunk[i];
        if (c == '\n') {
          d->helper_line_buf[d->helper_line_len] = '\0';
          if (d->helper_line_len > 0 && d->helper_line_buf[d->helper_line_len - 1] == '\r') {
            d->helper_line_buf[--d->helper_line_len] = '\0';
          }
          handle_helper_line(d, d->helper_line_buf);
          d->helper_line_len = 0;
          if (!d->has_active || d->helper_out_fd < 0 || d->helper_pid != orig_pid) return;
        } else if (d->helper_line_len + 1 < sizeof(d->helper_line_buf)) {
          d->helper_line_buf[d->helper_line_len++] = c;
        }
      }
    } else if (n == 0) {
      stop_polkit_helper(d);
      if (d->has_active && d->active.kind == PROMPT_KIND_POLKIT) {
        finish_active_prompt(d, false, false);
        activate_next_prompt(d);
      }
      return;
    } else {
      if (errno == EAGAIN || errno == EWOULDBLOCK) break;
      if (errno == EINTR) continue;
      stop_polkit_helper(d);
      return;
    }
  }
}

static void process_ui_events(WaykeyDaemon *d) {
  if (!d->has_active || !d->ui) return;

  char secret[WAYKEY_MAX_PASS_LEN + 1];
  waykey_lock_mem(secret, sizeof(secret));
  memset(secret, 0, sizeof(secret));
  int sel_id = 0;

  WaykeyUiEventType ev = waykey_ui_take_event(d->ui, secret, sizeof(secret), &sel_id);
  if (ev == WAYKEY_UI_EVENT_CANCEL) {
    finish_active_prompt(d, false, true);
    activate_next_prompt(d);
  } else if (ev == WAYKEY_UI_EVENT_IDENTITY_CHANGED && d->active.kind == PROMPT_KIND_POLKIT) {
    if (sel_id >= 0 && sel_id < d->active.identity_count) {
      d->active.selected_identity = sel_id;
      waykey_ui_set_info(d->ui, "");
      waykey_ui_set_error(d->ui, "");
      waykey_ui_set_prompt(d->ui, "Password:", false, false);
      (void)start_polkit_helper(d, d->active.identities[sel_id], d->active.cookie);
    }
  } else if (ev == WAYKEY_UI_EVENT_SUBMIT) {
    if (d->active.kind == PROMPT_KIND_POLKIT) {
      if (d->helper_in_fd >= 0) {
        size_t slen = strlen(secret);
        bool ok = waykey_write_all_fd(d->helper_in_fd, secret, slen, 2000) &&
                  waykey_write_all_fd(d->helper_in_fd, "\n", 1, 2000);
        if (!ok) {
          finish_active_prompt(d, false, false);
          activate_next_prompt(d);
        }
      }
    } else {
      /* Keyring unlock in-process */
      size_t slen = strlen(secret);
      if (d->login_vault &&
          waykey_vault_unlock(d->login_vault, secret, slen, !d->login_vault->exists_on_disk)) {
        emit_collection_signals(d, true, true, false, NULL, NULL, NULL);
        finish_active_prompt(d, true, false);
        resolve_queued_keyring_prompts(d);
        activate_next_prompt(d);
      } else {
        d->retry_count++;
        if (d->retry_count >= WAYKEY_MAX_RETRIES) {
          finish_active_prompt(d, false, true);
          activate_next_prompt(d);
        } else {
          waykey_ui_set_error(d->ui, "Incorrect keyring passphrase — try again.");
        }
      }
    }
  }

  waykey_secure_zero(secret, sizeof(secret));
  waykey_unlock_mem(secret, sizeof(secret));
}

/* ------------------------------------------------------------------ *
 * System Bus: Polkit Authentication Agent Handlers
 * ------------------------------------------------------------------ */

static int polkit_begin_authentication(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;

  /* Only polkitd may queue authentication prompts; drop forged senders. */
  if (!bus_sender_is_polkitd(m)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "BeginAuthentication sender is not polkitd");
  }

  const char *action_id = NULL;
  const char *message = NULL;
  const char *icon_name = NULL;
  const char *cookie = NULL;

  int r = sd_bus_message_read(m, "sss", &action_id, &message, &icon_name);
  if (r < 0) return sd_bus_error_set_errno(ret_error, -r);

  /* Unpack a{ss} details */
  char details_summary[256] = "";
  char detail_exec[256] = "";
  size_t details_pos = 0;
  pid_t caller_pid = 0;
  r = sd_bus_message_enter_container(m, 'a', "{ss}");
  if (r < 0) return sd_bus_error_set_errno(ret_error, -r);
  while ((r = sd_bus_message_enter_container(m, 'e', "ss")) > 0) {
    const char *dk = NULL, *dv = NULL;
    if (sd_bus_message_read(m, "ss", &dk, &dv) >= 0 && dk && dv) {
      if (strcmp(dk, "polkit.subject-pid") == 0) {
        uint64_t pv = 0;
        caller_pid = (parse_u64_strict(dv, &pv) && pv > 0 && pv <= INT32_MAX) ? (pid_t)pv : 0;
      } else if ((strcmp(dk, "polkit.exec.path") == 0 || strcmp(dk, "command_line") == 0 ||
                  strcmp(dk, "program") == 0) && !detail_exec[0]) {
        snprintf(detail_exec, sizeof(detail_exec), "%s", dv);
      }
      if (details_pos + 1 < sizeof(details_summary)) {
        int wn = snprintf(details_summary + details_pos,
                          sizeof(details_summary) - details_pos,
                          "%s%s=%s", details_pos > 0 ? " | " : "", dk, dv);
        if (wn > 0) {
          size_t rem = sizeof(details_summary) - 1 - details_pos;
          details_pos += ((size_t)wn < rem) ? (size_t)wn : rem;
        }
      }
    }
    sd_bus_message_exit_container(m);
  }
  sd_bus_message_exit_container(m);

  r = sd_bus_message_read(m, "s", &cookie);
  if (r < 0 || !cookie || !cookie[0]) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.PolicyKit1.Error.Failed",
                                  "Missing Polkit cookie");
  }

  /* Unpack a(sa{sv}) identities */
  QueuedPrompt qp;
  memset(&qp, 0, sizeof(qp));
  qp.kind = PROMPT_KIND_POLKIT;
  snprintf(qp.cookie, sizeof(qp.cookie), "%s", cookie);
  snprintf(qp.action_id, sizeof(qp.action_id), "%s", action_id ? action_id : "");
  snprintf(qp.message, sizeof(qp.message), "%s", message ? message : "");

  r = sd_bus_message_enter_container(m, 'a', "(sa{sv})");
  if (r < 0) return sd_bus_error_set_errno(ret_error, -r);
  while ((r = sd_bus_message_enter_container(m, 'r', "sa{sv}")) > 0) {
    const char *kind = NULL;
    if (sd_bus_message_read(m, "s", &kind) >= 0 &&
        sd_bus_message_enter_container(m, 'a', "{sv}") >= 0) {
      while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
        const char *ik = NULL;
        if (sd_bus_message_read(m, "s", &ik) >= 0 && ik &&
            kind && strcmp(kind, "unix-user") == 0 && strcmp(ik, "uid") == 0) {
          uint32_t uid = 0;
          if (sd_bus_message_read(m, "v", "u", &uid) >= 0 &&
              qp.identity_count < WAYKEY_UI_MAX_IDENTITIES) {
            struct passwd *pw = getpwuid((uid_t)uid);
            if (pw && pw->pw_name && pw->pw_name[0]) {
              snprintf(qp.identities[qp.identity_count++], 64, "%s", pw->pw_name);
            }
          }
        } else if (ik && kind && strcmp(kind, "unix-group") == 0 && strcmp(ik, "gid") == 0) {
          /* A group identity is satisfied by authenticating as a member: use ourselves. */
          uint32_t gid = 0;
          if (sd_bus_message_read(m, "v", "u", &gid) >= 0 &&
              qp.identity_count < WAYKEY_UI_MAX_IDENTITIES && identity_in_group((gid_t)gid)) {
            struct passwd *spw = getpwuid(getuid());
            const char *sname = (spw && spw->pw_name && spw->pw_name[0]) ? spw->pw_name : NULL;
            bool dup = false;
            for (int i = 0; sname && i < qp.identity_count; i++)
              if (strcmp(qp.identities[i], sname) == 0) dup = true;
            if (sname && !dup) snprintf(qp.identities[qp.identity_count++], 64, "%s", sname);
          }
        } else {
          (void)sd_bus_message_skip(m, "v");
        }
        sd_bus_message_exit_container(m);
      }
      sd_bus_message_exit_container(m);
    }
    sd_bus_message_exit_container(m);
  }
  sd_bus_message_exit_container(m);

  if (qp.identity_count == 0) {
    struct passwd *pw = getpwuid(getuid());
    snprintf(qp.identities[qp.identity_count++], 64, "%s", (pw && pw->pw_name) ? pw->pw_name : "root");
  }

  /* Prefer current session user as default identity if present */
  struct passwd *self_pw = getpwuid(getuid());
  if (self_pw && self_pw->pw_name) {
    for (int i = 0; i < qp.identity_count; i++) {
      if (strcmp(qp.identities[i], self_pw->pw_name) == 0) {
        qp.selected_identity = i;
        break;
      }
    }
  }

  char caller_exe[256] = "";
  if (caller_pid > 0) {
    (void)waykey_get_pid_exe(caller_pid, caller_exe, sizeof(caller_exe));
  }
  /* Missing/unreadable subject PID fails closed as sandboxed. */
  bool sandboxed = (caller_pid > 0) ? waykey_is_pid_sandboxed(caller_pid) : true;

  WaykeyPolicyQuery pq = {
      .action_id = qp.action_id,
      .session_type = getenv("XDG_SESSION_TYPE"),
      .username = qp.identities[qp.selected_identity],
      .seat = getenv("XDG_SEAT"),
      .desktop = getenv("XDG_CURRENT_DESKTOP"),
      .caller_exe = caller_exe,
      .caller_sandboxed = sandboxed,
  };
  WaykeyPolicyVerdict verdict = waykey_policy_evaluate(d->policy, &pq);
  qp.risk = verdict.risk;

  if (verdict.audit) {
    fprintf(stderr, "[waykeyd:audit] action=%s risk=%s decision=%s user=%s pid=%ld exe=%s reason=%s\n",
            qp.action_id, waykey_risk_label(verdict.risk),
            verdict.decision == WAYKEY_POLICY_DENY ? "DENY" : "PROMPT",
            pq.username, (long)caller_pid, caller_exe[0] ? caller_exe : "unknown",
            verdict.reason);
  }

  if (verdict.decision == WAYKEY_POLICY_DENY) {
    return sd_bus_error_setf(ret_error, "org.freedesktop.PolicyKit1.Error.Cancelled",
                             "Blocked by waykey policy: %s",
                             verdict.reason[0] ? verdict.reason : "denied");
  }

  if (caller_pid > 0) {
    snprintf(qp.caller_info, sizeof(qp.caller_info), "Action: %s\nCaller: %s (PID %ld)\n%s",
             qp.action_id, caller_exe[0] ? caller_exe : (detail_exec[0] ? detail_exec : "unknown"),
             (long)caller_pid, details_summary);
  } else if (detail_exec[0]) {
    snprintf(qp.caller_info, sizeof(qp.caller_info), "Action: %s\nCommand: %s\n%s",
             qp.action_id, detail_exec, details_summary);
  } else {
    snprintf(qp.caller_info, sizeof(qp.caller_info), "Action: %s\n%s",
             qp.action_id, details_summary);
  }

  if (d->queue_count >= WAYKEY_MAX_QUEUE) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.PolicyKit1.Error.Failed",
                                  "waykey prompt queue full");
  }

  qp.polkit_msg = sd_bus_message_ref(m);
  d->queue[d->queue_count++] = qp;
  activate_next_prompt(d);
  return 1; /* Async reply sent when authentication finishes or cancels */
}

static int polkit_cancel_authentication(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;

  /* Only polkitd may cancel prompts (in addition to knowing the cookie). */
  if (!bus_sender_is_polkitd(m)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "CancelAuthentication sender is not polkitd");
  }

  const char *cookie = NULL;
  int r = sd_bus_message_read(m, "s", &cookie);
  if (r < 0) return sd_bus_error_set_errno(ret_error, -r);

  if (d->has_active && d->active.kind == PROMPT_KIND_POLKIT &&
      cookie && strcmp(d->active.cookie, cookie) == 0) {
    finish_active_prompt(d, false, true);
    activate_next_prompt(d);
  } else if (cookie) {
    for (int i = 0; i < d->queue_count; i++) {
      if (d->queue[i].kind == PROMPT_KIND_POLKIT && strcmp(d->queue[i].cookie, cookie) == 0) {
        if (d->queue[i].polkit_msg) {
          (void)sd_bus_reply_method_errorf(d->queue[i].polkit_msg,
                                           "org.freedesktop.PolicyKit1.Error.Cancelled",
                                           "Cancelled by polkitd");
          sd_bus_message_unref(d->queue[i].polkit_msg);
        }
        if (i + 1 < d->queue_count) {
          memmove(&d->queue[i], &d->queue[i + 1], (size_t)(d->queue_count - i - 1) * sizeof(QueuedPrompt));
        }
        d->queue_count--;
        break;
      }
    }
  }
  return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable polkit_agent_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("BeginAuthentication", "sssa{ss}sa(sa{sv})", "", polkit_begin_authentication,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CancelAuthentication", "s", "", polkit_cancel_authentication,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

static uint64_t get_self_start_time(void) {
  FILE *f = fopen("/proc/self/stat", "r");
  if (!f) return 0;
  char buf[1024];
  size_t n = fread(buf, 1, sizeof(buf) - 1, f);
  fclose(f);
  buf[n] = '\0';
  char *rp = strrchr(buf, ')');
  if (!rp) return 0;
  const char *p = rp + 1;
  /* Field 3 is right after ')', so field 22 (starttime) is the 20th token after ')' */
  for (int field = 3; field <= 22; field++) {
    while (*p && isspace((unsigned char)*p)) p++;
    if (!*p) return 0;
    if (field == 22) {
      errno = 0;
      char *e22 = NULL;
      unsigned long long st22 = strtoull(p, &e22, 10);
      return (errno == 0 && e22 != p) ? (uint64_t)st22 : 0;
    }
    while (*p && !isspace((unsigned char)*p)) p++;
  }
  return 0;
}

static bool register_polkit_agent(WaykeyDaemon *d) {
  if (!d->sys_bus) return false;

  const char *sid = getenv("XDG_SESSION_ID");
  char *sd_sid = NULL;
  if ((!sid || !sid[0]) && sd_pid_get_session(getpid(), &sd_sid) >= 0 && sd_sid) {
    sid = sd_sid;
  }
  if (sid && sid[0]) {
    snprintf(d->session_id, sizeof(d->session_id), "%s", sid);
  }
  free(sd_sid);

  const char *locale = getenv("LC_MESSAGES");
  if (!locale || !locale[0]) locale = getenv("LANG");
  if (!locale || !locale[0]) locale = "C";

  sd_bus_message *call = NULL;
  int r = sd_bus_message_new_method_call(d->sys_bus, &call,
                                         "org.freedesktop.PolicyKit1",
                                         "/org/freedesktop/PolicyKit1/Authority",
                                         "org.freedesktop.PolicyKit1.Authority",
                                         "RegisterAuthenticationAgent");
  if (r < 0) return false;

  sd_bus_message_open_container(call, 'r', "sa{sv}");
  if (d->session_id[0]) {
    sd_bus_message_append(call, "s", "unix-session");
    sd_bus_message_open_container(call, 'a', "{sv}");
    sd_bus_message_open_container(call, 'e', "sv");
    sd_bus_message_append(call, "s", "session-id");
    sd_bus_message_open_container(call, 'v', "s");
    sd_bus_message_append(call, "s", d->session_id);
    sd_bus_message_close_container(call);
    sd_bus_message_close_container(call);
    sd_bus_message_close_container(call);
  } else {
    uint64_t stime = get_self_start_time();
    sd_bus_message_append(call, "s", "unix-process");
    sd_bus_message_open_container(call, 'a', "{sv}");
    sd_bus_message_open_container(call, 'e', "sv");
    sd_bus_message_append(call, "s", "pid");
    sd_bus_message_open_container(call, 'v', "u");
    sd_bus_message_append(call, "u", (uint32_t)getpid());
    sd_bus_message_close_container(call);
    sd_bus_message_close_container(call);
    sd_bus_message_open_container(call, 'e', "sv");
    sd_bus_message_append(call, "s", "start-time");
    sd_bus_message_open_container(call, 'v', "t");
    sd_bus_message_append(call, "t", stime);
    sd_bus_message_close_container(call);
    sd_bus_message_close_container(call);
    sd_bus_message_close_container(call);
  }
  sd_bus_message_close_container(call);
  sd_bus_message_append(call, "ss", locale, WAYKEY_POLKIT_PATH);

  sd_bus_error err = SD_BUS_ERROR_NULL;
  sd_bus_message *reply = NULL;
  r = sd_bus_call(d->sys_bus, call, 5000000ULL, &err, &reply);
  sd_bus_message_unref(call);
  sd_bus_message_unref(reply);

  if (r < 0) {
    fprintf(stderr, "[waykeyd:warn] Polkit RegisterAuthenticationAgent failed (%s): %s\n",
            err.name ? err.name : "err", err.message ? err.message : strerror(-r));
    sd_bus_error_free(&err);
    return false;
  }
  sd_bus_error_free(&err);
  d->polkit_registered = true;
  fprintf(stderr, "[waykeyd] Registered Polkit agent at %s (session=%s)\n",
          WAYKEY_POLKIT_PATH, d->session_id[0] ? d->session_id : "unix-process");
  return true;
}

static void unregister_polkit_agent(WaykeyDaemon *d) {
  if (!d->sys_bus || !d->polkit_registered) return;
  sd_bus_message *call = NULL;
  if (sd_bus_message_new_method_call(d->sys_bus, &call,
                                     "org.freedesktop.PolicyKit1",
                                     "/org/freedesktop/PolicyKit1/Authority",
                                     "org.freedesktop.PolicyKit1.Authority",
                                     "UnregisterAuthenticationAgent") >= 0) {
    sd_bus_message_open_container(call, 'r', "sa{sv}");
    if (d->session_id[0]) {
      sd_bus_message_append(call, "s", "unix-session");
      sd_bus_message_open_container(call, 'a', "{sv}");
      sd_bus_message_open_container(call, 'e', "sv");
      sd_bus_message_append(call, "s", "session-id");
      sd_bus_message_open_container(call, 'v', "s");
      sd_bus_message_append(call, "s", d->session_id);
      sd_bus_message_close_container(call);
      sd_bus_message_close_container(call);
      sd_bus_message_close_container(call);
    } else {
      uint64_t stime = get_self_start_time();
      sd_bus_message_append(call, "s", "unix-process");
      sd_bus_message_open_container(call, 'a', "{sv}");
      sd_bus_message_open_container(call, 'e', "sv");
      sd_bus_message_append(call, "s", "pid");
      sd_bus_message_open_container(call, 'v', "u");
      sd_bus_message_append(call, "u", (uint32_t)getpid());
      sd_bus_message_close_container(call);
      sd_bus_message_close_container(call);
      sd_bus_message_open_container(call, 'e', "sv");
      sd_bus_message_append(call, "s", "start-time");
      sd_bus_message_open_container(call, 'v', "t");
      sd_bus_message_append(call, "t", stime);
      sd_bus_message_close_container(call);
      sd_bus_message_close_container(call);
      sd_bus_message_close_container(call);
    }
    sd_bus_message_close_container(call);
    sd_bus_message_append(call, "s", WAYKEY_POLKIT_PATH);
    (void)sd_bus_call(d->sys_bus, call, 2000000ULL, NULL, NULL);
    sd_bus_message_unref(call);
  }
  d->polkit_registered = false;
}

/* ------------------------------------------------------------------ *
 * Session Bus: Freedesktop Secret Service (org.freedesktop.secrets)
 * ------------------------------------------------------------------ */

static SecretSession *find_session_for_sender(WaykeyDaemon *d, const char *path, const char *sender) {
  if (!path || !sender || !sender[0]) return NULL;
  for (int i = 0; i < WAYKEY_MAX_SESSIONS; i++) {
    if (d->sessions[i].active &&
        strcmp(d->sessions[i].path, path) == 0 &&
        strcmp(d->sessions[i].owner, sender) == 0) {
      return &d->sessions[i];
    }
  }
  return NULL;
}

static bool prepare_secret_payload(const SecretSession *ses, const WaykeyItem *it,
                                   uint8_t iv_out[WAYKEY_AES128_IV_LEN], size_t *iv_len_out,
                                   uint8_t **enc_out, size_t *enc_len_out) {
  memset(iv_out, 0, WAYKEY_AES128_IV_LEN);
  *iv_len_out = 0;
  *enc_out = NULL;
  *enc_len_out = 0;
  const uint8_t *val_ptr = it->secret ? it->secret : (const uint8_t *)"";
  size_t val_len = it->secret_len;
  if (ses && !ses->encrypted) return false; /* F9: never emit plaintext for a session */
  if (ses && ses->encrypted) {
    if (!waykey_aes128_cbc_encrypt(ses->aes_key, val_ptr, val_len, iv_out, enc_out, enc_len_out)) {
      return false;
    }
    *iv_len_out = WAYKEY_AES128_IV_LEN;
  }
  return true;
}

static void append_prepared_secret(sd_bus_message *reply, const SecretSession *ses,
                                   const WaykeyItem *it, const uint8_t *iv, size_t iv_len,
                                   const uint8_t *enc, size_t enc_len) {
  const uint8_t *val_ptr = enc ? enc : (it->secret ? it->secret : (const uint8_t *)"");
  size_t val_len = enc ? enc_len : it->secret_len;
  sd_bus_message_open_container(reply, 'r', "oayays");
  sd_bus_message_append(reply, "o", ses ? ses->path : "/");
  sd_bus_message_append_array(reply, 'y', iv_len > 0 ? iv : NULL, iv_len);
  sd_bus_message_append_array(reply, 'y', val_ptr, val_len);
  sd_bus_message_append(reply, "s", it->content_type ? it->content_type : "text/plain");
  sd_bus_message_close_container(reply);
}

static bool append_secret_struct(sd_bus_message *reply,
                                 const SecretSession *ses,
                                 const WaykeyItem *it) {
  uint8_t iv[WAYKEY_AES128_IV_LEN];
  size_t iv_len = 0;
  uint8_t *enc = NULL;
  size_t enc_len = 0;
  if (!prepare_secret_payload(ses, it, iv, &iv_len, &enc, &enc_len)) return false;
  append_prepared_secret(reply, ses, it, iv, iv_len, enc, enc_len);
  free(enc);
  return true;
}

static int read_secret_struct(sd_bus_message *m, WaykeyDaemon *d,
                              uint8_t **plain_out, size_t *plain_len_out,
                              char *ctype_out, size_t ctype_sz) {
  const char *ses_path = NULL;
  const void *param = NULL;
  size_t param_len = 0;
  const void *val = NULL;
  size_t val_len = 0;
  const char *ctype = NULL;

  if (sd_bus_message_enter_container(m, 'r', "oayays") < 0) return -EINVAL;
  bool ok = sd_bus_message_read(m, "o", &ses_path) >= 0 &&
            sd_bus_message_read_array(m, 'y', &param, &param_len) >= 0 &&
            sd_bus_message_read_array(m, 'y', &val, &val_len) >= 0 &&
            sd_bus_message_read(m, "s", &ctype) >= 0;
  sd_bus_message_exit_container(m);
  if (!ok || val_len > WAYKEY_MAX_SECRET_LEN + 32) return -EINVAL;

  const char *sender = sd_bus_message_get_sender(m);
  SecretSession *ses = find_session_for_sender(d, ses_path, sender);
  if (!ses) return -ENOENT; /* Caller maps to org.freedesktop.Secret.Error.NoSession */

  if (ctype_out && ctype_sz > 0) {
    snprintf(ctype_out, ctype_sz, "%s", (ctype && ctype[0]) ? ctype : "text/plain");
  }

  if (ses->encrypted) {
    if (param_len != WAYKEY_AES128_IV_LEN) return -EINVAL;
    if (!waykey_aes128_cbc_decrypt(ses->aes_key, (const uint8_t *)param,
                                   (const uint8_t *)val, val_len,
                                   plain_out, plain_len_out)) {
      return -EINVAL;
    }
    return 0;
  }

  /* Unreachable since F9: ss_open_session creates only DH sessions. Fail
   * closed rather than ever accepting a plaintext secret payload. */
  return -EINVAL;
}

static int ss_open_session(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot access host keyring");
  }

  const char *algo = NULL;
  int r = sd_bus_message_read(m, "s", &algo);
  if (r < 0 || !algo) return sd_bus_error_set_errno(ret_error, r < 0 ? -r : EINVAL);

  int slot = -1;
  for (int i = 0; i < WAYKEY_MAX_SESSIONS; i++) {
    if (!d->sessions[i].active) { slot = i; break; }
  }
  if (slot < 0) {
    slot = 0;
    for (int i = 1; i < WAYKEY_MAX_SESSIONS; i++) {
      if (d->sessions[i].id < d->sessions[slot].id) slot = i;
    }
  }

  SecretSession *ses = &d->sessions[slot];
  waykey_secure_zero(ses->aes_key, sizeof(ses->aes_key));
  memset(ses, 0, sizeof(*ses));
  ses->id = ++d->next_session_id;
  snprintf(ses->path, sizeof(ses->path), "/org/freedesktop/secrets/session/s%lu",
           (unsigned long)ses->id);
  const char *sender = sd_bus_message_get_sender(m);
  if (sender) snprintf(ses->owner, sizeof(ses->owner), "%s", sender);

  /*
   * F9: "plain" sessions are rejected. No in-tree client opens a plain
   * session against waykeyd (the only in-tree plain OpenSession is
   * waykey_cli's import-gnome path, which targets an external daemon after
   * asking waykeyd to release the bus name), and spec clients (libsecret)
   * negotiate dh-ietf1024-sha256-aes128-cbc-pkcs7. Secrets therefore never
   * cross the bus unencrypted.
   *
   * Residual (documented, not silently accepted as equivalence): the only
   * DH algorithm registered by the Secret Service API is dh-ietf1024, so
   * transport confidentiality still rests on 1024-bit DH (~80-bit-class
   * group, passive log-now-decrypt-later exposure) with unauthenticated
   * AES-128-CBC. Upgrading the group under the same algorithm name would
   * break every spec client (they compute the shared secret modulo the RFC
   * 2409 1024-bit prime) and no client negotiates any stronger name, so no
   * stronger option is offered; see waykey_dh_negotiate in waykey_vault.c.
   */
  if (strcmp(algo, "plain") == 0) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.NotSupported",
                                  "Plain Secret Service sessions are not supported; "
                                  "use dh-ietf1024-sha256-aes128-cbc-pkcs7");
  }

  if (strcmp(algo, "dh-ietf1024-sha256-aes128-cbc-pkcs7") == 0) {
    const void *cpub = NULL;
    size_t cpub_len = 0;
    if (sd_bus_message_enter_container(m, 'v', "ay") < 0 ||
        sd_bus_message_read_array(m, 'y', &cpub, &cpub_len) < 0) {
      return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.InvalidArgs",
                                    "Invalid DH client public key");
    }
    sd_bus_message_exit_container(m);

    uint8_t *spub = NULL;
    size_t spub_len = 0;
    if (!waykey_dh_negotiate((const uint8_t *)cpub, cpub_len, &spub, &spub_len, ses->aes_key)) {
      return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.NotSupported",
                                    "DH negotiation failed");
    }
    ses->active = true;
    ses->encrypted = true;

    sd_bus_message *reply = NULL;
    if (sd_bus_message_new_method_return(m, &reply) < 0 || !reply) return -ENOMEM;
    sd_bus_message_open_container(reply, 'v', "ay");
    sd_bus_message_append_array(reply, 'y', spub, spub_len);
    sd_bus_message_close_container(reply);
    sd_bus_message_append(reply, "o", ses->path);
    free(spub);
    r = sd_bus_send(d->ses_bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r >= 0 ? 1 : r;
  }

  return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.NotSupported",
                                "Unsupported Secret Service algorithm");
}

static int ss_read_alias(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot access host keyring");
  }
  const char *name = NULL;
  if (sd_bus_message_read(m, "s", &name) < 0) return -EINVAL;
  const char *out = (name && (strcmp(name, "default") == 0 || strcmp(name, "login") == 0))
                        ? WAYKEY_LOGIN_COL_PATH
                        : "/";
  return sd_bus_reply_method_return(m, "o", out);
}

static int ss_set_alias(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot access host keyring");
  }
  return sd_bus_reply_method_return(m, "");
}

static int ss_create_collection(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot access host keyring");
  }
  if (d->login_vault && d->login_vault->unlocked) {
    return sd_bus_reply_method_return(m, "oo", WAYKEY_LOGIN_COL_PATH, "/");
  }
  char ppath[96];
  if (!make_prompt_path(d, ppath, sizeof(ppath))) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.Failed",
                                  "Failed to allocate prompt");
  }
  (void)record_pending_prompt(d, ppath, sd_bus_message_get_sender(m), true, NULL, 0);
  return sd_bus_reply_method_return(m, "oo", "/", ppath);
}

static bool read_attr_dict(sd_bus_message *m, WaykeyAttr *attrs, size_t max_attrs, size_t *n_out) {
  *n_out = 0;
  if (sd_bus_message_enter_container(m, 'a', "{ss}") < 0) return false;
  while (sd_bus_message_enter_container(m, 'e', "ss") > 0) {
    const char *k = NULL, *v = NULL;
    if (sd_bus_message_read(m, "ss", &k, &v) >= 0 && k && v && *n_out < max_attrs) {
      char *kd = strdup(k);
      char *vd = strdup(v);
      if (kd && vd) {
        attrs[*n_out].key = kd;
        attrs[*n_out].value = vd;
        (*n_out)++;
      } else {
        free(kd);
        free(vd);
      }
    }
    sd_bus_message_exit_container(m);
  }
  sd_bus_message_exit_container(m);
  return true;
}

static void free_attr_list(WaykeyAttr *attrs, size_t n) {
  for (size_t i = 0; i < n; i++) {
    free(attrs[i].key);
    free(attrs[i].value);
  }
}

static bool is_valid_collection_or_item_path(const WaykeyDaemon *d, const char *p) {
  if (!p || !p[0]) return false;
  if (strcmp(p, WAYKEY_LOGIN_COL_PATH) == 0 || strcmp(p, WAYKEY_ALIAS_DEF_PATH) == 0) return true;
  size_t pref_len = strlen(WAYKEY_LOGIN_COL_PATH);
  if (strncmp(p, WAYKEY_LOGIN_COL_PATH, pref_len) == 0 && p[pref_len] == '/' && p[pref_len + 1]) {
    (void)d;
    return true;
  }
  return false;
}

static bool read_object_path_array(sd_bus_message *m, char ***out_paths, size_t *out_n) {
  *out_paths = NULL;
  *out_n = 0;
  if (sd_bus_message_enter_container(m, 'a', "o") < 0) return false;
  size_t cap = 0, n = 0;
  char **arr = NULL;
  const char *p = NULL;
  while (sd_bus_message_read(m, "o", &p) > 0) {
    if (!p) continue;
    if (n >= 4096) continue;
    if (n >= cap) {
      size_t ncap = cap ? cap * 2 : 8;
      char **na = (char **)realloc(arr, ncap * sizeof(char *));
      if (!na) {
        free_path_list(arr, n);
        sd_bus_message_exit_container(m);
        return false;
      }
      arr = na;
      cap = ncap;
    }
    arr[n] = strdup(p);
    if (!arr[n]) {
      free_path_list(arr, n);
      sd_bus_message_exit_container(m);
      return false;
    }
    n++;
  }
  sd_bus_message_exit_container(m);
  *out_paths = arr;
  *out_n = n;
  return true;
}

static int ss_search_items(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot access host keyring");
  }
  WaykeyAttr query[WAYKEY_VAULT_MAX_ATTRS];
  size_t n_query = 0;
  if (!read_attr_dict(m, query, WAYKEY_VAULT_MAX_ATTRS, &n_query)) {
    return -EINVAL;
  }

  /* Per the Freedesktop Secret Service spec, SearchItems must not block callers
   * indefinitely on an interactive unlock dialog (which stalls browsers/Electron on
   * startup). Return unlocked/locked results immediately; clients call Unlock(). */
  int r = send_search_reply(d, m, true, query, n_query);
  free_attr_list(query, n_query);
  return r;
}

static int ss_unlock(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  pid_t caller_pid = 0;
  if (bus_caller_is_sandboxed(m, &caller_pid)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot unlock host keyring");
  }

  char **req_paths = NULL;
  size_t n_req = 0;
  if (!read_object_path_array(m, &req_paths, &n_req)) return -EINVAL;

  /* Filter to valid paths belonging to our vault */
  size_t valid_n = 0;
  for (size_t i = 0; i < n_req; i++) {
    if (is_valid_collection_or_item_path(d, req_paths[i])) {
      req_paths[valid_n++] = req_paths[i];
    } else {
      free(req_paths[i]);
    }
  }
  n_req = valid_n;

  if ((d->login_vault && d->login_vault->unlocked) || n_req == 0) {
    sd_bus_message *reply = NULL;
    if (sd_bus_message_new_method_return(m, &reply) < 0 || !reply) return -ENOMEM;
    sd_bus_message_open_container(reply, 'a', "o");
    for (size_t i = 0; i < n_req; i++) {
      sd_bus_message_append(reply, "o", req_paths[i]);
    }
    sd_bus_message_close_container(reply);
    sd_bus_message_append(reply, "o", "/");
    free_path_list(req_paths, n_req);
    int r = sd_bus_send(d->ses_bus, reply, NULL);
    sd_bus_message_unref(reply);
    return r >= 0 ? 1 : r;
  }

  char ppath[96];
  if (!make_prompt_path(d, ppath, sizeof(ppath))) {
    free_path_list(req_paths, n_req);
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.Failed",
                                  "Failed to allocate prompt");
  }
  (void)record_pending_prompt(d, ppath, sd_bus_message_get_sender(m), false, req_paths, n_req);

  sd_bus_message *reply = NULL;
  if (sd_bus_message_new_method_return(m, &reply) < 0 || !reply) return -ENOMEM;
  sd_bus_message_open_container(reply, 'a', "o");
  sd_bus_message_close_container(reply);
  sd_bus_message_append(reply, "o", ppath);
  int r = sd_bus_send(d->ses_bus, reply, NULL);
  sd_bus_message_unref(reply);
  return r >= 0 ? 1 : r;
}

static int ss_lock(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot access host keyring");
  }
  char **req_paths = NULL;
  size_t n_req = 0;
  if (!read_object_path_array(m, &req_paths, &n_req)) return -EINVAL;

  bool matched = false;
  for (size_t i = 0; i < n_req; i++) {
    if (is_valid_collection_or_item_path(d, req_paths[i])) matched = true;
  }
  if (matched && d->login_vault && d->login_vault->unlocked) {
    waykey_vault_lock(d->login_vault);
    emit_collection_signals(d, true, true, false, NULL, NULL, NULL);
  }
  sd_bus_message *reply = NULL;
  if (sd_bus_message_new_method_return(m, &reply) < 0 || !reply) return -ENOMEM;
  sd_bus_message_open_container(reply, 'a', "o");
  for (size_t i = 0; i < n_req; i++) {
    if (is_valid_collection_or_item_path(d, req_paths[i])) {
      sd_bus_message_append(reply, "o", req_paths[i]);
    }
  }
  sd_bus_message_close_container(reply);
  sd_bus_message_append(reply, "o", "/");
  free_path_list(req_paths, n_req);
  int r = sd_bus_send(d->ses_bus, reply, NULL);
  sd_bus_message_unref(reply);
  return r >= 0 ? 1 : r;
}

static uint64_t parse_item_id_from_path(const char *path) {
  if (!path) return 0;
  const char *slash = strrchr(path, '/');
  if (!slash || !slash[1]) return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(slash + 1, &endp, 10);
  if (!endp || *endp != '\0') return 0;
  return (uint64_t)v;
}

static int ss_get_secrets(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot read host secrets");
  }
  if (!d->login_vault || !d->login_vault->unlocked) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.IsLocked",
                                  "Collection is locked");
  }

  char **paths = NULL;
  size_t n_paths = 0;
  if (!read_object_path_array(m, &paths, &n_paths)) return -EINVAL;

  const char *ses_path = NULL;
  if (sd_bus_message_read(m, "o", &ses_path) < 0) {
    free_path_list(paths, n_paths);
    return -EINVAL;
  }
  SecretSession *ses = find_session_for_sender(d, ses_path, sd_bus_message_get_sender(m));
  if (!ses) {
    free_path_list(paths, n_paths);
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.NoSession",
                                  "Invalid or unauthorized session");
  }

  sd_bus_message *reply = NULL;
  if (sd_bus_message_new_method_return(m, &reply) < 0 || !reply) return -ENOMEM;
  sd_bus_message_open_container(reply, 'a', "{o(oayays)}");
  for (size_t i = 0; i < n_paths; i++) {
    uint64_t id = parse_item_id_from_path(paths[i]);
    WaykeyItem *it = waykey_vault_find_by_id(d->login_vault, id);
    if (!it) continue;
    uint8_t iv[WAYKEY_AES128_IV_LEN];
    size_t iv_len = 0;
    uint8_t *enc = NULL;
    size_t enc_len = 0;
    if (!prepare_secret_payload(ses, it, iv, &iv_len, &enc, &enc_len)) continue;
    sd_bus_message_open_container(reply, 'e', "o(oayays)");
    sd_bus_message_append(reply, "o", paths[i]);
    append_prepared_secret(reply, ses, it, iv, iv_len, enc, enc_len);
    sd_bus_message_close_container(reply);
    free(enc);
  }
  sd_bus_message_close_container(reply);
  free_path_list(paths, n_paths);
  int r = sd_bus_send(d->ses_bus, reply, NULL);
  sd_bus_message_unref(reply);
  return r >= 0 ? 1 : r;
}

static int ss_prop_collections(sd_bus *bus, const char *path, const char *iface,
                               const char *prop, sd_bus_message *reply,
                               void *userdata, sd_bus_error *ret_error) {
  (void)path; (void)iface; (void)prop; (void)userdata;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  sd_bus_message_open_container(reply, 'a', "o");
  sd_bus_message_append(reply, "o", WAYKEY_LOGIN_COL_PATH);
  sd_bus_message_close_container(reply);
  return 1;
}

static const sd_bus_vtable secret_service_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("OpenSession", "sv", "vo", ss_open_session, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CreateCollection", "a{sv}s", "oo", ss_create_collection, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SearchItems", "a{ss}", "aoao", ss_search_items, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Unlock", "ao", "aoo", ss_unlock, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Lock", "ao", "aoo", ss_lock, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetSecrets", "aoo", "a{o(oayays)}", ss_get_secrets, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("ReadAlias", "s", "o", ss_read_alias, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetAlias", "so", "", ss_set_alias, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_PROPERTY("Collections", "ao", ss_prop_collections, 0, 0),
    SD_BUS_SIGNAL("CollectionCreated", "o", 0),
    SD_BUS_SIGNAL("CollectionDeleted", "o", 0),
    SD_BUS_SIGNAL("CollectionChanged", "o", 0),
    SD_BUS_VTABLE_END
};

/* --- Session object --- */
static int ss_session_close(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  SecretSession *ses = find_session_for_sender(d, sd_bus_message_get_path(m),
                                               sd_bus_message_get_sender(m));
  if (!ses) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.NoSession",
                                  "Session not found or not owned by caller");
  }
  waykey_secure_zero(ses->aes_key, sizeof(ses->aes_key));
  memset(ses, 0, sizeof(*ses));
  return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable secret_session_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Close", "", "", ss_session_close, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END
};

/* --- Collection object --- */
static int col_delete(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)userdata; (void)ret_error;
  return sd_bus_reply_method_return(m, "o", "/");
}

static int col_search_items(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot access host keyring");
  }
  WaykeyAttr query[WAYKEY_VAULT_MAX_ATTRS];
  size_t n_query = 0;
  if (!read_attr_dict(m, query, WAYKEY_VAULT_MAX_ATTRS, &n_query)) return -EINVAL;

  int r = send_search_reply(d, m, false, query, n_query);
  free_attr_list(query, n_query);
  return r;
}

static int col_create_item(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot modify host keyring");
  }
  if (!d->login_vault || !d->login_vault->unlocked) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.IsLocked",
                                  "Collection is locked");
  }

  char label[256] = "Secret";
  char type[128] = "org.freedesktop.Secret.Generic";
  WaykeyAttr attrs[WAYKEY_VAULT_MAX_ATTRS];
  size_t n_attrs = 0;

  if (sd_bus_message_enter_container(m, 'a', "{sv}") < 0) return -EINVAL;
  while (sd_bus_message_enter_container(m, 'e', "sv") > 0) {
    const char *pk = NULL;
    if (sd_bus_message_read(m, "s", &pk) >= 0 && pk) {
      if (strcmp(pk, "org.freedesktop.Secret.Item.Label") == 0) {
        const char *lv = NULL;
        if (sd_bus_message_read(m, "v", "s", &lv) >= 0 && lv) {
          snprintf(label, sizeof(label), "%s", lv);
        }
      } else if (strcmp(pk, "org.freedesktop.Secret.Item.Type") == 0) {
        const char *tv = NULL;
        if (sd_bus_message_read(m, "v", "s", &tv) >= 0 && tv) {
          snprintf(type, sizeof(type), "%s", tv);
        }
      } else if (strcmp(pk, "org.freedesktop.Secret.Item.Attributes") == 0) {
        if (sd_bus_message_enter_container(m, 'v', "a{ss}") >= 0) {
          free_attr_list(attrs, n_attrs);
          n_attrs = 0;
          (void)read_attr_dict(m, attrs, WAYKEY_VAULT_MAX_ATTRS, &n_attrs);
          sd_bus_message_exit_container(m);
        }
      } else {
        (void)sd_bus_message_skip(m, "v");
      }
    }
    sd_bus_message_exit_container(m);
  }
  sd_bus_message_exit_container(m);

  uint8_t *secret = NULL;
  size_t secret_len = 0;
  char ctype[128] = "text/plain";
  int sres = read_secret_struct(m, d, &secret, &secret_len, ctype, sizeof(ctype));
  if (sres < 0) {
    free_attr_list(attrs, n_attrs);
    if (sres == -ENOENT) {
      return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.NoSession",
                                    "Invalid or unauthorized session");
    }
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.InvalidArgs",
                                  "Failed to decode secret payload");
  }

  int replace_b = 0;
  (void)sd_bus_message_read(m, "b", &replace_b);

  uint64_t id = waykey_vault_put_item(d->login_vault, label, type, ctype,
                                      attrs, n_attrs, secret, secret_len, replace_b != 0);
  waykey_secure_zero(secret, secret_len);
  free(secret);
  free_attr_list(attrs, n_attrs);

  if (id == 0) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.Failed",
                                  "Failed to store item");
  }
  char item_path[128];
  snprintf(item_path, sizeof(item_path), "%s/%lu", WAYKEY_LOGIN_COL_PATH, (unsigned long)id);
  emit_collection_signals(d, false, true, false, item_path, NULL, NULL);
  return sd_bus_reply_method_return(m, "oo", item_path, "/");
}

static int col_prop_items(sd_bus *bus, const char *path, const char *iface, const char *prop,
                          sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)path; (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  sd_bus_message_open_container(reply, 'a', "o");
  if (d->login_vault && d->login_vault->unlocked) {
    for (size_t i = 0; i < d->login_vault->n_items; i++) {
      char p[128];
      snprintf(p, sizeof(p), "%s/%lu", WAYKEY_LOGIN_COL_PATH,
               (unsigned long)d->login_vault->items[i].id);
      sd_bus_message_append(reply, "o", p);
    }
  }
  sd_bus_message_close_container(reply);
  return 1;
}

static int col_prop_label(sd_bus *bus, const char *path, const char *iface, const char *prop,
                          sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)path; (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  return sd_bus_message_append(reply, "s", d->login_vault ? d->login_vault->label : "Login");
}

static int col_prop_set_label(sd_bus *bus, const char *path, const char *iface, const char *prop,
                              sd_bus_message *value, void *userdata, sd_bus_error *ret_error) {
  (void)bus; (void)path; (void)iface; (void)prop;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(value, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot modify host keyring");
  }
  if (!d->login_vault || !d->login_vault->unlocked) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.IsLocked", "Locked");
  }
  const char *lbl = NULL;
  if (sd_bus_message_read(value, "s", &lbl) < 0 || !lbl) return -EINVAL;
  if (!waykey_vault_set_label(d->login_vault, lbl)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.Failed", "Save failed");
  }
  emit_collection_signals(d, false, false, true, NULL, NULL, NULL);
  return 1;
}

static int col_prop_locked(sd_bus *bus, const char *path, const char *iface, const char *prop,
                           sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)path; (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  int locked = (!d->login_vault || !d->login_vault->unlocked) ? 1 : 0;
  return sd_bus_message_append(reply, "b", locked);
}

static int col_prop_created(sd_bus *bus, const char *path, const char *iface, const char *prop,
                            sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)path; (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  return sd_bus_message_append(reply, "t", d->login_vault ? d->login_vault->created : (uint64_t)0);
}

static int col_prop_modified(sd_bus *bus, const char *path, const char *iface, const char *prop,
                             sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)path; (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  return sd_bus_message_append(reply, "t", d->login_vault ? d->login_vault->modified : (uint64_t)0);
}

static const sd_bus_vtable secret_collection_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Delete", "", "o", col_delete, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SearchItems", "a{ss}", "ao", col_search_items, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CreateItem", "a{sv}(oayays)b", "oo", col_create_item, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_PROPERTY("Items", "ao", col_prop_items, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Label", "s", col_prop_label, col_prop_set_label, 0,
                             SD_BUS_VTABLE_UNPRIVILEGED | SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Locked", "b", col_prop_locked, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Created", "t", col_prop_created, 0, 0),
    SD_BUS_PROPERTY("Modified", "t", col_prop_modified, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_SIGNAL("ItemCreated", "o", 0),
    SD_BUS_SIGNAL("ItemDeleted", "o", 0),
    SD_BUS_SIGNAL("ItemChanged", "o", 0),
    SD_BUS_VTABLE_END
};

/* --- Item fallback object --- */
static int item_delete_m(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot modify host keyring");
  }
  const char *ipath = sd_bus_message_get_path(m);
  uint64_t id = parse_item_id_from_path(ipath);
  if (!d->login_vault || !d->login_vault->unlocked) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.IsLocked", "Locked");
  }
  if (waykey_vault_delete_item(d->login_vault, id)) {
    emit_collection_signals(d, false, true, false, NULL, ipath, NULL);
  }
  return sd_bus_reply_method_return(m, "o", "/");
}

static int item_get_secret_m(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot read host secrets");
  }
  if (!d->login_vault || !d->login_vault->unlocked) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.IsLocked", "Locked");
  }
  const char *ses_path = NULL;
  if (sd_bus_message_read(m, "o", &ses_path) < 0) return -EINVAL;
  SecretSession *ses = find_session_for_sender(d, ses_path, sd_bus_message_get_sender(m));
  if (!ses) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.NoSession", "No session");
  }
  uint64_t id = parse_item_id_from_path(sd_bus_message_get_path(m));
  WaykeyItem *it = waykey_vault_find_by_id(d->login_vault, id);
  if (!it) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.NoSuchObject", "Not found");
  }
  sd_bus_message *reply = NULL;
  if (sd_bus_message_new_method_return(m, &reply) < 0 || !reply) return -ENOMEM;
  if (!append_secret_struct(reply, ses, it)) {
    sd_bus_message_unref(reply);
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.Failed", "Encrypt failed");
  }
  int r = sd_bus_send(d->ses_bus, reply, NULL);
  sd_bus_message_unref(reply);
  return r >= 0 ? 1 : r;
}

static int item_set_secret_m(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot modify host secrets");
  }
  if (!d->login_vault || !d->login_vault->unlocked) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.IsLocked", "Locked");
  }
  const char *ipath = sd_bus_message_get_path(m);
  uint64_t id = parse_item_id_from_path(ipath);
  uint8_t *secret = NULL;
  size_t secret_len = 0;
  char ctype[128] = "text/plain";
  int sres = read_secret_struct(m, d, &secret, &secret_len, ctype, sizeof(ctype));
  if (sres < 0) {
    if (sres == -ENOENT) {
      return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.NoSession", "No session");
    }
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.InvalidArgs", "Bad secret");
  }
  bool ok = waykey_vault_set_item_secret(d->login_vault, id, secret, secret_len, ctype);
  waykey_secure_zero(secret, secret_len);
  free(secret);
  if (!ok) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.NoSuchObject", "Not found");
  }
  emit_collection_signals(d, false, false, false, NULL, NULL, ipath);
  return sd_bus_reply_method_return(m, "");
}

static int item_prop_locked(sd_bus *bus, const char *path, const char *iface, const char *prop,
                            sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (d->login_vault && d->login_vault->unlocked) {
    if (!waykey_vault_find_by_id(d->login_vault, parse_item_id_from_path(path))) {
      return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.UnknownObject", "Not found");
    }
  }
  return sd_bus_message_append(reply, "b", (!d->login_vault || !d->login_vault->unlocked) ? 1 : 0);
}

static int item_prop_label(sd_bus *bus, const char *path, const char *iface, const char *prop,
                           sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  WaykeyItem *it = waykey_vault_find_by_id(d->login_vault, parse_item_id_from_path(path));
  if (!it) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.UnknownObject", "Not found");
  }
  return sd_bus_message_append(reply, "s", it->label ? it->label : "");
}

static int item_prop_set_label(sd_bus *bus, const char *path, const char *iface, const char *prop,
                               sd_bus_message *value, void *userdata, sd_bus_error *ret_error) {
  (void)bus; (void)iface; (void)prop;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(value, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied", "Denied");
  }
  if (!d->login_vault || !d->login_vault->unlocked) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.IsLocked", "Locked");
  }
  const char *lbl = NULL;
  if (sd_bus_message_read(value, "s", &lbl) < 0 || !lbl) return -EINVAL;
  if (!waykey_vault_set_item_label(d->login_vault, parse_item_id_from_path(path), lbl)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.UnknownObject", "Not found");
  }
  emit_collection_signals(d, false, false, false, NULL, NULL, path);
  (void)sd_bus_emit_properties_changed(d->ses_bus, path, "org.freedesktop.Secret.Item",
                                       "Label", "Modified", NULL);
  return 1;
}

static int item_prop_type(sd_bus *bus, const char *path, const char *iface, const char *prop,
                          sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  WaykeyItem *it = waykey_vault_find_by_id(d->login_vault, parse_item_id_from_path(path));
  if (!it) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.UnknownObject", "Not found");
  }
  return sd_bus_message_append(reply, "s", it->type ? it->type : "org.freedesktop.Secret.Generic");
}

static int item_prop_attrs(sd_bus *bus, const char *path, const char *iface, const char *prop,
                           sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  WaykeyItem *it = waykey_vault_find_by_id(d->login_vault, parse_item_id_from_path(path));
  if (!it) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.UnknownObject", "Not found");
  }
  sd_bus_message_open_container(reply, 'a', "{ss}");
  for (size_t i = 0; i < it->n_attrs; i++) {
    sd_bus_message_append(reply, "{ss}", it->attrs[i].key, it->attrs[i].value);
  }
  sd_bus_message_close_container(reply);
  return 1;
}

static int item_prop_set_attrs(sd_bus *bus, const char *path, const char *iface, const char *prop,
                               sd_bus_message *value, void *userdata, sd_bus_error *ret_error) {
  (void)bus; (void)iface; (void)prop;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  if (bus_caller_is_sandboxed(value, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied", "Denied");
  }
  if (!d->login_vault || !d->login_vault->unlocked) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.Secret.Error.IsLocked", "Locked");
  }
  WaykeyAttr attrs[WAYKEY_VAULT_MAX_ATTRS];
  size_t n_attrs = 0;
  if (!read_attr_dict(value, attrs, WAYKEY_VAULT_MAX_ATTRS, &n_attrs)) return -EINVAL;
  bool ok = waykey_vault_set_item_attrs(d->login_vault, parse_item_id_from_path(path), attrs, n_attrs);
  free_attr_list(attrs, n_attrs);
  if (!ok) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.UnknownObject", "Not found");
  }
  emit_collection_signals(d, false, false, false, NULL, NULL, path);
  (void)sd_bus_emit_properties_changed(d->ses_bus, path, "org.freedesktop.Secret.Item",
                                       "Attributes", "Modified", NULL);
  return 1;
}

static int item_prop_created(sd_bus *bus, const char *path, const char *iface, const char *prop,
                             sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  WaykeyItem *it = waykey_vault_find_by_id(d->login_vault, parse_item_id_from_path(path));
  if (!it) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.UnknownObject", "Not found");
  }
  return sd_bus_message_append(reply, "t", it->created);
}

static int item_prop_modified(sd_bus *bus, const char *path, const char *iface, const char *prop,
                              sd_bus_message *reply, void *userdata, sd_bus_error *ret_error) {
  (void)iface; (void)prop;
  int gr = prop_sandbox_gate(bus, reply, ret_error);
  if (gr < 0) return gr;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  WaykeyItem *it = waykey_vault_find_by_id(d->login_vault, parse_item_id_from_path(path));
  if (!it) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.UnknownObject", "Not found");
  }
  return sd_bus_message_append(reply, "t", it->modified);
}

static const sd_bus_vtable secret_item_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Delete", "", "o", item_delete_m, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetSecret", "o", "(oayays)", item_get_secret_m, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("SetSecret", "(oayays)", "", item_set_secret_m, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_PROPERTY("Locked", "b", item_prop_locked, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Attributes", "a{ss}", item_prop_attrs, item_prop_set_attrs, 0,
                             SD_BUS_VTABLE_UNPRIVILEGED | SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_WRITABLE_PROPERTY("Label", "s", item_prop_label, item_prop_set_label, 0,
                             SD_BUS_VTABLE_UNPRIVILEGED | SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_PROPERTY("Type", "s", item_prop_type, 0, 0),
    SD_BUS_PROPERTY("Created", "t", item_prop_created, 0, 0),
    SD_BUS_PROPERTY("Modified", "t", item_prop_modified, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
    SD_BUS_VTABLE_END
};

/* --- Prompt fallback object --- */
static int prompt_run_m(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  pid_t caller_pid = 0;
  if (bus_caller_is_sandboxed(m, &caller_pid)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot unlock host keyring");
  }
  const char *win_id = NULL;
  (void)sd_bus_message_read(m, "s", &win_id);
  const char *ppath = sd_bus_message_get_path(m);

  /*
   * F6: only the sender that created this prompt (via Unlock /
   * CreateCollection, which recorded it as pending) may run it. Arbitrary
   * or foreign /prompt/ paths are rejected without queueing a UI prompt or
   * emitting Completed; the pending record (and its req_paths) is untouched.
   */
  const char *sender = sd_bus_message_get_sender(m);
  PendingPrompt *pp = find_pending_prompt(d, ppath);
  if (!pp || !sender || strcmp(pp->owner, sender) != 0) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Prompt not found or not owned by caller");
  }
  bool is_create = pp ? pp->is_create : false;
  char **req_paths = pp ? pp->req_paths : NULL;
  size_t n_req_paths = pp ? pp->n_req_paths : 0;
  if (pp) {
    /* Transfer ownership of req_paths out of PendingPrompt */
    pp->req_paths = NULL;
    pp->n_req_paths = 0;
    pp->active = false;
  }

  if (d->login_vault && d->login_vault->unlocked) {
    emit_keyring_prompt_completed(d, ppath, false, true, is_create, req_paths, n_req_paths);
    free_path_list(req_paths, n_req_paths);
    return sd_bus_reply_method_return(m, "");
  }

  if (d->queue_count >= WAYKEY_MAX_QUEUE) {
    emit_keyring_prompt_completed(d, ppath, true, false, is_create, req_paths, n_req_paths);
    free_path_list(req_paths, n_req_paths);
    return sd_bus_reply_method_return(m, "");
  }

  QueuedPrompt qp;
  memset(&qp, 0, sizeof(qp));
  qp.kind = PROMPT_KIND_KEYRING;
  snprintf(qp.prompt_path, sizeof(qp.prompt_path), "%s", ppath ? ppath : "");
  snprintf(qp.owner, sizeof(qp.owner), "%s", sender ? sender : "");
  qp.is_create = is_create;
  qp.req_paths = req_paths;
  qp.n_req_paths = n_req_paths;
  char exe[192] = "";
  if (caller_pid > 0) (void)waykey_get_pid_exe(caller_pid, exe, sizeof(exe));
  snprintf(qp.requester_info, sizeof(qp.requester_info),
           "Requested by: %s (PID %ld)\nCollection: %s",
           exe[0] ? exe : "application", (long)caller_pid,
           d->login_vault ? d->login_vault->name : "login");
  d->queue[d->queue_count++] = qp;
  activate_next_prompt(d);
  return sd_bus_reply_method_return(m, "");
}

static int prompt_dismiss_m(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  /* F6: sandboxed callers may never dismiss host keyring prompts. */
  if (bus_caller_is_sandboxed(m, NULL)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Sandboxed workspaces cannot dismiss host keyring prompts");
  }
  const char *ppath = sd_bus_message_get_path(m);
  if (!ppath) return sd_bus_reply_method_return(m, "");

  /*
   * F6: only the creating sender may dismiss. A live prompt owned by a
   * different sender is denied without side effects; a path with no live
   * prompt remains an idempotent no-op success.
   */
  const char *live_owner = live_prompt_owner(d, ppath);
  const char *sender = sd_bus_message_get_sender(m);
  if (live_owner && (!sender || strcmp(live_owner, sender) != 0)) {
    return sd_bus_error_set_const(ret_error, "org.freedesktop.DBus.Error.AccessDenied",
                                  "Prompt not owned by caller");
  }
  if (!live_owner) return sd_bus_reply_method_return(m, "");

  PendingPrompt *pp = find_pending_prompt(d, ppath);
  if (pp) {
    emit_keyring_prompt_completed(d, ppath, true, false, pp->is_create, pp->req_paths, pp->n_req_paths);
    clear_pending_prompt(pp);
  }
  if (d->has_active && d->active.kind == PROMPT_KIND_KEYRING &&
      strcmp(d->active.prompt_path, ppath) == 0) {
    finish_active_prompt(d, false, true);
    activate_next_prompt(d);
  } else {
    for (int i = 0; i < d->queue_count; i++) {
      if (d->queue[i].kind == PROMPT_KIND_KEYRING &&
          strcmp(d->queue[i].prompt_path, ppath) == 0) {
        QueuedPrompt qp = d->queue[i];
        if (i + 1 < d->queue_count) {
          memmove(&d->queue[i], &d->queue[i + 1], (size_t)(d->queue_count - i - 1) * sizeof(QueuedPrompt));
        }
        d->queue_count--;
        emit_keyring_prompt_completed(d, qp.prompt_path, true, false,
                                      qp.is_create, qp.req_paths, qp.n_req_paths);
        free_prompt_owned(&qp);
        break;
      }
    }
  }
  return sd_bus_reply_method_return(m, "");
}

static const sd_bus_vtable secret_prompt_vtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("Prompt", "s", "", prompt_run_m, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("Dismiss", "", "", prompt_dismiss_m, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("Completed", "bv", 0),
    SD_BUS_VTABLE_END
};

/* ------------------------------------------------------------------ *
 * Local 0600 SO_PEERCRED Control Socket (PAM / mlock / waykey CLI)
 * ------------------------------------------------------------------ */

typedef struct {
  uint32_t magic;
  uint32_t code;
  uint32_t payload_len;
} CtrlHdr;

static bool send_ctrl_reply(int fd, WaykeyCtrlStatus st, const void *body, size_t body_len) {
  CtrlHdr h = {
      .magic = WAYKEY_CTRL_MAGIC,
      .code = (uint32_t)st,
      .payload_len = (uint32_t)body_len,
  };
  return waykey_write_all_fd(fd, &h, sizeof(h), 2000) &&
         (body_len == 0 || waykey_write_all_fd(fd, body, body_len, 2000));
}

static void ensure_buses(WaykeyDaemon *d, bool force);

/* --- F7: control-socket unlock rate limit (monotonic clock) --- */

static int64_t ts_to_ms(const struct timespec *ts) {
  return (int64_t)ts->tv_sec * 1000LL + (int64_t)(ts->tv_nsec / 1000000L);
}

/* Exponential cooldown for a consecutive-failure count, capped at the max. */
static long unlock_cooldown_sec(int fail_count) {
  long sec = WAYKEY_UNLOCK_BASE_COOLDOWN_SEC;
  for (int i = WAYKEY_UNLOCK_FAIL_THRESHOLD; i < fail_count; i++) {
    sec *= 2;
    if (sec >= WAYKEY_UNLOCK_MAX_COOLDOWN_SEC) return WAYKEY_UNLOCK_MAX_COOLDOWN_SEC;
  }
  return sec > WAYKEY_UNLOCK_MAX_COOLDOWN_SEC ? WAYKEY_UNLOCK_MAX_COOLDOWN_SEC : sec;
}

/* --- F5: bus-admin caller identity + SYNC_ENV value validation --- */

/*
 * Strict peer-exe identity for the bus-admin ops (SYNC_ENV / RELEASE_BUS):
 * root peers (the PAM module, which runs privileged) are trusted; a
 * same-UID peer must be the genuine `waykey` CLI binary. Uses
 * /proc/<pid>/exe readlink only (never the spoofable comm fallback),
 * requires an absolute non-deleted path whose basename is "waykey" for a
 * regular executable owned by root or the daemon UID and not other-writable.
 * Deliberately no installed-inode pinning (unlike peer_is_waykeyd in
 * waykey_common.c, which guards credentials sent *to* a daemon): the
 * legitimate same-UID callers here are the installed CLI and dev-tree
 * build/waykey, and a determined same-UID attacker could exec the genuine
 * CLI anyway; the format/state validation below bounds what even that
 * caller can achieve.
 */
static bool ctrl_peer_is_waykey_cli(const struct ucred *cred) {
  if (cred->uid == 0) return true;
  if (cred->pid <= 0) return false;

  char exe[1024];
  char linkpath[64];
  snprintf(linkpath, sizeof(linkpath), "/proc/%ld/exe", (long)cred->pid);
  ssize_t n = readlink(linkpath, exe, sizeof(exe) - 1);
  if (n <= 0 || (size_t)n >= sizeof(exe) - 1) return false;
  exe[n] = '\0';
  if (exe[0] != '/') return false;
  if (n > 10 && strcmp(exe + n - 10, " (deleted)") == 0) return false;

  const char *base = strrchr(exe, '/');
  base = base ? base + 1 : exe;
  if (strcmp(base, "waykey") != 0) return false;

  struct stat st;
  if (stat(exe, &st) != 0 || !S_ISREG(st.st_mode)) return false;
  if (st.st_uid != 0 && st.st_uid != getuid()) return false;
  if ((st.st_mode & S_IWOTH) != 0) return false;
  if ((st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) == 0) return false;
  return true;
}

static bool sync_val_charset_ok(const char *v, size_t len, bool allow_slash) {
  if (!v || len == 0) return false;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)v[i];
    if (isalnum(c) || c == '.' || c == '_' || c == '-') continue;
    if (allow_slash && c == '/') continue;
    return false;
  }
  return true;
}

/* WAYLAND_DISPLAY: a socket name (wayland-0) or absolute socket path. */
static bool valid_wayland_display_value(const char *v, size_t len) {
  return len <= 255 && sync_val_charset_ok(v, len, true);
}

/* XDG_SESSION_ID: systemd session ids are short [A-Za-z0-9_-] tokens. */
static bool valid_session_id_value(const char *v, size_t len) {
  return len <= 64 && sync_val_charset_ok(v, len, false);
}

/* dbus-launch temp-bus suffix after /tmp/dbus- : no path separators. */
static bool valid_dbus_tmp_suffix(const char *v, size_t len) {
  return len >= 1 && len <= 64 && sync_val_charset_ok(v, len, false);
}

static bool hex32_ok(const char *v, size_t len) {
  if (len != 32) return false;
  for (size_t i = 0; i < len; i++) {
    unsigned char c = (unsigned char)v[i];
    if (!(isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
  }
  return true;
}

/*
 * DBUS_SESSION_BUS_ADDRESS allowlist (F5). Accepted forms (each optionally
 * followed by exactly one ",guid=<32 hex>"):
 *   unix:path=/run/user/<daemon-uid>/bus
 *   unix:path=<daemon $XDG_RUNTIME_DIR>/bus
 *   unix:path=/tmp/dbus-<suffix>        (dbus-launch temp bus)
 *   unix:abstract=/tmp/dbus-<suffix>    (dbus-launch abstract bus)
 * Everything else (tcp:, arbitrary unix paths, address lists, extra
 * parameters) fails closed, so a same-UID caller cannot redirect the
 * daemon onto an attacker-chosen bus.
 */
static bool valid_dbus_bus_address(const char *addr, size_t len) {
  if (!addr || len == 0 || len >= 512) return false;
  if (memchr(addr, ';', len) != NULL) return false; /* no address lists */

  /* Strip a single trailing ,guid=<32hex> if present. */
  size_t base_len = len;
  const char *comma = (const char *)memchr(addr, ',', len);
  if (comma) {
    size_t suffix_len = len - (size_t)(comma - addr) - 1;
    if (suffix_len < 5 || strncmp(comma + 1, "guid=", 5) != 0 ||
        !hex32_ok(comma + 6, suffix_len - 5)) {
      return false;
    }
    base_len = (size_t)(comma - addr);
  }

  char addr_buf[512];
  memcpy(addr_buf, addr, base_len);
  addr_buf[base_len] = '\0';

  char canonical[128];
  int cn = snprintf(canonical, sizeof(canonical), "unix:path=/run/user/%lu/bus",
                    (unsigned long)getuid());
  if (cn > 0 && (size_t)cn < sizeof(canonical) && strcmp(addr_buf, canonical) == 0) {
    return true;
  }

  const char *xrd = getenv("XDG_RUNTIME_DIR");
  if (xrd && xrd[0] == '/' && strcmp(xrd, "/") != 0) {
    char xrd_bus[512];
    int xn = snprintf(xrd_bus, sizeof(xrd_bus), "unix:path=%s/bus", xrd);
    if (xn > 0 && (size_t)xn < sizeof(xrd_bus) && strcmp(addr_buf, xrd_bus) == 0) {
      return true;
    }
  }

  static const char *const tmp_prefixes[] = {
      "unix:path=/tmp/dbus-",
      "unix:abstract=/tmp/dbus-",
      NULL,
  };
  for (int i = 0; tmp_prefixes[i]; i++) {
    size_t plen = strlen(tmp_prefixes[i]);
    if (strncmp(addr_buf, tmp_prefixes[i], plen) == 0) {
      return valid_dbus_tmp_suffix(addr_buf + plen, strlen(addr_buf + plen));
    }
  }
  return false;
}

static void handle_ctrl_client(WaykeyDaemon *d, int cfd) {
  struct ucred cred;
  socklen_t clen = sizeof(cred);
  if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &cred, &clen) != 0) {
    close(cfd);
    return;
  }
  /* Strictly permit only same UID or root (PAM login module), and reject msandbox PIDs */
  if ((cred.uid != getuid() && cred.uid != 0) ||
      (cred.uid == getuid() && waykey_is_pid_sandboxed(cred.pid))) {
    (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_DENIED, NULL, 0);
    close(cfd);
    return;
  }

  CtrlHdr req;
  if (!waykey_read_all_fd(cfd, &req, sizeof(req), 2000) ||
      req.magic != WAYKEY_CTRL_MAGIC || req.payload_len > WAYKEY_MAX_CTRL_FRAME) {
    close(cfd);
    return;
  }

  uint8_t *payload = NULL;
  if (req.payload_len > 0) {
    payload = (uint8_t *)malloc(req.payload_len + 1);
    if (!payload) {
      close(cfd);
      return;
    }
    waykey_lock_mem(payload, req.payload_len + 1);
    if (!waykey_read_all_fd(cfd, payload, req.payload_len, 2000)) {
      waykey_secure_zero(payload, req.payload_len + 1);
      waykey_unlock_mem(payload, req.payload_len + 1);
      free(payload);
      close(cfd);
      return;
    }
    payload[req.payload_len] = 0;
  }

  switch ((WaykeyCtrlOp)req.code) {
    case WAYKEY_CTRL_PING:
      (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, "pong", 4);
      break;

    case WAYKEY_CTRL_STATUS: {
      char sbuf[512];
      int n = snprintf(sbuf, sizeof(sbuf),
                       "polkit=%s\nsecrets=%s\nvault=%s\nstate=%s\nitems=%zu\nexists=%s\nsession=%s\n",
                       !d->enable_polkit ? "disabled" :
                       (d->polkit_registered ? "registered" : "standby"),
                       !d->enable_secrets ? "disabled" :
                       (d->bus_released ? "released" :
                        (d->ses_bus_claimed ? "claimed" : "standby")),
                       d->login_vault ? d->login_vault->name : "none",
                       (d->login_vault && d->login_vault->unlocked) ? "unlocked" : "locked",
                       (d->login_vault && d->login_vault->unlocked) ? d->login_vault->n_items : 0,
                       (d->login_vault && d->login_vault->exists_on_disk) ? "yes" : "no",
                       d->session_id[0] ? d->session_id : "none");
      size_t slen = (n > 0) ? ((size_t)n >= sizeof(sbuf) ? sizeof(sbuf) - 1 : (size_t)n) : 0;
      (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, sbuf, slen);
      break;
    }

    case WAYKEY_CTRL_LOCK: {
      bool was_unlocked = (d->login_vault && d->login_vault->unlocked);
      if (d->login_vault) waykey_vault_lock(d->login_vault);
      if (was_unlocked) {
        emit_collection_signals(d, true, true, false, NULL, NULL, NULL);
      }
      (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, NULL, 0);
      break;
    }

    case WAYKEY_CTRL_UNLOCK: {
      if (!payload || req.payload_len < 5) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      uint16_t cl = (uint16_t)(((uint16_t)payload[0] << 8) | payload[1]);
      if ((size_t)4 + cl > req.payload_len) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      if (cl > 0) {
        const char *cname = (const char *)(payload + 2);
        bool valid_col = ((cl == 5 && memcmp(cname, "login", 5) == 0) ||
                          (cl == 7 && memcmp(cname, "default", 7) == 0));
        if (!valid_col) {
          (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
          break;
        }
      }
      uint16_t pl = (uint16_t)(((uint16_t)payload[2 + cl] << 8) | payload[3 + cl]);
      if ((size_t)4 + cl + pl != req.payload_len || pl == 0 || pl > WAYKEY_MAX_PASS_LEN) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      const char *pw = (const char *)(payload + 4 + cl);
      /* F7: after WAYKEY_UNLOCK_FAIL_THRESHOLD consecutive failures, refuse
       * further attempts (without paying the KDF cost) until the cooldown
       * deadline; attempts during cooldown do not extend it. A success
       * resets the counter, so PAM-unlock-then-CLI-unlock is unaffected. */
      struct timespec now_ts;
      (void)clock_gettime(CLOCK_MONOTONIC, &now_ts);
      if (d->unlock_fail_count >= WAYKEY_UNLOCK_FAIL_THRESHOLD &&
          ts_to_ms(&now_ts) < ts_to_ms(&d->unlock_cooldown_until)) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_DENIED, NULL, 0);
        break;
      }
      if (d->login_vault &&
          waykey_vault_unlock(d->login_vault, pw, pl, !d->login_vault->exists_on_disk)) {
        d->unlock_fail_count = 0;
        memset(&d->unlock_cooldown_until, 0, sizeof(d->unlock_cooldown_until));
        emit_collection_signals(d, true, true, false, NULL, NULL, NULL);
        resolve_queued_keyring_prompts(d);
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, NULL, 0);
      } else {
        d->unlock_fail_count++;
        if (d->unlock_fail_count >= WAYKEY_UNLOCK_FAIL_THRESHOLD) {
          long cd = unlock_cooldown_sec(d->unlock_fail_count);
          d->unlock_cooldown_until = now_ts;
          d->unlock_cooldown_until.tv_sec += (time_t)cd;
        }
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_BAD_AUTH, NULL, 0);
      }
      break;
    }

    case WAYKEY_CTRL_LIST: {
      if (!d->login_vault || !d->login_vault->unlocked) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_LOCKED, NULL, 0);
        break;
      }
      size_t cap = 4096;
      size_t len = 0;
      char *out = (char *)malloc(cap);
      if (!out) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_GENERIC, NULL, 0);
        break;
      }
      out[0] = '\0';
      for (size_t i = 0; i < d->login_vault->n_items; i++) {
        const WaykeyItem *it = &d->login_vault->items[i];
        char line[512];
        int n = snprintf(line, sizeof(line), "%lu\t%s\t", (unsigned long)it->id,
                         it->label ? it->label : "");
        if (n < 0) continue;
        size_t pos = ((size_t)n >= sizeof(line)) ? (sizeof(line) - 1) : (size_t)n;
        for (size_t a = 0; a < it->n_attrs && pos + 2 < sizeof(line); a++) {
          int wn = snprintf(line + pos, sizeof(line) - pos, "%s%s=%s",
                            a > 0 ? "," : "", it->attrs[a].key, it->attrs[a].value);
          if (wn < 0) break;
          if ((size_t)wn >= sizeof(line) - pos) {
            pos = sizeof(line) - 1;
            break;
          }
          pos += (size_t)wn;
        }
        if (pos + 1 < sizeof(line)) {
          line[pos++] = '\n';
          line[pos] = '\0';
        } else {
          line[sizeof(line) - 2] = '\n';
          line[sizeof(line) - 1] = '\0';
          pos = sizeof(line) - 1;
        }
        if (len + pos + 1 > cap) {
          size_t new_cap = (cap + pos + 1) * 2;
          if (new_cap > WAYKEY_MAX_CTRL_FRAME) break;
          char *no = (char *)realloc(out, new_cap);
          if (!no) break;
          out = no;
          cap = new_cap;
        }
        memcpy(out + len, line, pos);
        len += pos;
      }
      (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, out, len);
      free(out);
      break;
    }

    case WAYKEY_CTRL_GET: {
      /* Payload: "key=val\nkey2=val2\n" or numeric id */
      if (!d->login_vault || !d->login_vault->unlocked) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_LOCKED, NULL, 0);
        break;
      }
      if (!payload || req.payload_len == 0) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      WaykeyItem *found = NULL;
      char *endp = NULL;
      unsigned long long num_id = strtoull((const char *)payload, &endp, 10);
      if (endp && *endp == '\0' && num_id > 0) {
        found = waykey_vault_find_by_id(d->login_vault, (uint64_t)num_id);
      } else {
        WaykeyAttr q[16];
        size_t nq = 0;
        char *saveptr = NULL;
        char *tok = strtok_r((char *)payload, "\n", &saveptr);
        while (tok && nq < 16) {
          char *eq = strchr(tok, '=');
          if (eq && eq > tok) {
            *eq = '\0';
            q[nq].key = tok;
            q[nq].value = eq + 1;
            nq++;
          }
          tok = strtok_r(NULL, "\n", &saveptr);
        }
        uint64_t id = 0;
        if (nq > 0 && waykey_vault_search(d->login_vault, q, nq, &id, 1) > 0) {
          found = waykey_vault_find_by_id(d->login_vault, id);
        }
      }
      if (!found) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_NOT_FOUND, NULL, 0);
      } else {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, found->secret, found->secret_len);
      }
      break;
    }

    case WAYKEY_CTRL_SET: {
      /* Payload: label\0 + content_type\0 + attr_count(u16 BE) + (k\0v\0)* + secret_len(u32 BE) + secret */
      if (!d->login_vault || !d->login_vault->unlocked) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_LOCKED, NULL, 0);
        break;
      }
      if (!payload || req.payload_len < 8) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      size_t pos = 0;
      const char *label = (const char *)payload;
      pos += strlen(label) + 1;
      if (pos >= req.payload_len) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      const char *ctype = (const char *)(payload + pos);
      pos += strlen(ctype) + 1;
      if (!ctype[0]) ctype = "text/plain";
      if (pos + 2 > req.payload_len) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      uint16_t nattrs = (uint16_t)(((uint16_t)payload[pos] << 8) | payload[pos + 1]);
      pos += 2;
      if (nattrs > WAYKEY_VAULT_MAX_ATTRS) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      WaykeyAttr attrs[WAYKEY_VAULT_MAX_ATTRS];
      bool bad = false;
      for (uint16_t i = 0; i < nattrs; i++) {
        if (pos >= req.payload_len) { bad = true; break; }
        attrs[i].key = (char *)(payload + pos);
        pos += strlen(attrs[i].key) + 1;
        if (pos >= req.payload_len) { bad = true; break; }
        attrs[i].value = (char *)(payload + pos);
        pos += strlen(attrs[i].value) + 1;
      }
      if (bad || pos + 4 > req.payload_len) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      uint32_t slen = ((uint32_t)payload[pos] << 24) | ((uint32_t)payload[pos + 1] << 16) |
                      ((uint32_t)payload[pos + 2] << 8) | (uint32_t)payload[pos + 3];
      pos += 4;
      if (pos + slen != req.payload_len) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      uint64_t id = waykey_vault_put_item(d->login_vault, label,
                                          "org.freedesktop.Secret.Generic", ctype,
                                          attrs, nattrs, payload + pos, slen, true);
      if (id == 0) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_GENERIC, NULL, 0);
      } else {
        char ipath[128];
        snprintf(ipath, sizeof(ipath), WAYKEY_LOGIN_COL_PATH "/%lu", (unsigned long)id);
        emit_collection_signals(d, false, true, false, ipath, NULL, NULL);
        char idbuf[32];
        int n = snprintf(idbuf, sizeof(idbuf), "%lu", (unsigned long)id);
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, idbuf, n > 0 ? (size_t)n : 0);
      }
      break;
    }

    case WAYKEY_CTRL_DELETE: {
      if (!d->login_vault || !d->login_vault->unlocked) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_LOCKED, NULL, 0);
        break;
      }
      uint64_t id = 0;
      if (!payload || !parse_u64_strict((const char *)payload, &id)) id = 0;
      if (id > 0 && waykey_vault_delete_item(d->login_vault, id)) {
        char ipath[128];
        snprintf(ipath, sizeof(ipath), WAYKEY_LOGIN_COL_PATH "/%lu", (unsigned long)id);
        emit_collection_signals(d, false, true, false, NULL, ipath, NULL);
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, NULL, 0);
      } else {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_NOT_FOUND, NULL, 0);
      }
      break;
    }

    case WAYKEY_CTRL_PASSWD: {
      /* Payload: u16be(old_len)||old||u16be(new_len)||new (UNLOCK framing). */
      if (!d->login_vault || !d->login_vault->unlocked) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_LOCKED, NULL, 0);
        break;
      }
      if (!payload || req.payload_len < 5) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      uint16_t olen = (uint16_t)(((uint16_t)payload[0] << 8) | payload[1]);
      if (olen == 0 || olen > WAYKEY_MAX_PASS_LEN || (size_t)4 + olen > req.payload_len) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      uint16_t nlen = (uint16_t)(((uint16_t)payload[2 + olen] << 8) | payload[3 + olen]);
      if (nlen == 0 || nlen > WAYKEY_MAX_PASS_LEN ||
          (size_t)4 + olen + nlen != req.payload_len) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      const char *old_pw = (const char *)(payload + 2);
      const char *new_pw = (const char *)(payload + 4 + olen);
      /* Require knowledge of the current password before re-keying. */
      if (!waykey_vault_verify_password(d->login_vault, old_pw, olen)) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_BAD_AUTH, NULL, 0);
        break;
      }
      if (waykey_vault_change_password(d->login_vault, new_pw, nlen)) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, NULL, 0);
      } else {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_GENERIC, NULL, 0);
      }
      break;
    }

    case WAYKEY_CTRL_SYNC_ENV: {
      /*
       * F5 hardening. Legitimate senders (verified by repo-wide grep):
       * pam_waykey.so via waykey_ctrl_sync_env() (root peer; sends the
       * canonical unix:path=/run/user/<uid>/bus) and `waykey sync-env`
       * (waykey_cli.c; same-UID peer running the genuine waykey binary,
       * sends its own session env). Gate same-UID callers on that binary
       * identity, allowlist exactly the three keys those callers emit
       * (unknown/duplicate/empty/overlong lines fail closed instead of
       * being ignored/truncated), validate every present value, and only
       * then apply — never a partial sync.
       */
      if (!ctrl_peer_is_waykey_cli(&cred)) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_DENIED, NULL, 0);
        break;
      }
      /* Polkit registers an agent for exactly one logind session and rejects
       * any other ("Passed session and the session the caller is in
       * differs"). Applying a foreign session's env would unregister this
       * daemon's working agent and then retry a registration polkit can
       * never accept, leaving both sessions without an agent. */
      char *daemon_sid = NULL;
      char *caller_sid = NULL;
      (void)sd_pid_get_session(getpid(), &daemon_sid);
      (void)sd_pid_get_session(cred.pid, &caller_sid);
      bool cross_session =
          daemon_sid && caller_sid && strcmp(daemon_sid, caller_sid) != 0;
      free(daemon_sid);
      free(caller_sid);
      if (cross_session) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_DENIED, NULL, 0);
        break;
      }
      if (!payload || req.payload_len < 3) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      char wl_buf[256] = "";
      char dbus_buf[512] = "";
      char sid_buf[128] = "";
      size_t wl_len = 0, dbus_len = 0, sid_len = 0;
      bool seen_wl = false, seen_dbus = false, seen_sid = false;
      bool invalid = false;

      /* Format sniff: the KEY=VALUE form never contains NUL bytes; the legacy
       * positional form is NUL-separated (and its bus address contains '=',
       * so '=' cannot be used as the discriminator). */
      if (memchr(payload, '\0', req.payload_len) == NULL) {
        char *cur = (char *)payload;
        char *end = (char *)payload + req.payload_len;
        while (cur < end && !invalid) {
          char *nl = (char *)memchr(cur, '\n', (size_t)(end - cur));
          size_t line_len = nl ? (size_t)(nl - cur) : (size_t)(end - cur);
          if (line_len > 0 && cur[line_len - 1] == '\r') line_len--;
          if (line_len > 16 && strncmp(cur, "WAYLAND_DISPLAY=", 16) == 0) {
            size_t vlen = line_len - 16;
            if (seen_wl || vlen == 0 || vlen >= sizeof(wl_buf)) { invalid = true; break; }
            memcpy(wl_buf, cur + 16, vlen);
            wl_buf[vlen] = '\0';
            wl_len = vlen;
            seen_wl = true;
          } else if (line_len > 25 && strncmp(cur, "DBUS_SESSION_BUS_ADDRESS=", 25) == 0) {
            size_t vlen = line_len - 25;
            if (seen_dbus || vlen == 0 || vlen >= sizeof(dbus_buf)) { invalid = true; break; }
            memcpy(dbus_buf, cur + 25, vlen);
            dbus_buf[vlen] = '\0';
            dbus_len = vlen;
            seen_dbus = true;
          } else if (line_len > 15 && strncmp(cur, "XDG_SESSION_ID=", 15) == 0) {
            size_t vlen = line_len - 15;
            if (seen_sid || vlen == 0 || vlen >= sizeof(sid_buf)) { invalid = true; break; }
            memcpy(sid_buf, cur + 15, vlen);
            sid_buf[vlen] = '\0';
            sid_len = vlen;
            seen_sid = true;
          } else {
            invalid = true; /* unknown or empty key: fail closed */
            break;
          }
          if (!nl) break;
          cur = nl + 1;
        }
      } else {
        /* Legacy positional wl\0dbus\0sid\0 form: no in-tree sender emits
         * it (waykey_ctrl_sync_env always uses KEY=VALUE), but validate it
         * identically rather than trusting it. */
        size_t pos = 0;
        const char *wl = (const char *)(payload + pos);
        pos += strlen(wl) + 1;
        if (pos < req.payload_len) {
          const char *dbus = (const char *)(payload + pos);
          pos += strlen(dbus) + 1;
          if (pos < req.payload_len) {
            const char *sid = (const char *)(payload + pos);
            wl_len = strlen(wl);
            dbus_len = strlen(dbus);
            sid_len = strlen(sid);
            if (wl_len >= sizeof(wl_buf) || dbus_len >= sizeof(dbus_buf) ||
                sid_len >= sizeof(sid_buf)) {
              invalid = true;
            } else {
              memcpy(wl_buf, wl, wl_len + 1);
              memcpy(dbus_buf, dbus, dbus_len + 1);
              memcpy(sid_buf, sid, sid_len + 1);
              seen_wl = wl_len > 0;
              seen_dbus = dbus_len > 0;
              seen_sid = sid_len > 0;
            }
          }
        }
      }

      if (!invalid && seen_wl && !valid_wayland_display_value(wl_buf, wl_len)) invalid = true;
      if (!invalid && seen_dbus && !valid_dbus_bus_address(dbus_buf, dbus_len)) invalid = true;
      if (!invalid && seen_sid && !valid_session_id_value(sid_buf, sid_len)) invalid = true;
      if (invalid || (!seen_wl && !seen_dbus && !seen_sid)) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      /* Never rebind the Polkit agent to a session this daemon is not in:
       * the registration would be rejected forever (see the cross-session
       * check above), and the sid_changed path below would have already
       * unregistered the agent that does work. */
      if (sid_buf[0]) {
        char *own_sid = NULL;
        (void)sd_pid_get_session(getpid(), &own_sid);
        bool foreign_sid = own_sid && strcmp(own_sid, sid_buf) != 0;
        free(own_sid);
        if (foreign_sid) {
          (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_DENIED, NULL, 0);
          break;
        }
      }
      if (wl_buf[0]) setenv("WAYLAND_DISPLAY", wl_buf, 1);
      if (dbus_buf[0]) {
        const char *old_addr = getenv("DBUS_SESSION_BUS_ADDRESS");
        if (d->ses_bus && (!old_addr || strcmp(old_addr, dbus_buf) != 0)) {
          /* Address changed: drop the stale connection so ensure_buses() reconnects. */
          sd_bus_flush_close_unref(d->ses_bus);
          d->ses_bus = NULL;
          d->ses_bus_claimed = false;
        }
        setenv("DBUS_SESSION_BUS_ADDRESS", dbus_buf, 1);
      }
      if (sid_buf[0]) {
        bool sid_changed = (strcmp(d->session_id, sid_buf) != 0);
        setenv("XDG_SESSION_ID", sid_buf, 1);
        if (sid_changed) {
          if (d->polkit_registered) unregister_polkit_agent(d);
          d->session_id[0] = '\0';
        }
      }
      ensure_buses(d, true);
      (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, NULL, 0);
      break;
    }

    case WAYKEY_CTRL_RELEASE_BUS: {
      /*
       * F5 hardening. The only legitimate sender is `waykey import-gnome`
       * (waykey_cli.c), which sends "1" only after verifying via the bus
       * that waykeyd owns org.freedesktop.secrets, then "0" on its exit
       * paths. Require the same caller gate as SYNC_ENV, an exact "1"/"0"
       * payload, and matching daemon state: "1" only while the daemon
       * actually owns the name, "0" only while a release is outstanding.
       * Fail closed otherwise.
       */
      if (!ctrl_peer_is_waykey_cli(&cred)) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_DENIED, NULL, 0);
        break;
      }
      if (!payload || req.payload_len != 1 || (payload[0] != '1' && payload[0] != '0')) {
        (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
        break;
      }
      if (payload[0] == '1') {
        if (!d->enable_secrets || !d->ses_bus_claimed) {
          (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
          break;
        }
        d->bus_released = true;
        if (d->ses_bus) {
          (void)sd_bus_release_name(d->ses_bus, "org.freedesktop.secrets");
          d->ses_bus_claimed = false;
        }
      } else {
        if (!d->bus_released) {
          (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
          break;
        }
        d->bus_released = false;
        ensure_buses(d, true);
      }
      (void)send_ctrl_reply(cfd, WAYKEY_CTRL_OK, NULL, 0);
      break;
    }

    default:
      (void)send_ctrl_reply(cfd, WAYKEY_CTRL_ERR_INVALID, NULL, 0);
      break;
  }

  if (payload) {
    waykey_secure_zero(payload, req.payload_len + 1);
    waykey_unlock_mem(payload, req.payload_len + 1);
    free(payload);
  }
  close(cfd);
}

static int on_name_owner_changed(sd_bus_message *m, void *userdata, sd_bus_error *ret_error) {
  (void)ret_error;
  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  const char *name = NULL, *old_owner = NULL, *new_owner = NULL;
  if (sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner) < 0) return 0;
  if (name && name[0] == ':' && new_owner && new_owner[0] == '\0' && old_owner && old_owner[0]) {
    for (int i = 0; i < WAYKEY_MAX_SESSIONS; i++) {
      if (d->sessions[i].active && strcmp(d->sessions[i].owner, old_owner) == 0) {
        waykey_secure_zero(d->sessions[i].aes_key, sizeof(d->sessions[i].aes_key));
        d->sessions[i].active = false;
      }
    }
    for (int i = 0; i < WAYKEY_MAX_PENDING_PR; i++) {
      if (d->pending_prompts[i].active && strcmp(d->pending_prompts[i].owner, old_owner) == 0) {
        clear_pending_prompt(&d->pending_prompts[i]);
      }
    }
  }
  return 0;
}

/* Fallback find callbacks: libsystemd rejects sd_bus_add_fallback_vtable()
 * with -EPROTOTYPE when the find callback is NULL. The fallback handlers
 * take the daemon as userdata (vtable offset 0) and parse the object id
 * from the message path themselves, so confirming matching paths with the
 * daemon as ret_found is the correct semantics. Item objects live under
 * the login collection path, which also hosts an exact collection object:
 * libsystemd's object tree rejects a fallback vtable at a node that has an
 * exact object, so the item fallback is registered at the parent
 * "/org/freedesktop/secrets/collection" prefix instead (exact objects
 * still take precedence for their own paths) and this find callback only
 * confirms actual item paths beneath the login collection. */
static int secret_fallback_find_common(const char *path, const char *prefix, void *userdata,
                                       void **ret_found) {
  size_t plen = strlen(prefix);
  if (strncmp(path, prefix, plen) != 0) return 0;
  if (path[plen] != '\0' && (path[plen] != '/' || path[plen + 1] == '\0')) return 0;
  *ret_found = userdata;
  return 1;
}
static int secret_item_fallback_find(sd_bus *bus, const char *path, const char *iface,
                                     void *userdata, void **ret_found, sd_bus_error *ret_error) {
  (void)bus; (void)iface; (void)ret_error;
  size_t plen = strlen(WAYKEY_LOGIN_COL_PATH);
  if (strncmp(path, WAYKEY_LOGIN_COL_PATH, plen) != 0) return 0;
  if (path[plen] != '/' || path[plen + 1] == '\0') return 0;
  *ret_found = userdata;
  return 1;
}
static int secret_session_fallback_find(sd_bus *bus, const char *path, const char *iface,
                                        void *userdata, void **ret_found, sd_bus_error *ret_error) {
  (void)bus; (void)iface; (void)ret_error;
  return secret_fallback_find_common(path, "/org/freedesktop/secrets/session", userdata, ret_found);
}
static int secret_prompt_fallback_find(sd_bus *bus, const char *path, const char *iface,
                                       void *userdata, void **ret_found, sd_bus_error *ret_error) {
  (void)iface; (void)ret_error;
  /*
   * F6: arbitrary /prompt/ paths are no longer accepted. The path must be a
   * live prompt (pending, queued, or active) owned by the current sender;
   * anything else returns "not found" so libsystemd answers UnknownObject.
   * The find callback has no message argument, so attribute the sender via
   * sd_bus_get_current_message(). Fail closed when unattributable.
   */
  static const char prefix[] = "/org/freedesktop/secrets/prompt";
  size_t plen = strlen(prefix);
  if (strncmp(path, prefix, plen) != 0) return 0;
  if (path[plen] != '/' || path[plen + 1] == '\0') return 0;

  WaykeyDaemon *d = (WaykeyDaemon *)userdata;
  sd_bus_message *cur = bus ? sd_bus_get_current_message(bus) : NULL;
  const char *sender = cur ? sd_bus_message_get_sender(cur) : NULL;
  if (!sender || !sender[0]) return 0;
  const char *owner = live_prompt_owner(d, path);
  if (!owner || strcmp(owner, sender) != 0) return 0;
  *ret_found = userdata;
  return 1;
}

static void ensure_buses(WaykeyDaemon *d, bool force) {
  struct timespec now;
  clock_gettime(CLOCK_MONOTONIC, &now);
  if (!force) {
    long elapsed_ms = (now.tv_sec - d->last_bus_retry.tv_sec) * 1000L +
                      (now.tv_nsec - d->last_bus_retry.tv_nsec) / 1000000L;
    if (elapsed_ms < 2000) return;
  }
  d->last_bus_retry = now;

  if (d->enable_polkit) {
    if (!d->sys_bus) {
      if (sd_bus_open_system(&d->sys_bus) >= 0) {
        if (sd_bus_add_object_vtable(d->sys_bus, NULL, WAYKEY_POLKIT_PATH,
                                     "org.freedesktop.PolicyKit1.AuthenticationAgent",
                                     polkit_agent_vtable, d) < 0) {
          sd_bus_unref(d->sys_bus);
          d->sys_bus = NULL;
        }
      }
    }
    if (d->sys_bus && !d->polkit_registered) {
      (void)register_polkit_agent(d);
    }
  }

  if (d->enable_secrets && !d->bus_released) {
    if (!d->ses_bus) {
      int orc = sd_bus_open_user(&d->ses_bus);
      if (orc >= 0) {
        d->last_open_warn_rc = 0;
        d->last_open_warn = (struct timespec){0};
        int reg_rc = 0;
        const char *reg_step = "service-vtable";
        if (reg_rc >= 0) reg_rc = sd_bus_add_object_vtable(d->ses_bus, NULL, "/org/freedesktop/secrets",
                                       "org.freedesktop.Secret.Service",
                                       secret_service_vtable, d);
        if (reg_rc >= 0) reg_step = "login-collection-vtable";
        if (reg_rc >= 0) reg_rc = sd_bus_add_object_vtable(d->ses_bus, NULL, WAYKEY_LOGIN_COL_PATH,
                                       "org.freedesktop.Secret.Collection",
                                       secret_collection_vtable, d);
        if (reg_rc >= 0) reg_step = "alias-collection-vtable";
        if (reg_rc >= 0) reg_rc = sd_bus_add_object_vtable(d->ses_bus, NULL, WAYKEY_ALIAS_DEF_PATH,
                                       "org.freedesktop.Secret.Collection",
                                       secret_collection_vtable, d);
        if (reg_rc >= 0) reg_step = "item-fallback-vtable";
        if (reg_rc >= 0) reg_rc = sd_bus_add_fallback_vtable(d->ses_bus, NULL, "/org/freedesktop/secrets/collection",
                                         "org.freedesktop.Secret.Item",
                                         secret_item_vtable, secret_item_fallback_find, d);
        if (reg_rc >= 0) reg_step = "session-fallback-vtable";
        if (reg_rc >= 0) reg_rc = sd_bus_add_fallback_vtable(d->ses_bus, NULL, "/org/freedesktop/secrets/session",
                                         "org.freedesktop.Secret.Session",
                                         secret_session_vtable, secret_session_fallback_find, d);
        if (reg_rc >= 0) reg_step = "prompt-fallback-vtable";
        if (reg_rc >= 0) reg_rc = sd_bus_add_fallback_vtable(d->ses_bus, NULL, "/org/freedesktop/secrets/prompt",
                                         "org.freedesktop.Secret.Prompt",
                                         secret_prompt_vtable, secret_prompt_fallback_find, d);
        if (reg_rc >= 0) reg_step = "name-owner-match";
        if (reg_rc >= 0) reg_rc = sd_bus_add_match(d->ses_bus, NULL,
                               "type='signal',sender='org.freedesktop.DBus',"
                               "interface='org.freedesktop.DBus',member='NameOwnerChanged'",
                               on_name_owner_changed, d);
        if (reg_rc < 0) {
          fprintf(stderr, "[waykeyd:error] Secret Service bus object registration failed (%s): %s\n", reg_step, strerror(-reg_rc));
          sd_bus_flush_close_unref(d->ses_bus);
          d->ses_bus = NULL;
          d->ses_bus_claimed = false;
        }
      } else {
        /* A silently failing sd_bus_open_user left a PAM-spawned daemon in
         * standby for a whole session (stderr went to /dev/null). Log the
         * first failure or error change, then at most once a minute. */
        long warn_elapsed_ms = (now.tv_sec - d->last_open_warn.tv_sec) * 1000L +
                               (now.tv_nsec - d->last_open_warn.tv_nsec) / 1000000L;
        if (orc != d->last_open_warn_rc || warn_elapsed_ms >= 60000L) {
          const char *addr = getenv("DBUS_SESSION_BUS_ADDRESS");
          const char *rtd = getenv("XDG_RUNTIME_DIR");
          fprintf(stderr,
                  "[waykeyd:warn] sd_bus_open_user failed (rc=%d: %s); "
                  "DBUS_SESSION_BUS_ADDRESS=%s XDG_RUNTIME_DIR=%s; retrying\n",
                  orc, strerror(-orc), addr ? addr : "(unset)", rtd ? rtd : "(unset)");
          d->last_open_warn = now;
          d->last_open_warn_rc = orc;
        }
        /* Self-heal a poisoned DBUS_SESSION_BUS_ADDRESS (e.g. a greeter bus
         * address captured by PAM at login): drop it so libsystemd falls
         * back to $XDG_RUNTIME_DIR/bus on the next retry. */
        if (getenv("DBUS_SESSION_BUS_ADDRESS")) {
          unsetenv("DBUS_SESSION_BUS_ADDRESS");
        }
      }
    }
    if (d->ses_bus && !d->ses_bus_claimed) {
      int nr = sd_bus_request_name(d->ses_bus, "org.freedesktop.secrets",
                                   SD_BUS_NAME_ALLOW_REPLACEMENT | SD_BUS_NAME_REPLACE_EXISTING);
      if (nr >= 0) {
        d->ses_bus_claimed = true;
        d->last_claim_warn_rc = 0;
        d->last_claim_warn = (struct timespec){0};
        fprintf(stderr, "[waykeyd] Claimed org.freedesktop.secrets on user session bus\n");
      } else {
        /* REPLACE_EXISTING is denied when the current owner did not set
         * ALLOW_REPLACEMENT, so a claim can fail indefinitely while some
         * other daemon (e.g. a leftover gnome-keyring) holds the name.
         * Retries happen every ~2s; warn immediately on the first failure
         * or when the error changes, then at most once a minute. */
        long warn_elapsed_ms = (now.tv_sec - d->last_claim_warn.tv_sec) * 1000L +
                               (now.tv_nsec - d->last_claim_warn.tv_nsec) / 1000000L;
        if (nr != d->last_claim_warn_rc || warn_elapsed_ms >= 60000L) {
          fprintf(stderr,
                  "[waykeyd:warn] Could not claim org.freedesktop.secrets (rc=%d: %s); "
                  "retrying — another owner may hold the name without ALLOW_REPLACEMENT\n",
                  nr, strerror(-nr));
          d->last_claim_warn = now;
          d->last_claim_warn_rc = nr;
        }
      }
    }
  }
}

static bool init_ctrl_socket(WaykeyDaemon *d) {
  d->ctrl_fd = -1;
  if (!waykey_get_control_socket_path(getuid(), d->ctrl_sock_path, sizeof(d->ctrl_sock_path))) {
    return false;
  }
  char dir[256];
  snprintf(dir, sizeof(dir), "%s", d->ctrl_sock_path);
  char *slash = strrchr(dir, '/');
  if (!slash) return false;
  *slash = '\0';
  if (!waykey_ensure_private_dir(dir, getuid())) return false;

  unlink(d->ctrl_sock_path);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;

  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  size_t sp_len = strlen(d->ctrl_sock_path);
  if (sp_len >= sizeof(addr.sun_path)) {
    close(fd);
    return false;
  }
  memcpy(addr.sun_path, d->ctrl_sock_path, sp_len + 1);

  mode_t old_mask = umask(0177);
  int br = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
  umask(old_mask);
  if (br != 0) {
    close(fd);
    return false;
  }
  (void)chmod(d->ctrl_sock_path, 0600);
  if (listen(fd, 16) != 0) {
    close(fd);
    unlink(d->ctrl_sock_path);
    return false;
  }
  d->ctrl_fd = fd;
  return true;
}

/* ------------------------------------------------------------------ *
 * Main Daemon Lifecycle
 * ------------------------------------------------------------------ */

int main(int argc, char **argv) {
  bool daemonize = false;
  bool enable_polkit = true;
  bool enable_secrets = true;
  bool enable_ctrl = true;
  const char *policy_override = NULL;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--daemon") == 0 || strcmp(argv[i], "-d") == 0) {
      daemonize = true;
    } else if (strcmp(argv[i], "--no-polkit") == 0) {
      enable_polkit = false;
    } else if (strcmp(argv[i], "--no-secrets") == 0) {
      enable_secrets = false;
    } else if (strcmp(argv[i], "--no-ctrl") == 0) {
      enable_ctrl = false;
    } else if (strcmp(argv[i], "--policy") == 0 && i + 1 < argc) {
      policy_override = argv[++i];
    } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      printf("Usage: waykeyd [--daemon] [--no-polkit] [--no-secrets] [--no-ctrl] [--policy PATH]\n"
             "Unified ModernWM Polkit authentication agent and Secret Service daemon.\n");
      return 0;
    }
  }

  /* Prevent ptrace reads & core dumps while holding unlocked keys or PAM passphrases */
  (void)prctl(PR_SET_DUMPABLE, 0);

  if (daemonize) {
    pid_t pid = fork();
    if (pid < 0) return 1;
    if (pid > 0) return 0;
    setsid();
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      close(devnull);
    }
  }

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_signal;
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  signal(SIGPIPE, SIG_IGN);

  WaykeyDaemon d;
  memset(&d, 0, sizeof(d));
  d.ctrl_fd = -1;
  d.helper_in_fd = -1;
  d.helper_out_fd = -1;
  d.enable_polkit = enable_polkit;
  d.enable_secrets = enable_secrets;

  /* 1. Policy engine (optional JSON guard) */
  d.policy = waykey_policy_new();
  char policy_path[512] = "";
  if (policy_override && policy_override[0]) {
    snprintf(policy_path, sizeof(policy_path), "%s", policy_override);
  } else {
    (void)waykey_get_policy_path(policy_path, sizeof(policy_path));
  }
  if (policy_path[0]) {
    char perr[160] = "";
    if (waykey_policy_load_file(d.policy, policy_path, perr, sizeof(perr))) {
      fprintf(stderr, "[waykeyd] Loaded %zu policy guard rules from %s\n",
              waykey_policy_rule_count(d.policy), policy_path);
    } else {
      fprintf(stderr, "[waykeyd:warn] Ignoring policy %s: %s\n", policy_path, perr);
    }
  }

  /* 2. Vault initialization */
  char vault_dir[512];
  if (waykey_get_vault_dir(vault_dir, sizeof(vault_dir))) {
    d.login_vault = waykey_vault_new(vault_dir, "login", "Login");
  }

  /* 3. Local 0600 control socket. A per-session auxiliary Polkit agent
   * (--no-ctrl) leaves the per-user socket with the daemon that already
   * owns it, so it cannot steal the unlocked-vault state from that daemon. */
  if (!enable_ctrl) {
    fprintf(stderr, "[waykeyd] Control socket disabled (--no-ctrl)\n");
  } else if (!init_ctrl_socket(&d)) {
    fprintf(stderr, "[waykeyd:warn] Could not bind control socket %s\n", d.ctrl_sock_path);
  } else {
    fprintf(stderr, "[waykeyd] Listening on control socket %s\n", d.ctrl_sock_path);
  }

  /* 4 & 5. Connect system bus (Polkit) and user session bus (Secret Service) */
  ensure_buses(&d, true);

  /* 6. Unified zero-busy-wait poll() event loop */
  while (g_running) {
    /* Reap all exited helper children so no zombies accumulate */
    int st = 0;
    pid_t rpid;
    while ((rpid = waitpid(-1, &st, WNOHANG)) > 0) {
      if (rpid == d.helper_pid) d.helper_pid = 0;
    }

    ensure_buses(&d, false);

    if (d.sys_bus) {
      int pr;
      while ((pr = sd_bus_process(d.sys_bus, NULL)) > 0) {}
      if (pr < 0 || !sd_bus_is_open(d.sys_bus)) {
        sd_bus_flush_close_unref(d.sys_bus);
        d.sys_bus = NULL;
        d.polkit_registered = false;
      }
    }
    if (d.ses_bus) {
      int pr;
      while ((pr = sd_bus_process(d.ses_bus, NULL)) > 0) {}
      if (pr < 0 || !sd_bus_is_open(d.ses_bus)) {
        sd_bus_flush_close_unref(d.ses_bus);
        d.ses_bus = NULL;
        d.ses_bus_claimed = false;
      }
    }
    if (d.ui) {
      waykey_ui_flush(d.ui);
    }

    struct pollfd pfds[5];
    int nfds = 0;
    int idx_sys = -1, idx_ses = -1, idx_ctrl = -1, idx_ui = -1, idx_helper = -1;

    if (d.sys_bus) {
      int fd = sd_bus_get_fd(d.sys_bus);
      if (fd >= 0) {
        idx_sys = nfds;
        pfds[nfds++] = (struct pollfd){.fd = fd, .events = (short)sd_bus_get_events(d.sys_bus)};
      }
    }
    if (d.ses_bus) {
      int fd = sd_bus_get_fd(d.ses_bus);
      if (fd >= 0) {
        idx_ses = nfds;
        pfds[nfds++] = (struct pollfd){.fd = fd, .events = (short)sd_bus_get_events(d.ses_bus)};
      }
    }
    if (d.ctrl_fd >= 0) {
      idx_ctrl = nfds;
      pfds[nfds++] = (struct pollfd){.fd = d.ctrl_fd, .events = POLLIN};
    }
    if (d.ui) {
      int fd = waykey_ui_get_fd(d.ui);
      if (fd >= 0) {
        idx_ui = nfds;
        pfds[nfds++] = (struct pollfd){.fd = fd, .events = POLLIN};
      }
    }
    if (d.helper_out_fd >= 0) {
      idx_helper = nfds;
      pfds[nfds++] = (struct pollfd){.fd = d.helper_out_fd, .events = POLLIN};
    }

    int pr = poll(pfds, (nfds_t)nfds, 500);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }

    if (idx_ctrl >= 0 && (pfds[idx_ctrl].revents & POLLIN)) {
      int cfd = accept4(d.ctrl_fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (cfd >= 0) handle_ctrl_client(&d, cfd);
    }
    if (idx_helper >= 0 && (pfds[idx_helper].revents & (POLLIN | POLLHUP))) {
      drain_polkit_helper(&d);
    }
    if (idx_ui >= 0 && d.ui && (pfds[idx_ui].revents & (POLLIN | POLLERR | POLLHUP))) {
      if (!waykey_ui_dispatch(d.ui)) {
        finish_active_prompt(&d, false, true);
        activate_next_prompt(&d);
      } else {
        process_ui_events(&d);
      }
    }
    (void)idx_sys;
    (void)idx_ses;
  }

  /* Clean shutdown: cancel pending prompts, unregister Polkit, zeroize all keys */
  finish_active_prompt(&d, false, true);
  while (d.queue_count > 0) {
    d.active = d.queue[0];
    memmove(&d.queue[0], &d.queue[1], (size_t)(d.queue_count - 1) * sizeof(QueuedPrompt));
    d.queue_count--;
    d.has_active = true;
    finish_active_prompt(&d, false, true);
  }
  for (int i = 0; i < WAYKEY_MAX_PENDING_PR; i++) {
    clear_pending_prompt(&d.pending_prompts[i]);
  }
  unregister_polkit_agent(&d);

  for (int i = 0; i < WAYKEY_MAX_SESSIONS; i++) {
    waykey_secure_zero(d.sessions[i].aes_key, sizeof(d.sessions[i].aes_key));
  }
  if (d.ses_bus) sd_bus_unref(d.ses_bus);
  if (d.sys_bus) sd_bus_unref(d.sys_bus);
  if (d.ctrl_fd >= 0) {
    close(d.ctrl_fd);
    unlink(d.ctrl_sock_path);
  }
  waykey_vault_free(d.login_vault);
  waykey_policy_free(d.policy);
  return 0;
}
