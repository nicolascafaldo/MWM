#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mwm_sandbox_policy.h"
#include "modernwm-common.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

MwmSandboxMode mwm_sandbox_parse_mode(const char *str) {
  if (!str || !str[0]) return MWM_SANDBOX_OFF;
  if (strcasecmp(str, "ephemeral") == 0 || strcasecmp(str, "tmp") == 0 ||
      strcasecmp(str, "disposable") == 0 || strcasecmp(str, "on") == 0 ||
      strcasecmp(str, "true") == 0) {
    return MWM_SANDBOX_EPHEMERAL;
  }
  if (strcasecmp(str, "persistent") == 0 || strcasecmp(str, "vault") == 0) {
    return MWM_SANDBOX_PERSISTENT;
  }
  return MWM_SANDBOX_OFF;
}

const char *mwm_sandbox_mode_str(MwmSandboxMode mode) {
  switch (mode) {
    case MWM_SANDBOX_EPHEMERAL:  return "ephemeral";
    case MWM_SANDBOX_PERSISTENT: return "persistent";
    case MWM_SANDBOX_OFF:        return "off";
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
  pol->gpu_enabled = true;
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

static bool is_forbidden_runtime_entry(const char *rest) {
  if (!rest || rest[0] != '/') return false;
  if (strcmp(rest, "/bus") == 0 ||
      strncmp(rest, "/wayland-", 9) == 0 ||
      strncmp(rest, "/pipewire-", 10) == 0 ||
      strcmp(rest, "/pulse") == 0 || strncmp(rest, "/pulse/", 7) == 0 ||
      strcmp(rest, "/at-spi") == 0 || strncmp(rest, "/at-spi/", 8) == 0 ||
      strncmp(rest, "/at-spi-", 8) == 0 ||
      strcmp(rest, "/keyring") == 0 || strncmp(rest, "/keyring/", 9) == 0) {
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

bool mwm_sandbox_is_forbidden_host_path(const char *path) {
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

  /* Block real $HOME itself (and non-sandbox paths directly matching $XDG_RUNTIME_DIR) */
  const char *home = getenv("HOME");
  if (home && home[0] == '/' && path_equals_trimmed(path, home)) {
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

MwmErr mwm_sandbox_policy_validate(const MwmSandboxPolicy *pol) {
  if (!pol) return MWM_ERR_INVALID_ARG;
  if (pol->workspace_idx < 0 || pol->workspace_idx >= MODERNWM_MAX_WORKSPACES) {
    return MWM_ERR_BOUNDS;
  }
  if (pol->mode == MWM_SANDBOX_OFF) return MWM_OK;

  if (pol->vault_dir[0] != '/') return MWM_ERR_SANDBOX;
  if (strcmp(pol->vault_dir, "/") == 0) return MWM_ERR_SANDBOX;
  if (strlen(pol->vault_dir) >= sizeof(((MwmLandlockRule *)0)->path)) return MWM_ERR_BOUNDS;
  if (mwm_sandbox_is_forbidden_host_path(pol->vault_dir)) return MWM_ERR_SANDBOX;

  /* Prevent using arbitrary $HOME subdirectories (e.g., ~/Documents) as a vault;
   * vaults inside $HOME must live under /sandboxes/. */
  const char *home = getenv("HOME");
  if (home && home[0] == '/') {
    size_t hlen = strlen(home);
    while (hlen > 1 && home[hlen - 1] == '/') hlen--;
    if (strncmp(pol->vault_dir, home, hlen) == 0 &&
        (pol->vault_dir[hlen] == '\0' || pol->vault_dir[hlen] == '/')) {
      if (strstr(pol->vault_dir + hlen, "/sandboxes/") == NULL) {
        return MWM_ERR_SANDBOX;
      }
    }
  }

  if (pol->wayland_socket[0] != '\0') {
    if (pol->wayland_socket[0] != '/' || has_path_traversal(pol->wayland_socket)) {
      return MWM_ERR_SANDBOX;
    }
    if (strlen(pol->wayland_socket) >= sizeof(((MwmLandlockRule *)0)->path)) {
      return MWM_ERR_BOUNDS;
    }
    if (mwm_sandbox_is_forbidden_host_path(pol->wayland_socket)) {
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
    if (!push_rule(rules, &n, max_rules, "/dev/dri", true)) return -1;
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
  if (mwm_sandbox_is_forbidden_host_path(vault_dir)) {
    return MWM_ERR_SANDBOX;
  }
  if (strstr(vault_dir, "/sandboxes/") == NULL) {
    return MWM_ERR_SANDBOX;
  }
  int fd = open(vault_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return (errno == ENOENT) ? MWM_OK : MWM_ERR_IO;
  }
  MwmErr err = wipe_dir_fd(fd, 0);
  close(fd);
  if (err != MWM_OK) return err;
  if (rmdir(vault_dir) != 0 && errno != ENOENT) return MWM_ERR_IO;
  return MWM_OK;
}
