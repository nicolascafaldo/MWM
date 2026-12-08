#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif

#include "mwm_sandbox_policy.h"
#include "modernwm-common.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

MwmSandboxMode mwm_sandbox_parse_mode(const char *str) {
  /* Fail closed: only explicit recognised values map to a real mode.
   * NULL/empty/garbage is UNKNOWN, never silently OFF. */
  if (!str || !str[0]) return MWM_SANDBOX_UNKNOWN;
  if (strcasecmp(str, "ephemeral") == 0 || strcasecmp(str, "tmp") == 0 ||
      strcasecmp(str, "disposable") == 0 || strcasecmp(str, "on") == 0 ||
      strcasecmp(str, "true") == 0 || strcmp(str, "1") == 0) {
    return MWM_SANDBOX_EPHEMERAL;
  }
  if (strcasecmp(str, "persistent") == 0 || strcasecmp(str, "vault") == 0) {
    return MWM_SANDBOX_PERSISTENT;
  }
  if (strcasecmp(str, "off") == 0 || strcasecmp(str, "false") == 0 ||
      strcmp(str, "0") == 0 || strcasecmp(str, "no") == 0 ||
      strcasecmp(str, "disabled") == 0) {
    return MWM_SANDBOX_OFF;
  }
  return MWM_SANDBOX_UNKNOWN;
}

const char *mwm_sandbox_mode_str(MwmSandboxMode mode) {
  switch (mode) {
    case MWM_SANDBOX_EPHEMERAL:  return "ephemeral";
    case MWM_SANDBOX_PERSISTENT: return "persistent";
    case MWM_SANDBOX_OFF:        return "off";
    case MWM_SANDBOX_UNKNOWN:    return "unknown";
  }
  return "off";
}

MwmSandboxClipboard mwm_sandbox_parse_clipboard(const char *str) {
  if (!str || !str[0]) return MWM_CLIP_ISOLATED;
  if (strcasecmp(str, "oneway") == 0 || strcasecmp(str, "one-way") == 0 ||
      strcasecmp(str, "oneway-paste") == 0) {
    return MWM_CLIP_ONEWAY_PASTE;
  }
  if (strcasecmp(str, "shared") == 0) {
    return MWM_CLIP_SHARED;
  }
  return MWM_CLIP_ISOLATED;
}

const char *mwm_sandbox_clipboard_str(MwmSandboxClipboard clip) {
  switch (clip) {
    case MWM_CLIP_ISOLATED:     return "isolated";
    case MWM_CLIP_ONEWAY_PASTE: return "oneway-paste";
    case MWM_CLIP_SHARED:       return "shared";
    case MWM_CLIP_UNKNOWN:      return "unknown";
  }
  return "isolated";
}

void mwm_sandbox_policy_init(MwmSandboxPolicy *pol, int workspace_idx, MwmSandboxMode mode) {
  if (!pol) return;
  memset(pol, 0, sizeof(*pol));
  pol->workspace_idx = workspace_idx;
  pol->mode = mode;
  pol->clipboard = MWM_CLIP_ISOLATED;
  pol->net_enabled = false;
  pol->gpu_enabled = false;
  pol->audio_enabled = false;
}

static bool has_path_traversal(const char *path) {
  if (!path) return true;
  const char *p = path;
  while (*p) {
    if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || p[2] == '\0') &&
        (p == path || p[-1] == '/')) {
      return true;
    }
    p++;
  }
  return false;
}

static bool path_equals_trimmed(const char *path, const char *target) {
  if (!path || !target || !target[0]) return false;
  size_t plen = strlen(path);
  while (plen > 1 && path[plen - 1] == '/') plen--;
  size_t tlen = strlen(target);
  while (tlen > 1 && target[tlen - 1] == '/') tlen--;
  return plen == tlen && memcmp(path, target, plen) == 0;
}

static size_t trimmed_len(const char *path) {
  size_t len = strlen(path);
  while (len > 1 && path[len - 1] == '/') len--;
  return len;
}

/* True iff path is strictly below base (component-boundary prefix match). */
static bool path_is_strict_under(const char *path, const char *base) {
  if (!path || !base || base[0] != '/') return false;
  size_t blen = trimmed_len(base);
  if (strlen(path) <= blen) return false;
  return strncmp(path, base, blen) == 0 && path[blen] == '/';
}

