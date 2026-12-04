# MWM-CONFIG Module Audit (`src/mwm-config/`)

Scope: `src/mwm-config/mwm-config-cli.h`, `src/mwm-config/mwm-config-cli.c`, `src/mwm-config/mwm-config-wayland.c` (audit only — no code modified).

## High

- **`src/mwm-config/mwm-config-wayland.c:2958-2966`** — `apply_wallpaper_live()` sends `set_wallpaper <mode> <path>` (and `set_wallpaper solid none`), reversing the `<path> [mode]` argument order expected by the compositor's `parse_set_wallpaper_args()` (`src/compositor/mwm_ipc.c:74-101`), so live wallpaper selection and clearing from the Wayland GUI always pass a bogus path to the compositor.
  - **Fix:** Format the command as `set_wallpaper "<path>" <mode>` (and `set_wallpaper none solid` when clearing) to match `mwm_ipc.c`.
- **`src/mwm-config/mwm-config-cli.c:306-310,921,930-938,948-963,1010-1058`** — `write_full_config()` writes user-editable strings (`wallpaper_path`, `icc_profile`, `drm_devices`, `cursor_theme`, `menu_command`, `lock_command`, `lock_wallpaper_path`, `kb_*`, `rules[].match`) inside double quotes without escaping `"`, `\`, or newlines (and `format_rule_line()` does not sanitize `;` or `"` in `r->match`), enabling config corruption or key/section injection on save.
  - **Fix:** Escape `\`, `"`, and strip `\r`/`\n` in a shared quoted-string serializer used for every string field in `write_full_config()`.
- **`src/mwm-config/mwm-config-cli.c:1157-1195`** — `send_ipc_command()` falls back to scanning world-writable `/tmp` for `modernwm-ipc-*.sock` when `$MODERNWM_IPC_SOCK` and `$XDG_RUNTIME_DIR` are unset, and connects without checking `lstat()` (`S_ISSOCK` and `st_uid == getuid()`), allowing local IPC socket spoofing.
  - **Fix:** Validate the socket path with `lstat()` (`S_ISSOCK` and `st_uid == getuid()`) before connecting, and avoid scanning `/tmp` directly.
- **`src/mwm-config/mwm-config-cli.c:1105-1131`** — `save_config_atomic_file()` opens a predictable temp file (`%s.tmp.%ld`) via `fopen(tmp_path, "w")`, following symlinks and using default umask permissions rather than `O_CREAT | O_EXCL | O_NOFOLLOW` with `0600`.
  - **Fix:** Create the temp file with `mkstemp()` (or `open(..., O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600)`) and wrap it with `fdopen()`.
- **`src/mwm-config/mwm-config-cli.c:1229-1261`** — `signal_compositor_usr2()` scans `/proc` and sends `SIGUSR2` to any process named `modernwm-compositor`, `mbar`, or `mnotify` without verifying `st_uid == getuid()` (or session ownership), signaling unrelated sessions when multiple instances exist.
  - **Fix:** Check `stat("/proc/<pid>")` ownership (`st_uid == getuid()`) and prefer IPC `reload` first, falling back to signaling only user-owned session processes.
- **`src/mwm-config/mwm-config-wayland.c:329-364,809-811,1697,1730-1733`** — `shm_buf_ensure()` computes `stride = (size_t)w * 4u` and `sz = stride * (size_t)h` without upper-bound or `INT32_MAX` overflow checks before casting to `int32_t`; `render_gui_frame()` and `render_cursor_buffer()` do not check `cairo_image_surface_create_for_data()` or `cairo_create()` for errors/`NULL`.
  - **Fix:** Validate `w`, `h`, and `sz <= INT32_MAX` in `shm_buf_ensure()` and verify Cairo surface/context status before drawing.
- **`src/mwm-config/mwm-config-wayland.c:3842-3851,3952-3966,4020-4036`** — Unchecked `NULL` returns from `wl_display_get_registry()`, `wl_registry_bind()`, `wl_compositor_create_surface()`, `xdg_wm_base_get_xdg_surface()`, `xdg_surface_get_toplevel()`, `wl_seat_get_pointer()`, and `wl_seat_get_keyboard()` before attaching listeners or invoking requests.
  - **Fix:** Check every Wayland proxy creation/bind return value for `NULL` and tear down cleanly on failure.
- **`src/mwm-config/mwm-config-wayland.c:3963-3967,3883-3891,4104-4123`** — Bound `wl_output` proxies are never stored or destroyed (leaking on exit and ignoring hot-unplug in `registry_global_remove()`), and `output_scale()` only ratchets `app->output_scale` upward without tracking `wl_surface.enter`/`leave`, mis-scaling on mixed-DPI displays.
  - **Fix:** Track bound outputs by registry `name`, destroy them on removal/shutdown, and derive `output_scale` from the surface's active outputs.

## Medium

- **`src/mwm-config/mwm-config-cli.c:612-628`** — Comment stripping in `load_config()` uses a `#` heuristic that truncates any value containing `#` (file paths, regex rules, custom keybind commands, or non-6-digit hex) unless immediately followed by 6 hex digits after `"`, `=`, or space.
  - **Fix:** Strip `#` comments only outside double-quoted string literals.
- **`src/mwm-config/mwm-config-cli.c:635-638,685-692,916-1089`** — Seeing `[decoration]` clears the default terminal rule even if no `rule =` lines appear; `[outputs]` and `[includes]` are silently capped at 16 lines; unknown sections/keys and comments are dropped on save; and `[session]`, `[sandbox]`, and `kb_toggle_sandbox` have no UI controls in either the TUI or Wayland GUI (`mwm-config-cli.c:2134-2148`, `mwm-config-wayland.c:1491-1505`).
  - **Fix:** Clear default rules only when at least one `rule =` entry is parsed (or support an explicit reset), increase/dynamically size preserved lines, and expose `kb_toggle_sandbox`, `[session]`, and `[sandbox]` controls in the UI.
