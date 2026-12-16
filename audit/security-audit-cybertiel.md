# Security audit — Cyber-Tiel-Coder (independent pass)

Date: working tree as of 2026-12-15.
Scope: `src/waykey/` (vault, policy, cli, daemon, common, PAM), `src/mlock/`,
`src/msandbox/`, `src/common/` (core helpers), `src/mwm-config/` engine.
Not covered in this pass (already audited in the existing `audit/*.md`):
`src/compositor/`, `src/mbar/`, `src/mmenu/`, `src/mshot/`, `src/mclip/`,
`src/mnotify/`, `src/launcher/`, protocols. Treat this as complementary, not
exhaustive.

Method: manual read of the auth/crypto/IPC/sandbox paths plus pattern scan.
Severity follows CVSS-ish intuition; confidence tags express how sure I am
against the code actually in the tree.

---

## Summary

| # | File | Issue | Sev | Conf |
|---|---|---|---|---|
| 1 | `waykey_common.c` | Security-critical paths trust attacker-set env vars without validation | Med | High |
| 2 | `waykey_common.c` | Sandbox detection via spoofable `/proc/<pid>/environ` marker | Med | High |
| 3 | `msandbox.c` | Landlock failure is warn-and-continue → no LSM confinement fallback | Med | High |
| 4 | `waykey_vault.c` | Weak-crypto test backend can ship if `-DWAYKEY_USE_OPENSSL` omitted | Low | High |
| 5 | `waykey_vault.c` | RFC 2409 1024-bit DH for Secret Service wire transport | Low | High (documented residual) |
| 6 | `waykey_vault.c` | AES-128 (not 256) on Secret Service wire per spec | Low | High (documented) |
| 7 | `pam_waykey.c` | PAM-spawned `waykeyd` double-fork/setuid window | Low | Med |
| 8 | `mlock.c` | Password material liveness / backoff depends on PAM worker timing | Low | Med |

The rest of the code I read is well-hardened: memory hygiene (`mlock`/secure_zero),
atomic 0600 writes with `O_NOFOLLOW` + dir fsync, depth/bound-bounded JSON
parsing, Argon2id + AES-256-GCM at rest, fail-closed numeric parsing, and
rate-limited unlock cooldown. The findings below are the ones worth action.

---

## 1. Env-controlled security paths trust attacker-set environment — Medium

`waykey_common.c`

```c
bool waykey_get_control_socket_path(...) {
  const char *env_sock = getenv("WAYKEY_CONTROL_SOCK");
  if (env_sock && env_sock[0] == '/' && getuid() == uid && geteuid() == uid) {
    ... snprintf(out, out_sz, "%s", env_sock); return true;
  }
}
bool waykey_get_vault_dir(...) {
  const char *override = getenv("WAYKEY_VAULT_DIR");
  if (override && override[0] == '/') { ... snprintf(out, out_sz, "%s", override); ... }
}
bool waykey_get_policy_path(...) {
  const char *env_p = getenv("WAYKEY_POLICY_PATH");
  if (env_p && env_p[0] && access(env_p, R_OK) == 0) { ... }
}
```

`WAYKEY_CONTROL_SOCK`, `WAYKEY_VAULT_DIR`, and `WAYKEY_POLICY_PATH` let any
process that sets the environment of a waykey process redirect where it
listens/connects and which policy file it loads. The `getuid()==geteuid()==uid`
guard is satisfied by *every* unprivileged user, so it does not mitigate
environment injection — it only excludes setuid cases.

Impact vectors:
- A malicious app/launcher that sets `WAYKEY_CONTROL_SOCK` before exec'ing a
  `waykey` CLI can point the CLI at a socket of the attacker's choosing. If
  that socket speaks the control protocol and the daemon trusts it via
  `SO_PEERCRED`, an attacker can impersonate the CLI and issue set/delete/
  unlock commands against the vault (same-user scope).