/* True iff path equals base or lies below it. */
static bool path_is_at_or_under(const char *path, const char *base) {
  return path_equals_trimmed(path, base) || path_is_strict_under(path, base);
}

/*
 * Canonicalise an absolute path: realpath() where the path (or its nearest
 * existing ancestor) exists; for a not-yet-existing leaf chain, realpath()
 * the longest existing ancestor and re-append the remaining components
 * lexically (nonexistent components cannot be symlinks). Callers reject
 * ".." components before calling, so the re-appended suffix cannot escape.
 */
static bool canonicalise_path(const char *path, char *out, size_t cap) {
  if (!path || path[0] != '/' || !out || cap < 2) return false;
  out[0] = '\0';
  char resolved[PATH_MAX];
  if (realpath(path, resolved)) {
    if (strlen(resolved) >= cap) return false;
    modernwm_safe_copy(out, cap, resolved);
    return true;
  }
  char work[PATH_MAX];
  size_t wlen = strlen(path);
  if (wlen == 0 || wlen >= sizeof(work)) return false;
  memcpy(work, path, wlen + 1);
  while (wlen > 1 && work[wlen - 1] == '/') work[--wlen] = '\0';
  /* Collapse duplicate slashes (e.g. HOME with a trailing slash yields
   * "<home>//.local/state/..."); realpath() output never contains any,
   * and a retained "//" would defeat later prefix matching. */
  {
    char *d = work;
    for (char *s = work; *s; s++) {
      if (*s == '/' && d > work && d[-1] == '/') continue;
      *d++ = *s;
    }
    *d = '\0';
    wlen = strlen(work);
  }
  char suffix[PATH_MAX];
  suffix[0] = '\0';
  for (;;) {
    if (realpath(work, resolved)) break;
    char *slash = strrchr(work, '/');
    if (!slash) return false;
    char merged[PATH_MAX];
    int mn = snprintf(merged, sizeof(merged), "%s%s", slash, suffix);
    if (mn <= 0 || (size_t)mn >= sizeof(merged)) return false;
    modernwm_safe_copy(suffix, sizeof(suffix), merged);
    if (slash == work) {
      work[1] = '\0';
    } else {
      *slash = '\0';
    }
  }
  size_t rlen = strlen(resolved);
  while (rlen > 1 && resolved[rlen - 1] == '/') resolved[--rlen] = '\0';
  int nw;
  if (rlen == 1 && resolved[0] == '/') {
    nw = snprintf(out, cap, "%s", suffix); /* suffix already starts with '/' */
  } else {
    nw = snprintf(out, cap, "%s%s", resolved, suffix);
  }
  return nw > 0 && (size_t)nw < cap;
}

/* Canonical <state>/sandboxes base (XDG_STATE_HOME/modernwm/sandboxes, or
 * ~/.local/state/modernwm/sandboxes via modernwm_get_state_dir()). */
static bool canonical_sandboxes_base(char *out, size_t cap) {
  char state[512];
  modernwm_get_state_dir(state, sizeof(state));
  if (!state[0] || state[0] != '/') return false;
  char raw[640];
  int nw = snprintf(raw, sizeof(raw), "%s/sandboxes", state);
  if (nw <= 0 || (size_t)nw >= sizeof(raw)) return false;
  return canonicalise_path(raw, out, cap);
}

/* Parse a compositor per-workspace socket basename:
 * modernwm-sb-ws<N>[-<pid>].sock or modernwm-sb-<N>[-<pid>].sock. */
static bool parse_sb_socket_name(const char *leaf, int *ws_num_1based) {
  const char *prefix = "modernwm-sb-";
  size_t plen = strlen(prefix);
  if (!leaf || strncmp(leaf, prefix, plen) != 0) return false;
  const char *p = leaf + plen;
  if (strncmp(p, "ws", 2) == 0) p += 2;
  if (*p < '0' || *p > '9') return false;
  long num = 0;
  while (*p >= '0' && *p <= '9') {
    num = num * 10 + (*p - '0');
    if (num > 1000000) return false;
    p++;
  }
  if (*p == '-') {
    p++;
    if (*p < '0' || *p > '9') return false;
    while (*p >= '0' && *p <= '9') p++;
  }
  if (strcmp(p, ".sock") != 0) return false;
  if (ws_num_1based) *ws_num_1based = (int)num;
  return true;
}

