#ifndef MWM_SANDBOX_POLICY_H
#define MWM_SANDBOX_POLICY_H

#include "mwm_error.h"

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  MWM_SANDBOX_OFF = 0,
  MWM_SANDBOX_EPHEMERAL = 1,
  MWM_SANDBOX_PERSISTENT = 2,
  /* Returned by mwm_sandbox_parse_mode() for NULL/empty/unrecognised input;
   * callers must fail closed (keep previous policy), never treat as OFF. */
  MWM_SANDBOX_UNKNOWN = 3,
} MwmSandboxMode;

typedef enum {
  MWM_CLIP_ISOLATED = 0,
  MWM_CLIP_ONEWAY_PASTE = 1,
  MWM_CLIP_SHARED = 2,
  MWM_CLIP_UNKNOWN = 3,
} MwmSandboxClipboard;

typedef struct {
  int workspace_idx;
  MwmSandboxMode mode;
  MwmSandboxClipboard clipboard;
  bool net_enabled;
  bool gpu_enabled;
  bool audio_enabled;
  char vault_dir[512];
  char wayland_socket[256];
} MwmSandboxPolicy;

typedef struct {
  char path[256];
  bool read_write;
} MwmLandlockRule;

#define MWM_SANDBOX_MAX_FS_RULES 24

/* Mode / clipboard string conversion. mwm_sandbox_parse_mode() returns
 * MWM_SANDBOX_UNKNOWN for NULL/empty/unrecognised input (fail closed);
 * only an explicit "off"-family value maps to MWM_SANDBOX_OFF. */
MwmSandboxMode mwm_sandbox_parse_mode(const char *str);
const char *mwm_sandbox_mode_str(MwmSandboxMode mode);
MwmSandboxClipboard mwm_sandbox_parse_clipboard(const char *str);
const char *mwm_sandbox_clipboard_str(MwmSandboxClipboard clip);

/* Initialize safe defaults for a sandboxed workspace policy */
void mwm_sandbox_policy_init(MwmSandboxPolicy *pol, int workspace_idx, MwmSandboxMode mode);

/* Validate policy paths & invariants (blocks path traversal, NULs, host secret paths) */
MwmErr mwm_sandbox_policy_validate(const MwmSandboxPolicy *pol);

/* Check whether a candidate path targets forbidden host secrets (~/.ssh, ~/.gnupg, modernwm IPC, etc.) */
bool mwm_sandbox_is_forbidden_host_path(const char *path);

/* Build deterministic Landlock filesystem allowlist rules for a validated policy.
 * Returns number of rules written, or -1 on invalid input/overflow. */
int mwm_sandbox_build_fs_rules(const MwmSandboxPolicy *pol, MwmLandlockRule *rules, int max_rules);

/* Resolve vault root directory for a workspace under base_state_dir (or default state dir if NULL) */
MwmErr mwm_sandbox_resolve_vault_dir(const char *base_state_dir, int workspace_idx,
                                     MwmSandboxMode mode, char *out, size_t cap);

/* Symlink-safe recursive removal of an ephemeral vault directory using openat(O_NOFOLLOW) + unlinkat */
MwmErr mwm_sandbox_wipe_vault_dir(const char *vault_dir);

#ifdef __cplusplus
}
#endif

#endif /* MWM_SANDBOX_POLICY_H */
