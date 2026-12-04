# COMMON Module Audit (`src/common/`)

Scope: `modernwm-common.{h,c}`, `modernwm-img.{h,c}`, `mwm_backlight.{h,c}`, `mwm_error.h`, `mwm_ipc_proto.{h,c}`, `mwm_keybind.{h,c}`, `mwm_layout.{h,c}`, `mwm_mpris.{h,c}`, `mwm_sandbox_policy.{h,c}` (audit only — no code modified).

## High

- **`src/common/mwm_sandbox_policy.c:92-106`, `143-151`** — Incomplete host runtime socket blocklist. `is_host_runtime_socket()` and the `/run/user/<uid>/` check only block `/bus`, `/wayland-0`, and `/pipewire-0`; non-zero Wayland displays (`wayland-1`, `wayland-2`), `pipewire-0-manager`, `pulse/native`, `at-spi/bus`, and `keyring/*` bypass the check.
  - **Fix:** Prefix-match `/wayland-`, `/pipewire-`, `/pulse`, `/at-spi`, `/keyring`, and `/bus` (or allowlist only explicitly created sandbox socket paths).
- **`src/common/mwm_sandbox_policy.c:169-177`** — `strstr()` only checks the first occurrence of each forbidden fragment (`/.ssh`, `/.gnupg`, etc.). A crafted path such as `/tmp/.ssh_ok/.ssh` fails the boundary check on the first hit and skips checking the second match.
  - **Fix:** Loop `strstr()` advancing past each non-boundary hit until `NULL`.
- **`src/common/mwm_ipc_proto.c:300-315`** — Fail-open peer credential verification when `SO_PEERCRED` is not defined at compile time (`return MWM_OK` at line 314).
  - **Fix:** Return `MWM_ERR_UNSUPPORTED` (or `#error`) if `SO_PEERCRED` is unavailable.
- **`src/common/mwm_ipc_proto.c:363-376`** — `mwm_ipc_write_all()` uses blocking `write()` without `MSG_NOSIGNAL` or a poll timeout. A disconnected peer can trigger `SIGPIPE` if unignored, and a stalled IPC client can freeze the caller indefinitely.
  - **Fix:** Use `send(fd, ..., MSG_NOSIGNAL)` with a bounded `poll(POLLOUT)` deadline.

## Medium

- **`src/common/modernwm-common.c:117`, `129`, `149`** — Unset `HOME` falls back to shared `/tmp`, placing config/state paths under a world-writable directory.
  - **Fix:** Resolve the user's home directory via `getpwuid(getuid())` before falling back, or fail safely when neither `HOME` nor `passwd` is available.
- **`src/common/modernwm-img.c:152-153`, `161-162`, `192-193`, `212`, `215`** — `pix` and `rowbuf` are declared `volatile` for `setjmp`/`longjmp` safety, then passed directly to `free()` and `*out_pixels = pix`, triggering `-Wdiscarded-qualifiers` when built with `MODERNWM_HAS_LIBJPEG`. Also `setjmp()` (line 159) runs before `jpeg_create_decompress(&cinfo)` (line 167), so a jump before initialization would call `jpeg_destroy_decompress()` on uninitialized state.
  - **Fix:** Zero-init `cinfo`, cast `(void *)pix` / `(void *)rowbuf` on `free()` and assignment, and guard `jpeg_destroy_decompress` with a `volatile bool created` flag.
- **`src/common/modernwm-img.c:246-247`, `296-309`** — `load_bmp_native()` accepts 32bpp `BI_BITFIELDS` (`comp == 3`) but ignores the bitfield masks and assumes fixed BGRA byte order, producing swapped channels on bitfield BMPs.
  - **Fix:** Parse the RGB(A) channel masks following the DIB header when `comp == 3`, or restrict to `comp == 0`.
- **`src/common/modernwm-img.c:337-339`** — `pnm_next_token()` treats `#` immediately following the `maxval` token as a comment and skips until `\n`. In binary P5/P6 files, only one whitespace byte separates `maxval` from raw raster data; a first pixel byte of `0x23` (`'#'`) corrupts decoding.
  - **Fix:** Do not consume `#` comments after reading `maxval`; consume exactly one whitespace character before reading binary raster bytes.