/*
 * Allow-list for the sandbox Wayland socket (canonical paths): only the
 * per-workspace socket for this workspace, or the in-vault wayland-0
 * fallback planted by its own vault. Never the sandboxes base/state dir,
 * an ancestor of the vault, or another workspace's socket.
 */
static bool sandbox_socket_allowed(const char *canon_sock, const char *canon_vault,
                                   const char *canon_base, int workspace_idx) {
  if (path_equals_trimmed(canon_sock, canon_base)) return false;
  /* State dir is the parent of the sandboxes base. */
  {
    char base_copy[1024];
    if (strlen(canon_base) < sizeof(base_copy)) {
      modernwm_safe_copy(base_copy, sizeof(base_copy), canon_base);
      char *slash = strrchr(base_copy, '/');
      if (slash && slash != base_copy) {
        *slash = '\0';
        if (path_equals_trimmed(canon_sock, base_copy)) return false;
      }
    }
  }
  /* A socket equal to, or an ancestor directory of, the vault would grant
   * RW over the vault (and potentially sibling vaults). */
  if (path_is_at_or_under(canon_vault, canon_sock)) return false;
  const char *leaf = strrchr(canon_sock, '/');
  leaf = leaf ? leaf + 1 : canon_sock;
  if (strcmp(leaf, "wayland-0") == 0) {
    const char *slash = strrchr(canon_sock, '/');
    if (!slash) return false;
    if (slash == canon_sock) return path_equals_trimmed("/", canon_vault);
    char parent[1024];
    size_t plen = (size_t)(slash - canon_sock);
    if (plen >= sizeof(parent)) return false;
    memcpy(parent, canon_sock, plen);
    parent[plen] = '\0';
    return path_equals_trimmed(parent, canon_vault);
  }
  int ws_num = 0;
  if (!parse_sb_socket_name(leaf, &ws_num)) return false;
  return ws_num == workspace_idx + 1;
}

static bool is_forbidden_runtime_entry(const char *rest) {
  if (!rest || rest[0] != '/') return false;
  if (strcmp(rest, "/bus") == 0 ||
      strncmp(rest, "/wayland-", 9) == 0 ||
      strncmp(rest, "/pipewire-", 10) == 0 ||
      strcmp(rest, "/pulse") == 0 || strncmp(rest, "/pulse/", 7) == 0 ||
      strcmp(rest, "/at-spi") == 0 || strncmp(rest, "/at-spi/", 8) == 0 ||
      strncmp(rest, "/at-spi-", 8) == 0 ||
      strcmp(rest, "/keyring") == 0 || strncmp(rest, "/keyring/", 9) == 0 ||
      strcmp(rest, "/systemd/private") == 0 ||
      strncmp(rest, "/systemd/private/", 17) == 0 ||
      strcmp(rest, "/gnupg") == 0 || strncmp(rest, "/gnupg/", 7) == 0 ||
      strncmp(rest, "/S.gpg-agent", 12) == 0 ||
      strcmp(rest, "/kwallet.socket") == 0 ||
      strncmp(rest, "/kwallet", 8) == 0 ||
      strcmp(rest, "/ssh-agent.socket") == 0 ||
      strncmp(rest, "/ssh-agent", 10) == 0 ||
      strncmp(rest, "/ssh-", 5) == 0) {
    return true;
  }
  return false;
}

static bool is_host_runtime_socket(const char *path, const char *base_dir) {
  if (!base_dir || base_dir[0] != '/') return false;
  size_t blen = strlen(base_dir);
  while (blen > 1 && base_dir[blen - 1] == '/') blen--;
  if (strncmp(path, base_dir, blen) != 0) return false;
  const char *rest = path + blen;
  if (rest[0] == '\0' || (rest[0] == '/' && rest[1] == '\0')) return true;
  return is_forbidden_runtime_entry(rest);
}

