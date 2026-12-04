# MMENU Module Audit (`src/mmenu/`)

Scope: `mmenu.c` (audit only — no code modified).

## High

- **`src/mmenu/mmenu.c:763-765,901-906`** — Return values of `cairo_image_surface_create_for_data()`, `cairo_create()`, `pango_cairo_create_layout()`, `wl_shm_create_pool()`, and `wl_shm_pool_create_buffer()` are unchecked before dereference (`wl_buffer_add_listener(NULL, ...)` / `wl_surface_attach(app->surface, NULL, ...)` crashes on OOM or Wayland failure).
  - **Fix:** Check every Cairo/Pango/Wayland creation result and release `fd`/`mmap` cleanly on error.
- **`src/mmenu/mmenu.c:1112-1128`** — Main event loop calls `wl_display_flush()` -> `poll()` -> `wl_display_dispatch()` without `wl_display_prepare_read()` / `wl_display_dispatch_pending()`. Events already queued in libwayland's read buffer do not wake `poll()`, causing input lag or missed clicks/keys.
  - **Fix:** Use the `wl_display_prepare_read()` + `wl_display_dispatch_pending()` + `poll()` + `wl_display_read_events()`/`cancel_read()` loop.

## Medium

- **`src/mmenu/mmenu.c:136-146`** — `parse_hex()` only checks `strlen(p) < 6` and silently accepts trailing characters.
  - **Fix:** Require exactly 6 valid hex characters.
- **`src/mmenu/mmenu.c:302-329`** — `find_ipc_socket()` falls back to `/tmp` and stops at the first UID-owned `modernwm-ipc-*.sock` entry without probing `connect()`, so a stale socket from a dead compositor breaks all menu actions.
  - **Fix:** Verify `connect()` succeeds before selecting a candidate socket.
- **`src/mmenu/mmenu.c:379-406`** — `fetch_workspaces()` uses naive `strchr(p, '}')` / `strchr(n, '"')` scanning, breaking when workspace names contain escaped quotes (`\"`) or `}`.
  - **Fix:** Parse JSON strings respecting backslash escapes and balanced object braces.
- **`src/mmenu/mmenu.c:452`** — Blocking `waitpid(p, NULL, 0)` does not retry on `EINTR`.
  - **Fix:** Loop `while (waitpid(p, NULL, 0) < 0 && errno == EINTR) {}`.
- **`src/mmenu/mmenu.c:455-471,537-544`** — Terminal exec-flag handling is inconsistent: `spawn_in_terminal()` (`lines 460-465`) handles `wezterm` (`start --`) but not `gnome-terminal`/`kgx`/`ptyxis` (`--`), whereas `MMENU_ACT_FILES` (`lines 539-544`) handles `gnome-terminal`/`kgx`/`ptyxis` but not `wezterm`.
  - **Fix:** Consolidate terminal launch flag selection into one shared helper covering `wezterm`, `gnome-terminal`/`kgx`/`ptyxis`, and `-e` terminals.
- **`src/mmenu/mmenu.c:553-557`** — When no GUI or TUI file manager is found, IPC runs `"xdg-open ."` (opening the compositor's working directory) while the fallback opens `$HOME`.
  - **Fix:** Pass the resolved home path consistently (or use `xdg-open ~` / `$HOME`).
- **`src/mmenu/mmenu.c:736-745`** — `create_shm_file()` fallback uses `mkstemp()` + non-atomic `fcntl(FD_CLOEXEC)` instead of `mkostemp(tmpl, O_CLOEXEC)`.
  - **Fix:** Use `mkostemp(tmpl, O_CLOEXEC)`.
- **`src/mmenu/mmenu.c:912-919`** — `layer_configure()` ignores compositor-provided `w`/`h` and always renders at fixed `460x430`, which can violate layer-shell configure sizes on constrained outputs.
  - **Fix:** Adopt non-zero `w`/`h` from `layer_configure` (or clamp layout within them).
- **`src/mmenu/mmenu.c:1000-1005`** — `kbd_key()` checks raw evdev scancodes (`KEY_ESC`/`KEY_Q`) without xkbcommon translation, mis-mapping `Q` on non-QWERTY layouts.
  - **Fix:** Resolve keysyms with xkbcommon (or limit raw check to `KEY_ESC`).
- **`src/mmenu/mmenu.c:1017-1043,1130-1132`** — `seat_caps()` never destroys `pointer`/`keyboard` on capability loss and does not check `wl_seat_get_*` for NULL; `reg_global()` overwrites singletons without duplicate checks; exit leaks `pointer`, `keyboard`, `seat`, `shm`, `compositor`, `layer_shell`, and `registry` proxies.
  - **Fix:** Null-check proxy getters, handle capability removal, and destroy all bound proxies before `wl_display_disconnect()`.

## Low / Warnings / Hygiene

- **`src/mmenu/mmenu.c:11-13`** — Unconditional `#define _GNU_SOURCE` / `_DEFAULT_SOURCE` / `_POSIX_C_SOURCE` triggers `-Wmacro-redefined` if supplied via `CFLAGS`.
  - **Fix:** Wrap feature-test macros in `#ifndef ... #endif`.
- **`src/mmenu/mmenu.c:710-719`** — `draw_label()` parses and frees a `PangoFontDescription` on every text draw call.
  - **Fix:** Cache the small set of font descriptions used by `render_mmenu()`.
- **`src/mmenu/mmenu.c:1038`** — Binds `wl_seat` v5 while populating v8/v9 pointer listener callbacks (`ptr_axis_120`, `ptr_axis_rel`).
  - **Fix:** Match bound `wl_seat` version to the listener version (or remove unused v8/v9 stubs).
- **`src/mmenu/mmenu.c:1059`** — `SIGTERM`/`SIGINT` are not caught to set `app.running = false`, skipping clean Wayland teardown when killed externally.
  - **Fix:** Install a signal handler that clears `app.running` (via `volatile sig_atomic_t`).
