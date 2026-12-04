# MLOCK Module Audit (`src/mlock/`)

Scope: `mlock.c` (audit only — no code modified).

## High

- **`src/mlock/mlock.c:444-503,1205-1208,1368-1374`** — `main()` sets `SIG_IGN` for `SIGTERM`/`SIGINT`/`SIGHUP` (`lines 1205-1207`), which the forked PAM worker child inherits. On exit while PAM is running, the parent sends `kill(app.pam_pid, SIGTERM)` (`line 1370`) and blocks in `waitpid(app.pam_pid, NULL, 0)` — deadlocking if PAM is stuck because the child ignores `SIGTERM`.
  - **Fix:** Restore `SIG_DFL` for `SIGTERM`/`SIGINT`/`SIGHUP` immediately in the PAM child after `fork()`, and escalate to `SIGKILL` after a short timeout on parent teardown.
- **`src/mlock/mlock.c:411-428,536-539`** — `pw_pipe` and `res_pipe` are created with `pipe()` instead of `pipe2(..., O_CLOEXEC)`, and the `/tmp` fallback in `create_shm_file()` uses `mkstemp()` without `O_CLOEXEC`. Any helper executed by PAM (e.g., `unix_chkpwd`) inherits these FDs, potentially holding `res_pipe[1]` open or exposing SHM buffers.
  - **Fix:** Use `pipe2(..., O_CLOEXEC)` for both pipes and `mkostemp(tmpl, O_CLOEXEC)` in `create_shm_file()`.
- **`src/mlock/mlock.c:740-754,889-898`** — `stride = out->width * 4` and `size = (size_t)stride * (size_t)out->height` lack upper-bound/overflow checks on compositor-supplied `width`/`height` (`line 918`) and truncate `size` to `int32_t` in `wl_shm_create_pool()`; `cairo_image_surface_create_for_data()` and `cairo_create()` statuses are unchecked before drawing.
  - **Fix:** Validate `width`/`height` against `INT32_MAX / 4`, check Cairo surface/context status, and clean up `munmap`/`fd` on error.
- **`src/mlock/mlock.c:1254-1255`** — Unchecked NULL return from `ext_session_lock_manager_v1_lock(app.lock_mgr)` before `ext_session_lock_v1_add_listener()`.
  - **Fix:** Check `app.lock != NULL` and fail cleanly if lock creation fails.
- **`src/mlock/mlock.c:1376-1391`** — `ext_session_lock_v1_unlock_and_destroy(app.lock)` (and `ext_session_lock_v1_destroy`) is called before destroying child `ext_session_lock_surface_v1` objects (`line 1388`), violating strict `ext-session-lock-v1` object destruction ordering.
  - **Fix:** Destroy all `lock_surface` and `surface` objects before destroying `app.lock` (or destroy `lock_surface` immediately before `unlock_and_destroy` per protocol requirements).

## Medium

- **`src/mlock/mlock.c:174-185`** — `parse_hex_rgb()` only checks `strlen(p) < 6`, silently accepting trailing garbage after 6 hex digits.
  - **Fix:** Require exact 6 hex characters.
- **`src/mlock/mlock.c:335-346`** — `load_config()` skips per-color overrides (`ov_*`) whenever a named palette preset is set (`if (...) apply_palette_preset(); else { apply ov_* }`), diverging from `mbar.c` and the compositor where custom colors override the chosen preset.
  - **Fix:** Apply the preset first, then apply any explicit `ov_*` color overrides unconditionally.
- **`src/mlock/mlock.c:474`** — PAM service falls back only to `"system-auth"` when `/etc/pam.d/mlock` is absent; non-RHEL/Fedora distros (Debian, Ubuntu, Arch) lack `system-auth`, causing every unlock attempt to fail.
  - **Fix:** Probe `/etc/pam.d/mlock`, then `/etc/pam.d/system-auth`, then `/etc/pam.d/login` (or `common-auth`).
- **`src/mlock/mlock.c:663-672,712-715`** — `ensure_output_bg()` does not check `cairo_surface_status(qs)` on the temporary blurred surface; `draw_centered_text()` does not check `pango_cairo_create_layout()` or `pango_font_description_from_string()` for NULL.
  - **Fix:** Guard Cairo/Pango creation returns before rendering.
- **`src/mlock/mlock.c:1115,1137-1147`** — `wl_seat_get_keyboard()` return value is unchecked; `registry_global()` overwrites `compositor`, `shm`, and `lock_mgr` without guarding against duplicate globals (leaking earlier proxies).
  - **Fix:** Check `app->keyboard != NULL` before adding listeners and ignore duplicate singleton globals (or destroy prior proxies).
- **`src/mlock/mlock.c:1272-1274`** — `waykey_ctrl_lock(getuid())` runs synchronously on the main thread before entering the render/event loop, delaying initial lock-screen presentation if `waykeyd` is unresponsive.
  - **Fix:** Render and commit initial lock surfaces first (or trigger `waykey_ctrl_lock()` asynchronously).
- **`src/mlock/mlock.c:1302-1305`** — When `wl_display_flush()` returns `-1` with `errno == EAGAIN`, `POLLOUT` is not added to `pfds[0]`, potentially stalling outbound Wayland requests until an inbound event wakes `poll()`.
  - **Fix:** Add `POLLOUT` to `pfds[0].events` whenever `wl_display_flush()` returns `EAGAIN`.

## Low / Warnings / Hygiene

- **`src/mlock/mlock.c:1-3`** — Unconditional `#define _GNU_SOURCE` / `_DEFAULT_SOURCE` / `_POSIX_C_SOURCE` triggers `-Wmacro-redefined` if provided via `CFLAGS`.
  - **Fix:** Wrap feature-test macros in `#ifndef ... #endif`.
- **`src/mlock/mlock.c:1203`** — No `--help` / `--version` CLI argument support (unlike other ModernWM tools).
  - **Fix:** Accept `int argc, char **argv` and handle `--help` / `--version`.
- **`src/mlock/mlock.c:1263-1270`** — Early lock-rejection exit leaks bound Wayland proxies and `outputs[]` surfaces and skips `munlock(app.pw_buf, sizeof(app.pw_buf))`.
  - **Fix:** Jump to the unified cleanup block at the end of `main()`.