static bool is_forbidden_host_path_lexical(const char *path) {
  if (!path || path[0] != '/') return true;
  if (has_path_traversal(path)) return true;

  static const char *const k_forbidden_roots[] = {
      "/",
      "/usr",
      "/etc",
      "/bin",
      "/lib",
      "/lib64",
      "/sbin",
      "/var",
      "/proc",
      "/sys",
      "/dev",
      "/root",
      "/home",
      "/run",
      NULL,
  };
  for (int i = 0; k_forbidden_roots[i] != NULL; i++) {
    if (path_equals_trimmed(path, k_forbidden_roots[i])) return true;
  }
  if (strncmp(path, "/root/", 6) == 0) return true;

  /* Block real $HOME itself (and non-sandbox paths directly matching $XDG_RUNTIME_DIR).
   * Use resolve_home_dir() so the passwd fallback applies when HOME is
   * unset/empty (common under systemd services). */
  char home_buf[512];
  const char *home = NULL;
  if (resolve_home_dir(home_buf, sizeof(home_buf)) && home_buf[0] == '/') {
    home = home_buf;
  }
  if (home && path_equals_trimmed(path, home)) {
    return true;
  }
  const char *xrd = getenv("XDG_RUNTIME_DIR");
  if (xrd && xrd[0] == '/' && is_host_runtime_socket(path, xrd)) {
    return true;
  }
  if (strncmp(path, "/run/user/", 10) == 0) {
    const char *uid_end = strchr(path + 10, '/');
    if (!uid_end || uid_end[1] == '\0') return true;
    if (is_forbidden_runtime_entry(uid_end)) {
      return true;
    }
  }

  static const char *const k_forbidden_fragments[] = {
      "/.ssh",
      "/.gnupg",
      "/.aws",
      "/.kube",
      "/.config/modernwm",
      "/modernwm-ipc.sock",
      "/.local/share/keyrings",
      "/.local/share/modernwm/keyring",
      "/waykey/control.sock",
      "/waykey",
      "/systemd/private",
      "/gnupg",
      "/ssh-agent.socket",
      "/kwallet.socket",
      "/etc/shadow",
      "/etc/gshadow",
      "/proc/kcore",
      NULL,
  };
  for (int i = 0; k_forbidden_fragments[i] != NULL; i++) {
    size_t flen = strlen(k_forbidden_fragments[i]);
    const char *hit = path;
    while ((hit = strstr(hit, k_forbidden_fragments[i])) != NULL) {
      if (hit[flen] == '\0' || hit[flen] == '/') {
        return true;
      }
      hit += flen;
    }
  }
  /* Also block PID-suffixed compositor IPC sockets (e.g. modernwm-ipc-<pid>.sock) */
  const char *ipc_hit = path;
  while ((ipc_hit = strstr(ipc_hit, "/modernwm-ipc")) != NULL) {
    char next = ipc_hit[13];
    if (next == '\0' || next == '/' || next == '-' || next == '.') {
      return true;
    }
    ipc_hit += 13;
  }
  return false;
}

bool mwm_sandbox_is_forbidden_host_path(const char *path) {
  if (!path || path[0] != '/' || has_path_traversal(path)) return true;
  if (is_forbidden_host_path_lexical(path)) return true;
  /* Symlink components must not redirect a benign-looking path onto a
   * forbidden target; validate the canonical form too. */
  char canon[1024];
  if (!canonicalise_path(path, canon, sizeof(canon))) return true;
  return is_forbidden_host_path_lexical(canon);
}