- **`src/mwm-config/mwm-config-cli.c:3104-3218,3248-3254`** — `handle_wallpaper_cli()` checks `argv[1]` directly even though `main()` calls it from a loop over `argv[i]`; passing any option before a wallpaper flag (e.g. `--cli --get-wallpaper`) causes `handle_wallpaper_cli()` to return `-1` (exit code 255).
  - **Fix:** Pass `argc - i` and `argv + i` (or index `i`) into `handle_wallpaper_cli()`.
- **`src/mwm-config/mwm-config-cli.c:3118-3119`** — `--get-wallpaper` fallback formats `state.wallpaper_path` directly into a JSON string without escaping `"` or `\`, emitting malformed JSON for paths with quotes or backslashes.
  - **Fix:** JSON-escape `state.wallpaper_path` before printing.
- **`src/mwm-config/mwm-config-cli.c:1627-1632`** — `flush_canvas()` aborts its `write(STDOUT_FILENO, ...)` loop on `w <= 0` without retrying `EINTR`/`EAGAIN`, risking corrupted terminal escape sequences on `SIGWINCH`.
  - **Fix:** Retry on `w < 0 && (errno == EINTR || errno == EAGAIN)`.
- **`src/mwm-config/mwm-config-cli.c:2942,2958-2965` & `src/mwm-config/mwm-config-wayland.c:2749,2766,2784`** — `set_slider_ratio()` divides by `wg->step` without checking `wg->step > 0`, and `step_numeric_widget()` dereferences `*wg->iptr` / `*wg->dptr` before `NULL`-checking them.
  - **Fix:** Guard `wg->step > 0.0` and check `wg->iptr` / `wg->dptr` before dereferencing.
- **`src/mwm-config/mwm-config-cli.c:3670-3678`** — TUI inline editing rejects all non-ASCII bytes (`ch >= ' ' && ch <= '~'`), preventing UTF-8 file paths or titles from being typed in terminal mode.
  - **Fix:** Decode and insert valid UTF-8 sequences in `read_key()` and the TUI inline editor.
- **`src/mwm-config/mwm-config-wayland.c:3761-3768`** — `kbd_keymap()` maps `size` bytes without checking `size == 0` or ensuring NUL termination before calling `xkb_keymap_new_from_string()`.
  - **Fix:** Reject `size == 0` and use `xkb_keymap_new_from_buffer(..., size - 1, ...)` (or verify NUL termination).
- **`src/mwm-config/mwm-config-wayland.c:3950-3967,4024-4029`** — `registry_global()` overwrites singleton globals without checking for duplicates (leaking prior proxies), and early exit at `lines 4024-4029` leaks any already-bound `compositor`, `shm`, `wm_base`, `seat`, `pointer`, or `keyboard` proxies.
  - **Fix:** Ignore duplicate singleton globals and route early failure returns through the full cleanup block.
- **`src/mwm-config/mwm-config-wayland.c:285-293`** — `create_shm_fd()` fallback does not check `snprintf()` truncation on `tmpl` and falls back to `/tmp` when `XDG_RUNTIME_DIR` is unset.
  - **Fix:** Check `snprintf()` return value before calling `mkstemp()`.
- **`src/mwm-config/mwm-config-wayland.c:3293-3295,3668-3672`** — Clicking a tiling layout button forces `tiling_enabled = true` (even when selecting `"float"`), whereas selecting the same button via keyboard does not.
  - **Fix:** Unify mouse and keyboard activation logic and only enable tiling for non-`"float"` layouts.

## Low / Warnings / Hygiene

- **`src/mwm-config/mwm-config-cli.h:33-93`** — `static const` arrays (`PALETTES`, `TABS`, `TAB_LABELS`) are defined in a header shared across two `.c` files, duplicating data in each translation unit and risking `-Wunused-const-variable` warnings.
  - **Fix:** Declare them `extern` in `mwm-config-cli.h` and define them once in `mwm-config-cli.c`.
- **`src/mwm-config/mwm-config-cli.c:1` & `src/mwm-config/mwm-config-wayland.c:1-3`** — Unconditional `#define _GNU_SOURCE`, `_DEFAULT_SOURCE`, and `_POSIX_C_SOURCE` trigger `-Wmacro-redefined` if provided via `CFLAGS`.
  - **Fix:** Guard each feature-test macro with `#ifndef`.
- **`src/mwm-config/mwm-config-cli.c:3463-3464,3688-3689` & `src/mwm-config/mwm-config-wayland.c:2881-2883`** — `dirty` is cleared unconditionally even when `tui_save_and_reload()` fails to write the config file (`reloaded_flash == false`), hiding unsaved edits after a disk error.
  - **Fix:** Have `tui_save_and_reload()` return a `bool` indicating save success and clear `dirty` only on `true`.
- **`src/mwm-config/mwm-config-cli.c:695,721-722,744,795,798-807`** — Boolean parsing is inconsistent across sections (`[decoration]`/`[tiling]`/`[status_bar]` only accept `"true"`, while other sections also accept `"1"` or `"on"`).
  - **Fix:** Use a single shared `parse_bool()` helper across all config sections.
- **`src/mwm-config/mwm-config-cli.c:3225-3255`** — Unknown CLI flags and `--tab` without an argument are silently ignored.
  - **Fix:** Reject unknown flags and missing option arguments with an error message and non-zero exit.
- **`src/mwm-config/mwm-config-wayland.c:1829`** — Hardcoded `"ModernWM v0.1.0"` string instead of `MODERNWM_VERSION`.
  - **Fix:** Format the version label using `MODERNWM_VERSION`.
