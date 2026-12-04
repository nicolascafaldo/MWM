# MSHOT Module Audit (`src/mshot/`)

Scope: `src/mshot/mshot.c` (audit only — no code modified).

## High

- **`src/mshot/mshot.c:329-342,398-406,552-553`** — `render_selection_overlay()` computes `stride = app->sel_w * 4` and `size = (size_t)stride * (size_t)app->sel_h` without bounds/overflow validation on `sel_w`/`sel_h`, truncates `size` to `int32_t`, and does not check `NULL`/status from `cairo_image_surface_create_for_data()`, `cairo_create()`, `wl_shm_create_pool()`, or `wl_shm_pool_create_buffer()`.
  - **Fix:** Validate `sel_w`/`sel_h` against safe bounds (`<= 16384`, `size <= INT32_MAX`) and check every Cairo/Wayland allocation before use.
- **`src/mshot/mshot.c:614-623`** — `start_frame_copy()` does not check `wl_shm_create_pool()` or `wl_shm_pool_create_buffer()` for `NULL` before passing `app->cap_buf` to `zwlr_screencopy_frame_v1_copy()`.
  - **Fix:** Verify `pool != NULL` and `app->cap_buf != NULL`, cleaning up `app->cap_data` and setting `app->failed = true` on failure.
- **`src/mshot/mshot.c:916-927,953-961`** — Unchecked `NULL` returns from `wl_compositor_create_surface()`, `zwlr_layer_shell_v1_get_layer_surface()`, `zwlr_screencopy_manager_v1_capture_output_region()`, and `zwlr_screencopy_manager_v1_capture_output()` before attaching listeners.
  - **Fix:** Check each created proxy for `NULL` and abort cleanly with an error message.
- **`src/mshot/mshot.c:243-248,896-908,953-956`** — `out_geometry()` discards each output's global `(x, y)` origin; on multi-monitor layouts where `chosen` is not at `(0, 0)`, global IPC window rectangles (`--window` and hover-snap) are passed directly to output-local `capture_output_region()` on `chosen->wl_out`, capturing the wrong area or failing.
  - **Fix:** Store each output's logical/global `(x, y)` (e.g. via `xdg-output` or `wl_output.geometry`), match the output containing the window, and subtract the output origin before calling `capture_output_region()`.
- **`src/mshot/mshot.c:131,135,803,969-980`** — When `HOME` is unset, default output falls back to world-writable `/tmp/Pictures/Screenshots` (`0755`), and `cairo_surface_write_to_png()` follows symlinks at `out_path`.
  - **Fix:** Refuse `/tmp` fallback (or create a `0700` user-owned directory via `mkdtemp`) and write via `open(..., O_CREAT | O_EXCL | O_NOFOLLOW, 0600)` + `cairo_surface_write_to_png_stream()`.

## Medium

- **`src/mshot/mshot.c:177-193`** — `query_ipc_windows()` connects to `$MODERNWM_IPC_SOCK` without verifying `lstat()` (`S_ISSOCK` and `st_uid == getuid()`).
  - **Fix:** Validate `$MODERNWM_IPC_SOCK` with `lstat()` and require a socket owned by `getuid()` before connecting.
- **`src/mshot/mshot.c:211-229`** — `query_ipc_windows()` splits JSON window objects using raw `strchr(p, '{')` / `strchr(p, '}')`; any window title containing `{` or `}` breaks object framing and corrupts parsed coordinates.
  - **Fix:** Skip quoted JSON strings (respecting `\"` escapes) when scanning for `{` and `}` delimiters.
- **`src/mshot/mshot.c:419,437,455`** — `render_selection_overlay()` creates a brand-new full-screen `memfd` + `mmap` + Cairo surface on every `wl_pointer.motion` event without `wl_surface_frame` throttling or buffer reuse, risking lag and FD pressure on high-polling-rate mice.
  - **Fix:** Reuse a double-buffered `wl_shm` pool and schedule redraws via `wl_surface_frame` callbacks.
- **`src/mshot/mshot.c:531-538,697-721`** — `seat_caps()` never destroys `pointer`/`keyboard` when capabilities are removed and skips `NULL` checks on `wl_seat_get_*`; `reg_global()` overwrites singletons without duplicate checks, and `reg_global_remove()` ignores output hot-unplug (leaving stale `wl_output` pointers).
  - **Fix:** Release `pointer`/`keyboard` when capability bits clear, track global `name` IDs in `MshotOutput` to remove unplugged outputs, and guard singleton bindings.
- **`src/mshot/mshot.c:884-891,896-908`** — An unmatched `--output NAME` silently falls back to `outputs[0]`, and `--window` with no focused window or IPC failure silently captures the full output instead of reporting an error.
  - **Fix:** Exit non-zero with a clear diagnostic when an explicitly requested `--output` or `--window` target cannot be resolved.
- **`src/mshot/mshot.c:949-950`** — `nanosleep()` (35 ms) does not retry on `EINTR` and relies on an arbitrary sleep rather than compositor frame synchronization after unmapping the overlay.
  - **Fix:** Perform a `wl_display_roundtrip()` (or wait for a frame callback) and loop `nanosleep` on `EINTR` if a short settle delay is kept.
- **`src/mshot/mshot.c:966-980`** — `snprintf()` truncation when formatting `dir` and `out_path` is unchecked.
  - **Fix:** Check `n < 0 || (size_t)n >= sizeof(buf)` and fail cleanly on truncation.
- **`src/mshot/mshot.c:911,936,945,1003-1006`** — Shutdown and early exits leak `outputs[].wl_out`, `pointer`, `keyboard`, `seat`, `layer_shell`, `screencopy`, `shm`, `compositor`, and `registry` proxies.
  - **Fix:** Centralize proxy teardown in a `cleanup()` helper invoked on all exit paths.

## Low / Warnings / Hygiene

- **`src/mshot/mshot.c:13-15`** — Unconditional `#define _GNU_SOURCE`, `_POSIX_C_SOURCE`, and `_DEFAULT_SOURCE` trigger `-Wmacro-redefined` if provided via `CFLAGS`.
  - **Fix:** Guard each feature-test macro with `#ifndef`.
- **`src/mshot/mshot.c:52-54,253-263`** — `MshotOutput.width`, `height`, and `scale` are populated by `wl_output` listeners but never read (high-DPI scaling is also ignored).
  - **Fix:** Use `scale` for HiDPI overlay rendering and output coordinate scaling, or remove unused fields.
- **`src/mshot/mshot.c:834-862`** — CLI parser has no `--version` / `-v` option.
  - **Fix:** Add `-v` / `--version` printing `MODERNWM_VERSION`.
- **`src/mshot/mshot.c:962`** — Blocking `wl_display_dispatch()` has no `SIGINT`/`SIGTERM` handler or capture timeout.
  - **Fix:** Install signal handlers and use `poll()` with a bounded timeout around `wl_display_prepare_read()` / `wl_display_read_events()`.