MwmErr mwm_sandbox_policy_validate(const MwmSandboxPolicy *pol) {
  if (!pol) return MWM_ERR_INVALID_ARG;
  if (pol->workspace_idx < 0 || pol->workspace_idx >= MODERNWM_MAX_WORKSPACES) {
    return MWM_ERR_BOUNDS;
  }
  /* Enum range validation (rejects UNKNOWN and any out-of-range cast). */
  if ((int)pol->mode < (int)MWM_SANDBOX_OFF || (int)pol->mode > (int)MWM_SANDBOX_PERSISTENT) {
    return MWM_ERR_INVALID_ARG;
  }
  if ((int)pol->clipboard < (int)MWM_CLIP_ISOLATED ||
      (int)pol->clipboard > (int)MWM_CLIP_SHARED) {
    return MWM_ERR_INVALID_ARG;
  }
  if (pol->mode == MWM_SANDBOX_OFF) return MWM_OK;

  if (pol->vault_dir[0] != '/') return MWM_ERR_SANDBOX;
  if (strcmp(pol->vault_dir, "/") == 0) return MWM_ERR_SANDBOX;
  if (strlen(pol->vault_dir) >= sizeof(((MwmLandlockRule *)0)->path)) return MWM_ERR_BOUNDS;
  if (has_path_traversal(pol->vault_dir)) return MWM_ERR_SANDBOX;
  if (is_forbidden_host_path_lexical(pol->vault_dir)) return MWM_ERR_SANDBOX;

  /* Canonicalise before validating so symlink components cannot redirect
   * the vault onto a forbidden or non-sandbox target. */
  char canon_vault[1024];
  if (!canonicalise_path(pol->vault_dir, canon_vault, sizeof(canon_vault))) {
    return MWM_ERR_SANDBOX;
  }
  if (is_forbidden_host_path_lexical(canon_vault)) return MWM_ERR_SANDBOX;

  /* Allow-list: the vault must be this workspace's own vault directory
   * (or a descendant of it) under the canonical sandboxes base, in the
   * sub-directory matching the mode. This replaces the old exact-root
   * deny-list, which let arbitrary descendants such as /etc/cron.d/x or
   * another user's home through with RW rules. */
  char canon_base[1024];
  if (!canonical_sandboxes_base(canon_base, sizeof(canon_base))) {
    return MWM_ERR_SANDBOX;
  }
  const char *sub = (pol->mode == MWM_SANDBOX_EPHEMERAL) ? "ephemeral" : "vaults";
  char expected[1024];
  int enw;
  if (strcmp(canon_base, "/") == 0) {
    enw = snprintf(expected, sizeof(expected), "/sandboxes/%s/ws-%d", sub,
                   pol->workspace_idx + 1);
  } else {
    enw = snprintf(expected, sizeof(expected), "%s/%s/ws-%d", canon_base, sub,
                   pol->workspace_idx + 1);
  }
  if (enw <= 0 || (size_t)enw >= sizeof(expected)) return MWM_ERR_SANDBOX;
  if (!path_is_at_or_under(canon_vault, expected)) return MWM_ERR_SANDBOX;

  if (pol->wayland_socket[0] != '\0') {
    if (pol->wayland_socket[0] != '/' || has_path_traversal(pol->wayland_socket)) {
      return MWM_ERR_SANDBOX;
    }
    if (strlen(pol->wayland_socket) >= sizeof(((MwmLandlockRule *)0)->path)) {
      return MWM_ERR_BOUNDS;
    }
    if (is_forbidden_host_path_lexical(pol->wayland_socket)) return MWM_ERR_SANDBOX;
    char canon_sock[1024];
    if (!canonicalise_path(pol->wayland_socket, canon_sock, sizeof(canon_sock))) {
      return MWM_ERR_SANDBOX;
    }
    if (is_forbidden_host_path_lexical(canon_sock)) return MWM_ERR_SANDBOX;
    if (!sandbox_socket_allowed(canon_sock, canon_vault, canon_base,
                                pol->workspace_idx)) {
      return MWM_ERR_SANDBOX;
    }
  }
  return MWM_OK;
}

static bool push_rule(MwmLandlockRule *rules, int *count, int max_rules,
                      const char *path, bool rw) {
  if (!path || !path[0] || *count >= max_rules) return false;
  if (strlen(path) >= sizeof(rules[*count].path)) return false;
  modernwm_safe_copy(rules[*count].path, sizeof(rules[*count].path), path);
  rules[*count].read_write = rw;
  (*count)++;
  return true;
}

int mwm_sandbox_pick_render_node(char *out, size_t cap) {
  if (!out || cap < strlen("/dev/dri/renderD128") + 1) return -1;
  out[0] = '\0';
  int best = -1;
  DIR *d = opendir("/dev/dri");
  if (d) {
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
      const char *p = de->d_name;
      if (strncmp(p, "renderD", 7) != 0) continue;
      p += 7;
      if (!*p) continue;
      long num = 0;
      bool ok = true;
      for (const char *q = p; *q; q++) {
        if (*q < '0' || *q > '9') { ok = false; break; }
        num = num * 10 + (*q - '0');
        if (num > 1000000) { ok = false; break; }
      }
      if (!ok) continue;
      char full[64];
      int nw = snprintf(full, sizeof(full), "/dev/dri/%s", de->d_name);
      if (nw <= 0 || (size_t)nw >= sizeof(full)) continue;
      struct stat st;
      if (stat(full, &st) != 0 || !S_ISCHR(st.st_mode)) continue;
      if (best < 0 || num < best) best = (int)num;
    }
    closedir(d);
  }
  if (best >= 0) {
    int nw = snprintf(out, cap, "/dev/dri/renderD%d", best);
    if (nw <= 0 || (size_t)nw >= cap) return -1;
    return 1;
  }
  modernwm_safe_copy(out, cap, "/dev/dri/renderD128");
  return 0;
}

