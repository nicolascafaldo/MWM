# MSANDBOX Module Audit (`src/msandbox/`)

Scope: `src/msandbox/msandbox.c` (audit only — no code modified).

## High

- **`src/msandbox/msandbox.c:254-261`** — `bind_mount_path()` ignores failures of both the read-only remount (`MS_REMOUNT | MS_RDONLY`) and its `MS_NOSUID | MS_NODEV` fallback (`(void)mount(...)`) and still returns `1`, leaving host OS trees (`/usr`, `/lib`, `/etc/ssl`) writable inside the sandbox if remount fails.
  - **Fix:** Return `0` (abort sandbox setup) whenever a requested read-only remount fails instead of ignoring the error.
- **`src/msandbox/msandbox.c:303-309,953-957`** — `apply_landlock()` returns `0` when the kernel lacks Landlock (`abi < 1`), and `main()` only aborts on `ll_rc < 0`, silently running the sandbox without Landlock filesystem restrictions or any warning.
  - **Fix:** Emit an explicit warning (or abort unless a strict-off flag is set) when Landlock is unavailable on the kernel.
- **`src/msandbox/msandbox.c:234-252,464,646,658,876-881`** — `bind_mount_path()` calls `stat(src, &st)` (following symlinks on `src`), leaving a TOCTOU window after `realpath()`/`lstat()` for `wayland_socket` and `host_pw_sock`; additionally, lines `876-881` silently keep an uncanonicalized `pol.wayland_socket` if `realpath()` fails or overflows.
  - **Fix:** Reject `wayland_socket` when `realpath()` fails or overflows, and open source paths with `O_PATH | O_NOFOLLOW` (mounting via `/proc/self/fd/<fd>`) or re-verify `lstat()` before bind-mounting.
- **`src/msandbox/msandbox.c:927-929`** — In ephemeral mode, the first `msandbox` process exiting in a workspace runs `mwm_sandbox_wipe_vault_dir(pol.vault_dir)` unconditionally, deleting the shared ephemeral vault while sibling apps launched in the same workspace may still be running.
  - **Fix:** Coordinate ephemeral vault cleanup with a flock/reference count (or compositor-managed workspace teardown) so the vault is wiped only when the last sandboxed process in the workspace exits.
- **`src/msandbox/msandbox.c:978-1009`** — The PID-1 reaper loop has a signal-delivery race (`g_fwd_sig` arriving just before `waitpid` blocks until another event), signals `-app_pid` with `SIGTERM` only once without escalating to `SIGKILL`, and misses descendant processes that moved to a new process group/session (`setsid()`/`setpgid()`), allowing PID 1 to hang indefinitely.
  - **Fix:** Use `signalfd()` or `pselect()` for race-free signal forwarding, broadcast `SIGTERM` then `SIGKILL` to all remaining processes (`kill(-1, ...)` inside the PID namespace) after `app_pid` exits with a short grace deadline.

## Medium

- **`src/msandbox/msandbox.c:241-248,529,547,555-666`** — Multiple `snprintf()` calls constructing `parent[512]`, `newroot[576]`, `dst[700]`, and `wl_dst[768]` do not check for truncation (`n < 0 || (size_t)n >= sizeof(buf)`), risking silently truncated mount paths.
  - **Fix:** Check every `snprintf()` return value and abort sandbox setup on truncation.
- **`src/msandbox/msandbox.c:364-367,377-379,406-410`** — Non-`ENOENT` Landlock `add_ll_path_rule()` failures for `/etc/resolv.conf`, `/etc/hosts`, `/dev/snd`, and `pipewire-0` are silently discarded via `(void)` casts.
  - **Fix:** Propagate or log non-`ENOENT` errors from `add_ll_path_rule()` consistently.
- **`src/msandbox/msandbox.c:582-584`** — The `/dev/shm` tmpfs mount ignores `mount()` failure, silently falling back to the root 64 MiB tmpfs without `MS_NOEXEC`.
  - **Fix:** Check `mount()` on `/dev/shm` and fail (or warn and enforce `MS_NOEXEC`) when it does not succeed.
- **`src/msandbox/msandbox.c:767-768,817`** — `--workspace` parses with `atoi()` without `endptr`/range validation, and `--mode` silently coerces `"off"` or any invalid mode string (`mwm_sandbox_parse_mode()` returns `MWM_SANDBOX_OFF`) into `MWM_SANDBOX_EPHEMERAL` instead of rejecting invalid CLI arguments.
  - **Fix:** Validate `--workspace` with `strtol()` and reject unrecognized `--mode` values with a non-zero exit and usage message.
- **`src/msandbox/msandbox.c:914-932`** — The outer supervisor loop has the same `g_fwd_sig` race before `waitpid(init_pid, &status, 0)` and inspects `status` without checking `r == init_pid` (returning `0` on non-`EINTR` `waitpid` failure).
  - **Fix:** Handle signals via `signalfd()`/`pselect()` and return a non-zero exit code if `waitpid()` fails with a non-`EINTR` error.

## Low / Warnings / Hygiene

- **`src/msandbox/msandbox.c:13`** — Unconditional `#define _GNU_SOURCE` triggers `-Wmacro-redefined` if `_GNU_SOURCE` is supplied via `CFLAGS`.
  - **Fix:** Guard with `#ifndef _GNU_SOURCE`.
- **`src/msandbox/msandbox.c:127-140`** — When `close_range()` fails and `/proc/self/fd` is unavailable, `close_inherited_fds()` returns silently without falling back to `sysconf(_SC_OPEN_MAX)`.
  - **Fix:** Add a bounded loop up to `sysconf(_SC_OPEN_MAX)` (capped reasonably) as the final fallback.
- **`src/msandbox/msandbox.c:755-793`** — CLI parser has no `--version` / `-v` option for consistency with other ModernWM tools.
  - **Fix:** Add `-v` / `--version` printing `MODERNWM_VERSION`.
