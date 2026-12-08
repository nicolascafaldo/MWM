# Audit findings — `src/msandbox/`, `packaging/bin/`, `packaging/install.sh`, `Makefile`

Launch model: compositor passes argv to `msandbox`, which does
user/mount/PID/IPC/UTS(+net) namespaces → tmpfs root → `pivot_root` →
env scrub → Landlock → PID-1 init → `execvp`. No shell in msandbox itself;
compositor passes `/bin/sh -c` *inside* the sandbox when shell syntax used
(`mwm_session.c:691-713`).

## F1 — Medium — Landlock failure is fail-open

- Locations: `msandbox.c:414-421`, caller `1175-1179`
- ABI < 1 → warning + return 0 (continue without Landlock). Namespace/
  pivot-root remain, but device/socket/proc restrictions vanish.
- Fix direction: fail closed (nonzero exit) unless explicit
  `--allow-no-landlock` opt-in.

## F2 — Medium — Default GPU policy exposes whole host `/dev/dri` read-write

- Locations: `mwm_sandbox_policy.c:61-69`, `msandbox.c:723-727, 484-490`; defaults also in `packaging/bin/modernwm:333-337`, `packaging/install.sh:613-617`
- Recursive RW bind of all of `/dev/dri` + ioctl RW rule, rather than a
  selected render node. (Companion to sandbox-policy F5: GPU default on.)

## F3 — Medium — Kernel keyrings not scrubbed before exec

- Locations: `msandbox.c:591-635, 831-838, 1204`
- Env is allowlist-scrubbed, but no `keyctl` session/process keyring
  replacement. Session credential keys (PAM/systemd/Kerberos dependent)
  remain reachable by the sandboxed app under same kuid.

## F4 — Low — No seccomp filter or resource limits

- Locations: `msandbox.c:532-545, 1168-1206`
- `PR_SET_NO_NEW_PRIVS` + Landlock only. No seccomp, no
  `RLIMIT_NPROC/NOFILE`/CPU/mem caps → nested-userns creation, fork/
  allocation exhaustion.

## F5 — Low — No parent-death handling; sandbox can be orphaned

- Locations: `msandbox.c:1088-1153` (esp. `1112-1152`), `1203`
- No `PR_SET_PDEATHSIG` for PID-1; SIGKILLed supervisor can't forward
  termination; poll/wait error path doesn't explicitly kill init.

## F6 — Low — Clipboard policy not implemented in msandbox; socket exemption denylist-based

- Locations: `mwm_sandbox_policy.h:25-33`, `mwm_sandbox_policy.c:61-70, 144-159, 225-235`; no clipboard handling in `msandbox.c:866-882`
- Enforcement depends entirely on compositor attribution via dedicated
  socket. Non-standard host socket path not matching the denylist could
  be bind-mounted in (standard runtime sockets are rejected).

## F7 — Low — Ephemeral `/tmp` and home tmpfs are executable

- Locations: `msandbox.c:738-742, 757-760`
- `MS_NOSUID|MS_NODEV` but no `MS_NOEXEC` (unlike `/dev/shm`, isolated
  runtime). Defence-in-depth.

## F8 — Low — Vault wipe / pre-existing dir checks weaker than creation

- Locations: `msandbox.c:969-976, 1032-1068`, `mwm_sandbox_policy.c:350-368`, `msandbox.c:229-278`
- Creation canonicalises+revalidates; `--wipe` passes raw string to the
  substring-anchored wipe (see sandbox-policy F3). Existing vault dirs
  accepted without owner/mode verification. Ephemeral-release race: wipe
  deletes `.msandbox.lock` while flock held → new inode race.

## F9 — Low — Launchers prefer `$PATH` / dev-tree binaries over system paths

- Locations: `packaging/bin/modernwm-session:92-95`, `packaging/bin/modernwm:8-18, 441-454, 533-534`
- `command -v` resolution + `build/` prepended to PATH +
  `MODERNWM_COMPOSITOR` override. Writable preferred dir → substituted
  compositor/`msandbox` supervisor execution.

## F10 — Low — Privileged installer hygiene

- Locations: `packaging/install.sh:116-125, 76-84, 187-189, 240-242, 321-341`; `Makefile:529-560, 600-625`
- `. /etc/os-release` sourced as shell code; `rm -rf` on env-derived
  paths without `--`; sudo/PATH resolution in invoking environment.
  Normal Fedora `secure_path` assumptions mitigate.

## F11 — Low — Session log world-readable under umask 022

- Locations: `packaging/bin/modernwm-session:5, 21-35, 122-124`
- Primary log created 0644 (dirs 0755) — session IDs, runtime paths,
  compositor args readable by other local users when home traversable.
  `/tmp` fallback correctly uses mktemp+0600.

## F12 — Low — `--check` / `--dry-run` misrepresent enforcement

- Locations: `msandbox.c:959-966, 1014-1024`; rules `mwm_sandbox_policy.c:249-286` vs enforcement `msandbox.c:461-530`
- `--check` prints `supported` unconditionally; `--dry-run` omits real
  paths (/proc, /dev/shm, /tmp, runtime) and lists host vault/socket paths.

## Checked OK

Argv handling (pre-`--` rejects unknowns; `-`-led command treated as
executable), vault/socket canonicalise+revalidate in msandbox, namespace
setup fails closed (no unsandboxed fallback anywhere; compositor refuses
launch if msandbox missing), allowlist env scrub (no DBUS/DISPLAY/SSH/
LD_* leakage), fd closing incl. signalfd, single-uid mapping,
propagation-private mounts, RO-remount failure aborts, fresh /proc
NOSUID/NODEV/NOEXEC in PID ns (no host-PID visibility), PID-1 reaping +
broadcast kill, Landlock default-deny + abstract-socket/signal scoping
(ABI≥6) apart from F1, install.sh `set -euo pipefail` + drop-to-user
builds + fixed PAM snippets + quoted cleanup arrays, session script
symlink refusal + 0700 runtime dir + quoted traps.