int mwm_sandbox_build_fs_rules(const MwmSandboxPolicy *pol, MwmLandlockRule *rules, int max_rules) {
  if (!pol || !rules || max_rules < 12) return -1;
  if (mwm_sandbox_policy_validate(pol) != MWM_OK) return -1;
  if (pol->mode == MWM_SANDBOX_OFF) return 0;

  int needed = 12 + (pol->net_enabled ? 2 : 0) + (pol->gpu_enabled ? 1 : 0) +
               (pol->audio_enabled ? 1 : 0) + (pol->wayland_socket[0] != '\0' ? 1 : 0);
  if (max_rules < needed) return -1;

  int n = 0;
  /* Minimal read-only OS runtime */
  if (!push_rule(rules, &n, max_rules, "/usr", false)) return -1;
  if (!push_rule(rules, &n, max_rules, "/lib", false)) return -1;
  if (!push_rule(rules, &n, max_rules, "/lib64", false)) return -1;
  if (!push_rule(rules, &n, max_rules, "/bin", false)) return -1;
  if (!push_rule(rules, &n, max_rules, "/etc/ld.so.cache", false)) return -1;
  if (!push_rule(rules, &n, max_rules, "/etc/fonts", false)) return -1;
  if (!push_rule(rules, &n, max_rules, "/etc/ssl", false)) return -1;
  if (!push_rule(rules, &n, max_rules, "/etc/pki", false)) return -1;
  if (pol->net_enabled) {
    if (!push_rule(rules, &n, max_rules, "/etc/resolv.conf", false)) return -1;
    if (!push_rule(rules, &n, max_rules, "/etc/hosts", false)) return -1;
  }
  if (pol->gpu_enabled) {
    /* Only the selected render node, RW — never the whole /dev/dri tree
     * (which would also expose card* modesetting nodes and other GPUs). */
    char gpu_node[64];
    if (mwm_sandbox_pick_render_node(gpu_node, sizeof(gpu_node)) < 0) return -1;
    if (!push_rule(rules, &n, max_rules, gpu_node, true)) return -1;
  }
  if (pol->audio_enabled) {
    if (!push_rule(rules, &n, max_rules, "/dev/snd", true)) return -1;
  }
  if (!push_rule(rules, &n, max_rules, "/dev/null", true)) return -1;
  if (!push_rule(rules, &n, max_rules, "/dev/zero", true)) return -1;
  if (!push_rule(rules, &n, max_rules, "/dev/urandom", false)) return -1;
  if (!push_rule(rules, &n, max_rules, pol->vault_dir, true)) return -1;
  if (pol->wayland_socket[0] != '\0') {
    if (!push_rule(rules, &n, max_rules, pol->wayland_socket, true)) return -1;
  }
  return n;
}

MwmErr mwm_sandbox_resolve_vault_dir(const char *base_state_dir, int workspace_idx,
                                     MwmSandboxMode mode, char *out, size_t cap) {
  if (!out || cap < 32) return MWM_ERR_INVALID_ARG;
  if (workspace_idx < 0 || workspace_idx >= MODERNWM_MAX_WORKSPACES) return MWM_ERR_BOUNDS;
  if (mode == MWM_SANDBOX_OFF) {
    out[0] = '\0';
    return MWM_OK;
  }
  /* Fail closed: never treat UNKNOWN/out-of-range as persistent. */
  if (mode != MWM_SANDBOX_EPHEMERAL && mode != MWM_SANDBOX_PERSISTENT) {
    return MWM_ERR_INVALID_ARG;
  }
  char state_root[384];
  if (base_state_dir && base_state_dir[0] == '/') {
    if (has_path_traversal(base_state_dir)) return MWM_ERR_SANDBOX;
    modernwm_safe_copy(state_root, sizeof(state_root), base_state_dir);
  } else {
    modernwm_get_state_dir(state_root, sizeof(state_root));
  }
  const char *sub = (mode == MWM_SANDBOX_EPHEMERAL) ? "ephemeral" : "vaults";
  int nw = snprintf(out, cap, "%s/sandboxes/%s/ws-%d", state_root, sub, workspace_idx + 1);
  if (nw <= 0 || (size_t)nw >= cap) return MWM_ERR_BOUNDS;
  return MWM_OK;
}

