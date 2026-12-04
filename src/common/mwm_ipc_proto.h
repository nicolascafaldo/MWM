#ifndef MWM_IPC_PROTO_H
#define MWM_IPC_PROTO_H

#include "modernwm-common.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MWM_IPC_MAX_MSG_BYTES 4096

typedef struct {
  char *buf;
  size_t len;
  size_t cap;
  bool truncated;
} MwmJsonBuf;

typedef enum {
  MWM_IPC_CMD_INVALID = 0,
  MWM_IPC_CMD_STATUS,
  MWM_IPC_CMD_WORKSPACES,
  MWM_IPC_CMD_OUTPUTS,
  MWM_IPC_CMD_OUTPUT_SET,
  MWM_IPC_CMD_RELOAD,
  MWM_IPC_CMD_WALLPAPER,
  MWM_IPC_CMD_WORKSPACE_SWITCH,
  MWM_IPC_CMD_WORKSPACE_SANDBOX,
  MWM_IPC_CMD_SANDBOX_WIPE,
  MWM_IPC_CMD_BACKLIGHT,
  MWM_IPC_CMD_MEDIA,
  MWM_IPC_CMD_SCREENSHOT,
  MWM_IPC_CMD_LOCK,
  MWM_IPC_CMD_EXEC,
} MwmIpcCmdKind;

typedef struct {
  MwmIpcCmdKind kind;
  char cmd_name[48];
  char arg1[256];
  char arg2[128];
  char arg3[128];
  int int_val;
  bool has_int_val;
  bool bool_val;
  bool has_bool_val;
} MwmIpcRequest;

/* Bounded JSON builder */
void mwm_jb_init(MwmJsonBuf *jb, char *storage, size_t cap);
void mwm_jb_raw(MwmJsonBuf *jb, const char *s);
void mwm_jb_ch(MwmJsonBuf *jb, char c);
void mwm_jb_str(MwmJsonBuf *jb, const char *s);
void mwm_jb_kv_str(MwmJsonBuf *jb, bool *first, const char *k, const char *v);
void mwm_jb_kv_bool(MwmJsonBuf *jb, bool *first, const char *k, bool v);
void mwm_jb_kv_int(MwmJsonBuf *jb, bool *first, const char *k, int v);
void mwm_jb_kv_u32(MwmJsonBuf *jb, bool *first, const char *k, uint32_t v);
void mwm_jb_kv_double(MwmJsonBuf *jb, bool *first, const char *k, double v);

/* Request validation & parsing (pure C11, rejects control chars & oversized payloads) */
MwmErr mwm_ipc_parse_request(const char *raw, size_t raw_len, MwmIpcRequest *out);

/* Hardened UNIX socket peer-credential & bounded I/O helpers */
MwmErr mwm_ipc_verify_peer_uid(int client_fd, uid_t expected_uid, pid_t *out_pid);
MwmErr mwm_ipc_read_bounded(int fd, char *buf, size_t cap, int timeout_ms, size_t *out_len);
MwmErr mwm_ipc_write_all(int fd, const char *buf, size_t len);

/* Shared compositor IPC client helpers (replaces per-client hand-rolled socket code) */
bool mwm_ipc_find_socket(char *out, size_t cap);
MwmErr mwm_ipc_client_call_path(const char *sock_path, const char *cmd,
                                char *reply_out, size_t reply_cap, int timeout_ms);
MwmErr mwm_ipc_client_call(const char *cmd, char *reply_out, size_t reply_cap, int timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* MWM_IPC_PROTO_H */