- **`src/common/mwm_keybind.c:122-124`** — Trailing `+` in keybind strings (e.g., `"Alt+F+"`) is silently accepted because `p = plus + 1` hits `'\0'` and terminates the loop.
  - **Fix:** Check `if (!*p) return false;` immediately after `p = plus + 1;`.
- **`src/common/mwm_layout.c:112-113`, `144-145`, `199-243`** — On narrow areas (`uw == 240`), `uw - g_in * 2 - 320` (line 145) can become negative, inverting `mw` and producing overlapping/off-screen rects; similarly `FIBONACCI` and `DWINDLE` can drive `rw`/`rh` negative at high window counts while `set_rect()` clamps `w >= 160, h >= 120`.
  - **Fix:** Guard upper bounds against the minimum width before clamping and clamp remaining `rw`/`rh` non-negative.
- **`src/common/mwm_sandbox_policy.c:240`, `246-270`** — `mwm_sandbox_build_fs_rules()` validates `max_rules < 12`, but emits up to 17 rules when net, GPU, audio, and Wayland socket are enabled, returning `-1` for callers passing 12–16 slots.
  - **Fix:** Define `MWM_SANDBOX_MAX_FS_RULES 24` in the header and validate against the true worst-case count (`17`).
- **`src/common/mwm_ipc_proto.c:124`** — `mwm_jb_kv_double()` formats `double` without checking `isfinite(v)`, allowing `nan` or `inf` to produce invalid JSON.
  - **Fix:** Substitute `0.0` (or `null`) when `!isfinite(v)`.
- **`src/common/mwm_ipc_proto.c:266-282`** — Plain-text IPC parser splits into `cmd`, `arg1`, `arg2` only, splitting `exec foo bar baz` across `arg1`/`arg2` instead of keeping the command intact as JSON mode does, and never populates `arg3`.
  - **Fix:** For `MWM_IPC_CMD_EXEC`, copy the entire trimmed remainder into `arg1` (matching JSON semantics).
- **`src/common/mwm_mpris.c:60-72`** — Synchronous `sd_bus_get_property_string()` is called per MPRIS player with a 150 ms timeout each; several stalled players compound blocking latency in the caller.
  - **Fix:** Cap total scan budget (e.g., 200 ms across all players) or probe asynchronously.

## Low / Warnings / Hygiene

- **`src/common/modernwm-common.c:106`** — `modernwm_write_file_atomic()` fsyncs the temp file but does not `fsync()` the parent directory after `rename()`.
- **`src/common/modernwm-common.c:279-295`** — `modernwm_json_extract_str()` ignores `\uXXXX` escapes (emits literal `uXXXX`) and silently truncates strings exceeding `cap - 1` while still returning `true`.
- **`src/common/modernwm-common.c:372-375`, `406-411`** — `scan_wallpaper_dir()` uses `stat()` (follows directory symlinks, risking duplicate traversal up to depth 2) and `modernwm_scan_wallpapers()` does not check `snprintf()` truncation.
- **`src/common/modernwm-img.c:457-460`, `467-470`** — TOCTOU: `modernwm_img_load_argb()` closes `fp` and reopens `path` by filename in PNG/JPEG loaders instead of decoding from the open stream/fd.
- **`src/common/mwm_backlight.c:142`, `163`** — `write()` does not retry `EINTR`; `(uint32_t)value` casts `long` without checking `0 <= value <= UINT32_MAX`.
- **`src/common/mwm_ipc_proto.c:1-2`, `318`** — Unconditional `#define _GNU_SOURCE` causes `-Wmacro-redefined` when `-D_GNU_SOURCE` is passed on the compiler command line; `#include <time.h>` is placed mid-file at line 318 instead of with top includes.
- **`src/common/mwm_sandbox_policy.c:315-320`** — `wipe_dir_fd()` does not mark `status = MWM_ERR_IO` if `openat()` fails on a subdirectory (e.g., a `0000`-mode dir created inside the sandbox).
