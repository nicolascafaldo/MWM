/*
 * waykey_common.h — Shared memory hygiene, runtime paths, sandbox detection,
 * and local 0600 control-socket IPC helpers for the ModernWM waykey suite.
 */
#ifndef WAYKEY_COMMON_H
#define WAYKEY_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define WAYKEY_MAX_SECRET_LEN   65536U
#define WAYKEY_MAX_PASS_LEN     1024U
#define WAYKEY_MAX_CTRL_FRAME   (128U * 1024U)
#define WAYKEY_CTRL_MAGIC       0x574B5931U /* "WKY1" */

typedef enum {
  WAYKEY_CTRL_PING = 1,
  WAYKEY_CTRL_STATUS = 2,
  WAYKEY_CTRL_UNLOCK = 3,
  WAYKEY_CTRL_LOCK = 4,
  WAYKEY_CTRL_LIST = 5,
  WAYKEY_CTRL_GET = 6,
  WAYKEY_CTRL_SET = 7,
  WAYKEY_CTRL_DELETE = 8,
  WAYKEY_CTRL_PASSWD = 9,
  WAYKEY_CTRL_SYNC_ENV = 10,
  WAYKEY_CTRL_RELEASE_BUS = 11,
} WaykeyCtrlOp;

typedef enum {
  WAYKEY_CTRL_OK = 0,
  WAYKEY_CTRL_ERR_GENERIC = 1,
  WAYKEY_CTRL_ERR_LOCKED = 2,
  WAYKEY_CTRL_ERR_BAD_AUTH = 3,
  WAYKEY_CTRL_ERR_NOT_FOUND = 4,
  WAYKEY_CTRL_ERR_DENIED = 5,
  WAYKEY_CTRL_ERR_INVALID = 6,
} WaykeyCtrlStatus;

/* Compiler-barrier secure zeroization (safe against dead-store elimination). */
void waykey_secure_zero(void *ptr, size_t len);

/* Best-effort page locking for secret buffers. */
void waykey_lock_mem(void *ptr, size_t len);
void waykey_unlock_mem(void *ptr, size_t len);

/* Resolve $XDG_RUNTIME_DIR/waykey/control.sock (or /run/user/<uid>/waykey/control.sock). */
bool waykey_get_control_socket_path(uid_t uid, char *out, size_t out_sz);

/* Resolve vault directory (~/.local/share/modernwm/keyring) and ensure mode 0700. */
bool waykey_get_vault_dir(char *out, size_t out_sz);

/* Resolve policy JSON path ($WAYKEY_POLICY_PATH -> ~/.config/modernwm/waykey-policy.json -> system). */
bool waykey_get_policy_path(char *out, size_t out_sz);

/* Strict allowlist validation for vault collection names ([A-Za-z0-9_-]{1,64}). */
bool waykey_validate_collection_name(const char *name);

/* Ensure directory exists with strict mode (e.g. 0700) and owned by expected uid. */
bool waykey_ensure_private_dir(const char *path, uid_t expected_uid);

/*
 * Check whether a Linux PID belongs to a ModernWM msandbox namespace or cgroup.
 * Fail closed: pid <= 0 and PIDs whose /proc/<pid>/ns/user cannot be read
 * (missing/dead/unreadable subject) are reported as sandboxed. The user-namespace
 * comparison is primary; cgroup/mount/env markers are supplementary only.
 */
bool waykey_is_pid_sandboxed(pid_t pid);

/* Resolve executable path for a PID from /proc/<pid>/exe (best effort). */
bool waykey_get_pid_exe(pid_t pid, char *out, size_t out_sz);

/* Low-level exact read/write helpers with EINTR handling and total monotonic timeout. */
bool waykey_write_all_fd(int fd, const void *buf, size_t len, int timeout_ms);
bool waykey_read_all_fd(int fd, void *buf, size_t len, int timeout_ms);

/*
 * Send a single framed request to waykeyd over the 0600 control socket and read reply.
 * Caller must free(*resp_out) after zeroizing if it contains secret material.
 */
WaykeyCtrlStatus waykey_ctrl_request(uid_t target_uid,
                                     WaykeyCtrlOp op,
                                     const void *payload,
                                     size_t payload_len,
                                     uint8_t **resp_out,
                                     size_t *resp_len_out,
                                     int timeout_ms);

/* Convenience wrappers for mlock / PAM / compositor / CLI. */
WaykeyCtrlStatus waykey_ctrl_lock(uid_t target_uid);
WaykeyCtrlStatus waykey_ctrl_unlock(uid_t target_uid, const char *collection,
                                    const char *password, size_t password_len);
/*
 * Re-key the vault: payload is u16be(old_len)||old||u16be(new_len)||new,
 * mirroring the UNLOCK framing. The daemon verifies old against the vault
 * before changing the password.
 */
WaykeyCtrlStatus waykey_ctrl_passwd(uid_t target_uid,
                                    const char *old_password, size_t old_len,
                                    const char *new_password, size_t new_len);
WaykeyCtrlStatus waykey_ctrl_sync_env(uid_t target_uid,
                                      const char *wayland_display,
                                      const char *dbus_addr,
                                      const char *session_id);

#endif /* WAYKEY_COMMON_H */