- `WAYKEY_VAULT_DIR` redirect lets a process point the vault at a writable
  location, potentially bypassing the `0700` `~/.local/share/modernwm/keyring`
  layout and its ownership checks.

Recommended: validate the override against a trusted prefix (e.g. the socket
must live under `$XDG_RUNTIME_DIR/waykey/` or a configured allow-list, and the
vault must be under `$XDG_DATA_HOME/modernwm` / `$HOME/.local/share/modernwm`),
not merely "starts with `/`". Confirm whether the daemon itself honors these
same env vars (if so, a session-bus-influenced env widens the blast radius).

## 2. Sandbox detection via spoofable `/proc/<pid>/environ` marker — Medium

`waykey_common.c` → `waykey_is_pid_sandboxed()`

Detection order: (1) compare user-namespace inode/dev vs self; (2) cgroup
`msandbox` marker; (3) mountinfo `/modernwm/sandboxes/`; (4) scan
`/proc/<pid>/environ` for `MODERNWM_SANDBOX=` (unless `off`/`0`).

The primary signal (user-namespace comparison) is solid. But #4 is a
**supplementary** signal that runs *after* the namespace check, so a process
that is in the **same** user namespace as the daemon (i.e. a normal host
process) can still be reported as sandboxed purely by setting
`MODERNWM_SANDBOX=1` in its environment at exec time. Any unprivileged process
controls its own environment, so this marker is trivially spoofable.

If the sandbox flag feeds policy/auth decisions (more-permissive treatment for
"unsandboxed" subjects, or a relaxation of a check), an attacker can craft an
environment to be classified as sandboxed and obtain that treatment.

Recommended: treat the environ marker as *corroboration only* and never as a
sole affirmative signal; prefer the mount-namespace comparison (which is not
spoofable post-exec) and, if possible, a Landlock/credential marker rather than
an environment string. Document the spoofability explicitly near the check.

## 3. msandbox: Landlock failure is warn-and-continue — no confinement fallback — Medium

`msandbox.c`

`ll_create_ruleset` / `ll_add_rule` / `ll_restrict_self` all `return -1` with
`ENOSYS` when the syscall is unavailable, and the surrounding setup logs a
warning and continues. On a kernel without Landlock (or with the LSM disabled
via cmdline/security module param), the app gets **namespace isolation only**:
it is hidden from the host filesystem and gets a private tmpfs newroot, but the
process is otherwise unconstrained within its namespace (it can still issue
arbitrary syscalls, bind raw sockets, issue io_uring, etc.).

Recommended: make the absence of Landlock an explicit, configurable policy
(fail-closed by default for sensitive workspaces, or degrade to a documented
reduced-isolation mode). Consider a mandatory minimum (e.g. require at least a
user+mount+uts namespace, and refuse to launch if even those cannot be created).

## 4. Weak-crypto test backend can ship if `-DWAYKEY_USE_OPENSSL` is omitted — Low

`waykey_vault.c`

Without OpenSSL, the code compiles a deterministic KDF + a custom stream cipher
with an 8-byte tag. It is documented as test-only and guarded by
`#error "must be built with -DWAYKEY_USE_OPENSSL=1 (or -DWAYKEY_ALLOW_TEST_CRYPTO=1 for host unit tests only)"`.

The gap: the guard allows `WAYKEY_ALLOW_TEST_CRYPTO` as an alternative, so a
build that defines only that (or a Makefile path that forgets
`-DWAYKEY_USE_OPENSSL`) would ship the weak backend to production.

Recommended: enforce `-DWAYKEY_USE_OPENSSL=1` in production build rules and
reserve `WAYKEY_ALLOW_TEST_CRYPTO` exclusively for the host test build; add a
compile-time assertion that production builds are not the test backend.

## 5. RFC 2409 1024-bit DH for Secret Service wire transport — Low (documented residual)

`waykey_vault.c` / `waykeyd.c`

