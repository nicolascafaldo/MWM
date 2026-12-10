#ifndef MWM_IPC_PROTO_H
#define MWM_IPC_PROTO_H

#include "mwm_error.h"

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

/* Per-session IPC authentication token (audit F4).
 *
 * The compositor generates a 128-bit random token at startup (getrandom())
 * and stores it 0600 in a file next to the IPC socket. Every request on the
 * socket must carry it as a prefix on the single request line:
 *
 *     "MWM1 <32 lowercase hex chars> <original request>\n"
 *
 * The server verifies the prefix (constant-time compare) and strips it
 * before dispatch; requests without a valid prefix are never dispatched.
 * The peer-UID / foreign-userns checks in the compositor still apply first,
 * so the token only narrows the residual "same UID + same user namespace"
 * boundary to processes that can also read the 0600 token file (the session
 * processes the compositor itself spawned, which inherit the path via
 * MODERNWM_IPC_TOKEN_FILE, plus the user's own interactive shell).
 *
 * Token file location: $MODERNWM_IPC_TOKEN_FILE if set, otherwise the socket
 * path with its ".sock" suffix replaced by ".token" (e.g.
 * modernwm-ipc-<pid>.sock -> modernwm-ipc-<pid>.token). Clients that cannot
 * read a valid token must fail closed. */
#define MWM_IPC_TOKEN_HEX_LEN 32
#define MWM_IPC_AUTH_PREFIX "MWM1 "
#define MWM_IPC_AUTH_PREFIX_LEN 5 /* strlen(MWM_IPC_AUTH_PREFIX) */

/* Generate a fresh token (lowercase hex, MWM_IPC_TOKEN_HEX_LEN chars). */
MwmErr mwm_ipc_token_generate(char *out, size_t cap);
/* Constant-time token comparison (length is not secret). */
bool mwm_ipc_token_equal(const char *a, const char *b);
/* Resolve the token file path for a socket path (env override honoured). */
MwmErr mwm_ipc_token_file_for_socket(const char *sock_path, char *out, size_t cap);
/* Server side: verify the "MWM1 <token> " prefix of a NUL-terminated request
 * buffer of *len_io bytes and strip it in place. Returns MWM_ERR_AUTH and
 * leaves the buffer untouched on any mismatch/malformed input. */
MwmErr mwm_ipc_verify_authed_request(char *buf, size_t *len_io, const char *expected_token);

/* -----------------------------------------------------------------------
 * Client-side IPC helpers (audit F4).
 *
 * Centralize token loading, socket discovery, and request transmission
 * that were previously copy-pasted into every helper client. Fail closed
 * on any error; never fall back to world-writable paths.
 * ----------------------------------------------------------------------- */

/* Find the compositor IPC socket: $MODERNWM_IPC_SOCK if it is a live,
 * UID-owned socket, otherwise scan XDG_RUNTIME_DIR for modernwm-ipc-*.sock
 * entries owned by us that accept connect(). Returns MWM_ERR_NOT_FOUND if
 * no live socket exists. */
MwmErr mwm_ipc_find_socket(char *out, size_t cap);

/* Load the session token for a socket path: $MODERNWM_IPC_TOKEN_FILE if set,
 * otherwise the socket path with its ".sock" suffix replaced by ".token".
 * Validates the file is a 0600 regular file owned by geteuid() containing
 * exactly 32 lowercase hex chars. Copies 33 bytes (incl. NUL) to out. */
MwmErr mwm_ipc_load_token(const char *sock, char *out, size_t cap);

/* Send a single IPC request line "MWM1 <token> <cmd>\n" to the compositor
 * and read the reply line. On success reply is NUL-terminated and MWM_OK
 * is returned. Uses a 300 ms overall read deadline (re-armed before each
 * recv) so a slow-dripping peer cannot stall indefinitely. */
MwmErr mwm_ipc_send_request(const char *cmd, char *reply, size_t reply_cap);

#ifdef __cplusplus
}
#endif

#endif /* MWM_IPC_PROTO_H */