static MwmErr wipe_dir_fd(int dirfd, int depth) {
  if (depth > 32) return MWM_ERR_BOUNDS;
  int dup_fd = dup(dirfd);
  if (dup_fd < 0) return MWM_ERR_IO;
  DIR *d = fdopendir(dup_fd);
  if (!d) {
    close(dup_fd);
    return MWM_ERR_IO;
  }

  MwmErr status = MWM_OK;
  struct dirent *de;
  while ((de = readdir(d)) != NULL) {
    if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
    struct stat st;
    if (fstatat(dirfd, de->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
      status = MWM_ERR_IO;
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      int sub = openat(dirfd, de->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (sub >= 0) {
        MwmErr sub_err = wipe_dir_fd(sub, depth + 1);
        close(sub);
        if (sub_err != MWM_OK) status = sub_err;
      } else if (errno != ENOENT) {
        status = MWM_ERR_IO;
      }
      if (unlinkat(dirfd, de->d_name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
        status = MWM_ERR_IO;
      }
    } else {
      if (unlinkat(dirfd, de->d_name, 0) != 0 && errno != ENOENT) {
        status = MWM_ERR_IO;
      }
    }
  }
  closedir(d);
  return status;
}

MwmErr mwm_sandbox_wipe_vault_dir(const char *vault_dir) {
  if (!vault_dir || vault_dir[0] != '/' || strcmp(vault_dir, "/") == 0) {
    return MWM_ERR_SANDBOX;
  }
  if (has_path_traversal(vault_dir)) return MWM_ERR_SANDBOX;
  if (is_forbidden_host_path_lexical(vault_dir)) return MWM_ERR_SANDBOX;

  /* Canonicalise, then prefix-match against the canonical sandboxes base
   * (replaces the old "/sandboxes/" substring anchor, which any path such
   * as /srv/production/sandboxes/data satisfied). */
  char canon[1024];
  if (!canonicalise_path(vault_dir, canon, sizeof(canon))) {
    return MWM_ERR_SANDBOX;
  }
  if (is_forbidden_host_path_lexical(canon)) return MWM_ERR_SANDBOX;
  char canon_base[1024];
  if (!canonical_sandboxes_base(canon_base, sizeof(canon_base))) {
    return MWM_ERR_SANDBOX;
  }
  if (!path_is_strict_under(canon, canon_base)) return MWM_ERR_SANDBOX;
  /* Require at least <base>/<subdir>/<leaf>: never wipe the base itself
   * or a whole mode sub-directory (e.g. .../sandboxes/ephemeral). */
  {
    const char *rel = canon + trimmed_len(canon_base);
    int depth = 0;
    for (const char *p = rel; *p; p++) {
      if (p[0] == '/' && p[1] != '\0' && p[1] != '/') depth++;
    }
    if (depth < 2) return MWM_ERR_SANDBOX;
  }

  /* Split canonical path into parent + leaf and operate relative to the
   * parent dirfd only: openat(O_NOFOLLOW) the leaf, and unlinkat() it via
   * the parent fd instead of re-resolving the full pathname with rmdir(). */
  char parent[1024];
  const char *slash = strrchr(canon, '/');
  if (!slash || slash == canon || !slash[1]) return MWM_ERR_SANDBOX;
  const char *leaf = slash + 1;
  if (strcmp(leaf, ".") == 0 || strcmp(leaf, "..") == 0) return MWM_ERR_SANDBOX;
  {
    size_t plen = (size_t)(slash - canon);
    if (plen >= sizeof(parent)) return MWM_ERR_SANDBOX;
    memcpy(parent, canon, plen);
    parent[plen] = '\0';
  }
  int pfd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (pfd < 0) {
    return (errno == ENOENT) ? MWM_OK : MWM_ERR_IO;
  }
  int fd = openat(pfd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    int saved_errno = errno;
    close(pfd);
    return (saved_errno == ENOENT) ? MWM_OK : MWM_ERR_IO;
  }
  MwmErr err = wipe_dir_fd(fd, 0);
  close(fd);
  if (err != MWM_OK) {
    close(pfd);
    return err;
  }
  if (unlinkat(pfd, leaf, AT_REMOVEDIR) != 0 && errno != ENOENT) {
    close(pfd);
    return MWM_ERR_IO;
  }
  close(pfd);
  return MWM_OK;
}