Wire transport uses `BN_get_rfc2409_prime_1024` + HKDF-SHA256 + AES-128-CBC.
This matches the Freedesktop Secret Service spec (which advertises
`dh-ietf1024-sha256`), and `plain` sessions are rejected. The ~80-bit-class
DH residual is already documented in `waykey_vault.h`. Noted here so the audit
is complete; no action required unless you want to move off the spec's DH name.

## 6. AES-128 (not AES-256) on Secret Service wire — Low (documented)

Per the Secret Service spec, the per-session key is 128-bit (AES-128-CBC). This
is intentional and spec-driven; at-rest vault uses AES-256-GCM, which is the
stronger of the two. Noted for completeness.

## 7. PAM-spawned `waykeyd` double-fork + setuid window — Low

`pam_waykey.c` → `spawn_waykeyd_for_user()`

When invoked as root (PAM), the child double-forks, `setsid()`, then
`initgroups/setgid/setuid` to the target UID before `execve`. It does close
inherited fds (F8) and sets a deterministic env. The residual risks:
- The daemon is spawned with a fixed `DBUS_SESSION_BUS_ADDRESS` and a fixed
  argv; there is no authentication of the `waykeyd` binary before exec (no
  signature/hash check). A local attacker who can swap `/usr/bin/waykeyd`
  (needs write access to it) gets code execution as the target user at login.
  The same gap exists in `waykey_cli`/`mlock` which locate `waykeyd` via
  `access(path, X_OK)` on a fixed path list.
- Brief window between fork and `setuid` where the child still holds root; it
  is short and drops privileges immediately, but a crash/signal in that window
  keeps root context.

Recommended: authenticate the `waykeyd` binary (e.g. verify a bundled hash or
that it is owned by root and not group/world-writable) before exec; verify the
post-exec euid is exactly the target.

## 8. mlock password verification relies on PAM worker timing / backoff — Low

`mlock.c`

The isolated PAM worker verifies the password over a pipe; `failed_attempts`
and `backoff_until_ms` throttle brute force. The residual: backoff is keyed on
worker completion and the conversation validates `num_msg` but the overall
lock/unlock timing (and the async keyring-lock worker `waykey_pid`) introduces
windows where a fast local attacker can probe. Also, password bytes live in
`pw_buf[MLOCK_PW_CAP]` until wiped — confirm wipe timing on all exit paths
(failure, abort, crash). Documented as a timing consideration, not a clear hole.

---

## Notes on what looks solid (so the findings aren't read in a vacuum)

- `modernwm_write_file_atomic`: temp file with `O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC`,
  `0600`, `fsync` file + parent dir, atomic `rename`. Good.
- `waykey_vault.c` at-rest: Argon2id (8 MiB–512 MiB, iter/lanes clamped) with
  PBKDF2 fallback, AES-256-GCM with header AAD, tamper-checked decrypt that
  `secure_zero`s on auth failure. Good.
- `waykey_policy.c` JSON parser: bounded depth (32), byte cap (256 KiB), rejects
  unescaped control chars and embedded NULs, proper surrogate-pair handling. Good.
- Numeric config parsing (`mwm-config-engine.c`, `mlock.c`): all clamped,
  `ERANGE`-checked, no unbounded `atoi`/`strtol` on untrusted ranges. Good.
- `waykey_common.c` `waykey_ensure_private_dir` / `mkdir_p_private`: `0700`,
  `O_NOFOLLOW`, ownership re-check, `fchmod`. Good.
- `msandbox.c` keyring scrub + `close_range` FD scrub + RLIMIT_NOFILE soft cap +
  tmpfs newroot. Well-reasoned; see finding #3 for the one gap.

## Confidence / scope caveats

- I audited the waykey/mlock/msandbox/common/config surface in depth. I did **not**
  re-read `src/compositor/` here (already covered by the existing `audit/*.md`);
  if you want, I can run a second pass over the compositor next.
- Findings #1–#3 are high-confidence against the code as written. #7 depends on
  whether the binary is authenticated elsewhere (I found no such check in the
  `access()`-based path resolution). #5/#6 are spec-driven residuals, not bugs.
