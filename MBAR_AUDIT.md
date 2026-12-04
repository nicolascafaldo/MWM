# MBAR Module Audit (`src/mbar/`)

Scope: `mbar.c` (audit only — no code modified).

## High

- **`src/mbar/mbar.c:1198-1211,1450-1456`** — `stride = w * 4` and `size = (size_t)stride * (size_t)h` lack bounds/overflow checks on compositor-supplied `w`/`h` (`line 1466`) and truncate `size` to `int32_t` for `wl_shm_create_pool()`; return values of `cairo_image_surface_create_for_data()`, `cairo_create()`, `pango_cairo_create_layout()`, `wl_shm_create_pool()`, and `wl_shm_pool_create_buffer()` are unchecked before dereference.
  - **Fix:** Validate `w`/`h` bounds against `INT32_MAX / 4`, check Cairo/Pango/Wayland creation results, and clean up `fd`/mappings on failure.
- **`src/mbar/mbar.c:1714-1717`** — Unchecked NULL returns from `wl_compositor_create_surface()` and `zwlr_layer_shell_v1_get_layer_surface()` before `zwlr_layer_surface_v1_add_listener()`.
  - **Fix:** Check both handles for NULL and exit cleanly if allocation fails.
- **`src/mbar/mbar.c:1779-1791`** — Main loop calls `wl_display_flush()` -> `poll()` -> `wl_display_dispatch()` without `wl_display_prepare_read()` / `wl_display_dispatch_pending()`. Events already buffered inside libwayland will not trigger `poll()`, delaying pointer/configure handling by up to 1 second.
  - **Fix:** Use the standard `while (wl_display_prepare_read(d) != 0) wl_display_dispatch_pending(d);` + `wl_display_flush()` + `poll()` + `wl_display_read_events()`/`cancel_read()` pattern.
- **`src/mbar/mbar.c:369,1697-1734`** — `[status_bar] enabled` is parsed into `app.cfg.enabled` (`line 369`) but never honored; `mbar` still maps its layer-shell surface and reserves an exclusive zone even when `enabled = false`.
  - **Fix:** Exit (or unmap/hide the layer surface and drop exclusive zone) when `app.cfg.enabled` is false, including on `SIGUSR2` reload.

## Medium

- **`src/mbar/mbar.c:226-237`** — `parse_hex_rgb()` only checks `strlen(p) < 6` and silently accepts trailing garbage (e.g., `#112233xyz`).
  - **Fix:** Require exactly 6 hex digits (`strlen(p) == 6` and all `isxdigit`).
- **`src/mbar/mbar.c:436-462`** — `find_ipc_socket()` falls back to `/tmp` and stops at the first UID-owned `modernwm-ipc-*.sock` file without testing connectivity, so a stale leftover socket prevents finding an active compositor.
  - **Fix:** Probe candidates with `connect()` (or select the newest live socket) before returning.
- **`src/mbar/mbar.c:515-542`** — `parse_ipc_workspaces()` parses JSON via `strchr(p, '}')` and `strchr(nkey, '"')`, breaking if a workspace name contains escaped quotes (`\"`) or a `}` character.
  - **Fix:** Scan JSON strings respecting backslash escapes and balanced object braces.
- **`src/mbar/mbar.c:550-554,763-822`** — Every 2 seconds on the UI loop, `poll_ipc_state()` performs two synchronous IPC calls (up to 600 ms total, fixed 8 KiB buffer) and `poll_metrics()` forks `wpctl` and polls synchronously up to 200 ms, causing UI stalls if the compositor or PipeWire is busy.
  - **Fix:** Poll `wpctl` asynchronously via the main `poll()` loop and handle IPC reads non-blockingly (or dynamically size the IPC reply buffer).
- **`src/mbar/mbar.c:600-604`** — `dt - di` can underflow `uint64_t` if `/proc/stat` idle/iowait counters jitter (`di > dt`), producing bogus CPU percentages; `cpu_pct` is also unclamped.
  - **Fix:** Clamp `di = (di > dt) ? dt : di` and clamp `m->cpu_pct` to `0..100`.
- **`src/mbar/mbar.c:642-651`** — GPU sysfs scan `break`s after the first `card%d` with a readable `gpu_busy_percent` file even if `fscanf()` fails, skipping subsequent GPUs.
  - **Fix:** Only `break` when `fscanf(fp, "%d", &pct) == 1`.
- **`src/mbar/mbar.c:808-811,892`** — Blocking `waitpid(pid, ..., 0)` calls do not retry on `EINTR`.
  - **Fix:** Wrap `waitpid()` in `while (waitpid(...) < 0 && errno == EINTR) {}`.
- **`src/mbar/mbar.c:895-911`** — `spawn_in_terminal()` only handles `wezterm` (`start --`) and defaults all other `$TERMINAL` values to `-e`, failing for `gnome-terminal`, `kgx`, and `ptyxis` (which require `--`).
  - **Fix:** Use `--` for `gnome-terminal`/`kgx`/`ptyxis` as done in the compositor.
- **`src/mbar/mbar.c:1167-1176`** — Fallback `mkstemp()` sets `FD_CLOEXEC` non-atomically via `fcntl()` instead of `mkostemp(tmpl, O_CLOEXEC)`.
  - **Fix:** Use `mkostemp(tmpl, O_CLOEXEC)`.
- **`src/mbar/mbar.c:1628-1654,1794-1796`** — `seat_caps()` never destroys `app->pointer` when pointer capability disappears; `wl_seat` is bound at v5 while v8/v9 pointer listeners are registered; shutdown leaks `pointer`, `seat`, `shm`, `compositor`, `layer_shell`, and `registry` proxies.
  - **Fix:** Handle capability removal in `seat_caps()` and destroy all bound Wayland proxies before `wl_display_disconnect()`.

## Low / Warnings / Hygiene

- **`src/mbar/mbar.c:11-13`** — Unconditional `#define _GNU_SOURCE` / `_DEFAULT_SOURCE` / `_POSIX_C_SOURCE` triggers `-Wmacro-redefined` if defined in `CFLAGS`.
  - **Fix:** Guard feature-test macros with `#ifndef ... #endif`.
- **`src/mbar/mbar.c:186`** — Unused field `time_t last_ipc_sec;` in `MbarApp`.
  - **Fix:** Remove the unused field.
- **`src/mbar/mbar.c:658-684`** — Misaligned indentation inside `if (cfg->show_battery)`.
  - **Fix:** Re-indent the block consistently.
- **`src/mbar/mbar.c:1093,1128`** — `pango_font_description_from_string()` is allocated and freed per pill on every redraw.
  - **Fix:** Create the regular and bold `PangoFontDescription` instances once per frame (or cache them on `MbarApp`).
- **`src/mbar/mbar.c:1252-1254`** — `atoi(app->workspaces[i].name) != app->workspaces[i].index + 1` misclassifies names starting with a number (e.g., `"1dev"`) as numeric-only names.
  - **Fix:** Compare formatted index string with `strcmp()` instead of `atoi()`.
