# MNOTIFY Module Audit (`src/mnotify/`)

Scope: `mnotify.c` (audit only — no code modified).

## High

- **`src/mnotify/mnotify.c:761-777,936-943`** — `stride = w * 4` and `size = (size_t)stride * (size_t)h` have no upper-bound or signed-overflow check on compositor-supplied `surface_w`/`surface_h` (`lines 953-954`) and truncate `size` to `int32_t` in `wl_shm_create_pool()`; `cairo_image_surface_create_for_data()` and `cairo_create()` statuses are unchecked before drawing.
  - **Fix:** Clamp/validate `w`/`h` against `INT32_MAX / 4`, check Cairo surface/context status, and clean up `munmap`/`fd` on error.
- **`src/mnotify/mnotify.c:655-661`** — `create_shm_file()` fallback uses `mkstemp("/tmp/mnotify-shm-XXXXXX")` without `O_CLOEXEC`.
  - **Fix:** Use `mkostemp(tmpl, O_CLOEXEC)` (and prefer `$XDG_RUNTIME_DIR` before `/tmp`).
- **`src/mnotify/mnotify.c:1420-1423`** — When `wl_display_flush()` returns `-1` with `errno == EAGAIN`, `POLLOUT` is not added to `pfds[0]`, which can stall outbound Wayland commits until an inbound event arrives.
  - **Fix:** Add `POLLOUT` to `pfds[0].events` whenever `wl_display_flush()` returns `EAGAIN`.

## Medium

- **`src/mnotify/mnotify.c:160-171`** — `parse_hex_rgb()` only checks `strlen(p) < 6`, accepting trailing garbage past 6 hex digits.
  - **Fix:** Require exact length 6 with all hex characters.
- **`src/mnotify/mnotify.c:317-326`** — `sanitize_notif_text()` enters `in_tag = true` on any bare `<` and discards everything until `>`, truncating plain-text notifications containing `<` without a closing `>` (e.g., `"Temp < 60C"`).
  - **Fix:** Only strip `<...>` when a matching `>` exists ahead (and begins with a valid tag/slash character); otherwise emit `<` literally.
- **`src/mnotify/mnotify.c:682-705,845-928`** — `measure_text_height()` and `render_toasts()` do not check `pango_cairo_create_layout()` or `pango_font_description_from_string()` for NULL, and recreate throwaway `1x1` Cairo surfaces and Pango layouts/font descriptions on every measurement/draw.
  - **Fix:** Null-check Pango allocations and reuse a persistent measurement context and cached font descriptions.
- **`src/mnotify/mnotify.c:1130-1133,1151-1161`** — `wl_seat_get_pointer()` return value is unchecked; `registry_global()` overwrites `compositor`, `shm`, and `layer_shell` without guarding against duplicate globals.
  - **Fix:** Check `app->pointer != NULL` and ignore duplicate singleton globals.
- **`src/mnotify/mnotify.c:1210-1220`** — `--send` parses `-t`/`--timeout`, `-r`/`--replace`, and `-V`/`--value` using `strtol`/`strtoul` without validating `endptr`; non-numeric input like `-t abc` silently parses as `0` (creating a never-expiring persistent notification).
  - **Fix:** Validate `endptr` and `errno` on numeric CLI flags and exit with usage error on invalid numbers.
- **`src/mnotify/mnotify.c:1320-1323`** — `signal()` installs handlers with `SA_RESTART` on glibc, so `SIGTERM`/`SIGINT`/`SIGUSR2` do not immediately interrupt `poll()`, delaying exit/reload by up to 1 second.
  - **Fix:** Register handlers using `sigaction()` without `SA_RESTART`.
- **`src/mnotify/mnotify.c:1348-1384`** — Early D-Bus initialization failure paths leak bound Wayland proxies (`registry`, `compositor`, `shm`, `seat`, `pointer`, `layer_shell`) before `wl_display_disconnect()`.
  - **Fix:** Route all failure exits through a unified cleanup path.
- **`src/mnotify/mnotify.c:1410-1415,1433`** — Whenever any timed notification is active, `app.dirty = true` allocates a new SHM `memfd` and redraws the entire toast stack via PangoCairo every 100 ms (10 FPS), causing avoidable CPU/memory churn; `sd_bus_get_timeout()` is also ignored.
  - **Fix:** Redraw only when the progress bar pixel width actually changes (or at a coarser interval) and fold `sd_bus_get_timeout()` into `poll()` timeout.

## Low / Warnings / Hygiene

- **`src/mnotify/mnotify.c:1-3`** — Unconditional `#define _GNU_SOURCE` / `_DEFAULT_SOURCE` / `_POSIX_C_SOURCE` triggers `-Wmacro-redefined` if provided via `CFLAGS`.
  - **Fix:** Wrap feature-test macros in `#ifndef ... #endif`.
- **`src/mnotify/mnotify.c:431`** — `GetCapabilities` advertises `"persistence"` even though dismissed/expired notifications are not stored in a history log.
  - **Fix:** Remove `"persistence"` from `GetCapabilities` unless notification history persistence is implemented.
- **`src/mnotify/mnotify.c:1310-1318`** — No `--version` / `-v` CLI option (unlike other ModernWM utilities).
  - **Fix:** Add `-v`/`--version` handling printing `mnotify` and `MODERNWM_VERSION`.
