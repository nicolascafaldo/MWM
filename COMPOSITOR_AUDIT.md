# COMPOSITOR Module Audit (`src/compositor/`)

Scope: `modernwm-compositor.h`, `mwm_internal.h`, `modernwm-render.h`, `mwm_main.c`, `mwm_config.c`, `mwm_input.c`, `mwm_ipc.c`, `mwm_metrics.c`, `mwm_output.c`, `mwm_session.c`, `mwm_shell.c`, `mwm_tiling.c`, `modernwm-render.c` (audit only — no code modified).

## High

- **`src/compositor/mwm_main.c:619-636`** — Startup failure paths after `wl_display_add_socket_auto()` / `wlr_backend_start()` destroy `backend` and `wl_display` without calling `remove_server_listeners(server)` or tearing down `xwayland`, `cursor`, `allocator`, `renderer`, and `scene`, letting wlroots destroy signals invoke callbacks on freed memory.
  - **Fix:** Jump to a unified teardown label that calls `remove_server_listeners(server)` and destroys subsystems in reverse creation order.
- **`src/compositor/mwm_main.c:716-721`** — Shutdown destroys `server->scene` after `wlr_renderer_destroy(server->renderer)` and `wlr_backend_destroy(server->backend)`; scene buffer nodes holding cached `wlr_texture`s release them against a freed renderer.
  - **Fix:** Destroy `server->scene` before `wlr_allocator_destroy()`, `wlr_renderer_destroy()`, and `wlr_backend_destroy()`.
- **`src/compositor/mwm_main.c:478,493,503,543,545,567,663`** — Unchecked NULL returns from `wlr_output_layout_create()`, `wlr_scene_create()`, `wlr_xdg_shell_create()`, `wlr_cursor_create()`, `wlr_xcursor_manager_create()`, `wlr_seat_create()`, and `wl_event_loop_add_timer()` before immediate dereference.
  - **Fix:** Check each return value for NULL and jump to the unified cleanup path on failure.
- **`src/compositor/mwm_shell.c:445-446,1060-1061,1450`** — `wlr_scene_tree_create(server->windows_tree)` and `ls->scene_layer->tree` are dereferenced without NULL checks on OOM.
  - **Fix:** Guard NULL before assigning `node.data` and abort surface setup cleanly on allocation failure.
- **`src/compositor/mwm_tiling.c:11-56,1515`** — `build_scene_backdrop()` dereferences all `wlr_scene_tree_create()`, `wlr_scene_rect_create()`, and `wlr_scene_buffer_create()` returns without NULL checks; `update_desktop_scene()` (`line 1515`) dereferences `server->hud_scene_buf` without checking for NULL.
  - **Fix:** Validate every scene node allocation and guard `if (server->hud_scene_buf)` in `update_desktop_scene()`.
- **`src/compositor/mwm_input.c:256-258`** — Force-kill (`Alt+Shift+K` / `Alt+Shift+Q`) sends `SIGKILL` directly to `target->pid` without checking `target->pid != getpid()` or verifying process identity; for XWayland clients `xsurface->pid` comes from the client-controlled `_NET_WM_PID` property, allowing an X11 app to trick the compositor into killing any same-UID process (including itself or `waykeyd`).
  - **Fix:** Use `wl_client_get_credentials()` for Wayland clients, avoid trusting `_NET_WM_PID` for `SIGKILL` (destroy the X11 client connection or verify PID ownership/start time), and forbid killing `getpid()`.
- **`src/compositor/mwm_ipc.c:778-809`** — Synchronous blocking IPC I/O (up to 250 ms `SO_RCVTIMEO`/`SO_SNDTIMEO` per client) runs inside a `while (accept4(...))` loop on the main Wayland compositor event loop; slow or bursty local clients freeze frame rendering and input.
  - **Fix:** Handle accepted IPC clients asynchronously via per-connection `wl_event_loop_add_fd()` handlers with non-blocking reads/writes and connection limits.
- **`src/compositor/mwm_ipc.c:816-844`** — When `XDG_RUNTIME_DIR` is unset, the IPC socket falls back to world-writable `/tmp/modernwm-ipc-<pid>.sock` with `unlink()` + `bind()` + `chmod(0600)` (symlink/directory race window before `chmod`).
  - **Fix:** Create a `0700` per-UID runtime subdirectory via `mkdtemp()`/`mkdir(..., 0700)` and verify ownership with `lstat()` before binding, or refuse to bind in `/tmp`.
- **`src/compositor/mwm_tiling.c:1177-1209`** — `sandbox_socket_accept_cb()` recovers `server` via fragile pointer arithmetic `((char *)(ws - ws->index) - offsetof(...))` and accepts sandbox Wayland clients without verifying `SO_PEERCRED` UID.
  - **Fix:** Store a `struct modernwm_server *server` back-pointer on `struct modernwm_workspace` and verify `SO_PEERCRED` UID matches `geteuid()` before calling `wl_client_create()`.
- **`src/compositor/mwm_session.c:1182-1220,902`** — `start_ecosystem_daemons()` builds a shell command string and runs `eval "$GKR_OUT"` on `gnome-keyring-daemon` output (`line 1209`); `ensure_user_portal_conf()` (`line 902`) writes `portals.conf` directly via `fopen(..., "w")` (follows symlinks, non-atomic).
  - **Fix:** Parse `KEY=VALUE` lines from `gnome-keyring-daemon` without `eval`, and write `portals.conf` atomically via `O_CREAT | O_EXCL | O_NOFOLLOW` temp file + `rename()`.
- **`src/compositor/mwm_session.c:1563`** — `find_default_file_manager()` runs synchronous `popen("xdg-mime query default inode/directory 2>/dev/null", "r")` on the main compositor thread when the file-manager keybind is triggered, stalling rendering and input until `xdg-mime` completes.
  - **Fix:** Cache the result or query asynchronously (or parse `mimeapps.list` directly in-process).
- **`src/compositor/mwm_tiling.c:1337-1356`** — `sandbox_terminate_workspace_procs()` sleeps synchronously for 50 ms via `nanosleep()` on the main compositor thread and signals stored `ws->sandbox_pids[i]` without guarding against PID recycling (`kill(pid, 0)` succeeds on a recycled same-UID PID).
  - **Fix:** Use `pidfd_open()`/`pidfd_send_signal()` (or track process groups/reap via `SIGCHLD`) and schedule `SIGKILL` escalation with a `wl_event_loop` timer instead of `nanosleep()`.

## Medium

- **`src/compositor/mwm_config.c:97-110`** — `parse_hex_argb()` only validates the first 6 hex characters and ignores trailing garbage (e.g., `#123456xyz` or `#12345678`).
  - **Fix:** Require exact length 6 (or explicitly parse 8-digit ARGB) with no trailing non-whitespace characters.
- **`src/compositor/mwm_config.c:1084-1098,1218-1297,1392-1452`** — Custom keybinds (>64) and `[outputs]` entries (>16) are silently dropped without warning; `mwm_save_outputs_config()` uses a fixed 32 KiB buffer (`out_buf[32768]`) and silently truncates configs exceeding 32 KiB before overwriting `modernwm.config`. Also `strncmp(p, "[outputs]", 9) == 0` (`line 1404`) matches any `[outputs...]` header prefix.
  - **Fix:** Dynamically size the rewrite buffer (or abort save on truncation), log dropped limits, and match exact `[outputs]` section headers.
- **`src/compositor/mwm_input.c:677-681`** — `server_new_keyboard()` does not check `ctx == NULL` or `keymap == NULL` before passing them to `wlr_keyboard_set_keymap()` / `xkb_keymap_unref()` / `xkb_context_unref()`.
  - **Fix:** Check both pointers for NULL and fall back/abort cleanly.
- **`src/compositor/mwm_input.c:1501-1529`** — `server_seat_request_set_selection()` attributes `clip_owner_ws` from the currently keyboard-focused client instead of the client owning `event->source`, which can misattribute sandbox clipboard isolation if focus shifted.
  - **Fix:** Derive the requesting `wl_client` from the selection source/event origin rather than current keyboard focus.
- **`src/compositor/mwm_ipc.c:218-246,515-516,553-559,599,614`** — Numeric IPC arguments use `atoi()`/`strtod()` without `endptr` validation (e.g., `switch_workspace foo` parses as `0` and succeeds).
  - **Fix:** Parse numeric arguments with `strtol()`/`strtod()` checking `endptr` and valid bounds.
- **`src/compositor/mwm_ipc.c:40,665-707,805`** — `get_outputs`/`get_workspaces`/`get_windows` fail with `response_too_large` once replies exceed the fixed 16 KiB stack buffer; `write_all_fd()` (`line 40`) drops remaining bytes on `EAGAIN`/`EWOULDBLOCK`.
  - **Fix:** Dynamically grow reply buffers and handle `EAGAIN` via `poll()` or async event-loop writes.
- **`src/compositor/mwm_metrics.c:50-55,137-142,213-218`** — Async probe callbacks (`vol_probe_readable`, `gpu_probe_readable`, `wifi_probe_readable`) treat `read() == -1` with `EAGAIN` the same as EOF (parsing partial data and freeing `ctx`), and stop prematurely if `ctx->len == sizeof(ctx->buf) - 1`.
  - **Fix:** Return `0` on `n < 0 && (errno == EAGAIN || errno == EINTR)` without freeing `ctx`, and drain/discard excess bytes once the buffer is full.
- **`src/compositor/mwm_metrics.c:352-354,373-375`** — Unsigned subtraction `dt - didle` can underflow `uint64_t` if `/proc/stat` idle/iowait counters jitter (`didle > dt`), pinning reported CPU usage at 100%.
  - **Fix:** Clamp `didle = (didle > dt) ? dt : didle` before computing `dt - didle`.
- **`src/compositor/mwm_metrics.c:112,188,265` & `src/compositor/mwm_session.c:572,1040,1339,1385,1412,1526,1616`** — `waitpid(pid, NULL, 0)` calls do not retry on `EINTR`, potentially leaving un-reaped intermediate children on signal delivery.
  - **Fix:** Wrap blocking `waitpid()` calls in a `while (waitpid(...) < 0 && errno == EINTR) {}` helper.
- **`src/compositor/mwm_output.c:80,332,350,478-517,606-625`** — Return values of `wlr_output_commit_state()`, `wlr_output_init_render()`, `wlr_scene_output_create()`, and `wlr_scene_subsurface_tree_create()` are unchecked; `handle_output_manager_cfg()` only snapshots 16 outputs (`snaps[16]`), breaking rollback if >16 heads exist.
  - **Fix:** Check all wlroots creation/commit returns and allocate snapshots dynamically based on `wl_list_length(&server->outputs)`.
- **`src/compositor/mwm_session.c:1165-1170`** — `stop_polkit_agent()` sends `SIGTERM` and performs a single `WNOHANG` wait with no timeout/reap or `SIGKILL` escalation.
  - **Fix:** Reap cleanly via `SIGCHLD` or brief bounded wait with `SIGKILL` fallback on teardown.
- **`src/compositor/mwm_session.c:2002-2004`** — `launch_app_entry()` hardcodes `"%s -e %s"` for terminal desktop apps in sandboxed workspaces, breaking `gnome-terminal`/`kgx`/`ptyxis` (which require `--`, handled elsewhere at `lines 1402-1406,1636-1641`).
  - **Fix:** Share the terminal flag selection helper (`--` vs `-e`) across all terminal spawn paths.
- **`src/compositor/mwm_shell.c:150-165,801-815`** — `xdg_toplevel_destroy()` and `xwayland_surface_destroy()` clear `focused_planet = NULL` without focusing a fallback window or resetting `monocle_fullscreen` if `destroy` arrives without a preceding `unmap`.
  - **Fix:** Run the same focus fallback and monocle-reset cleanup used in the `unmap` handlers.
- **`src/compositor/mwm_shell.c:716-725`** — `stage_planet_box()` inspects `size_hints->min_width == max_width` without checking `XCB_ICCCM_SIZE_HINT_P_MIN_SIZE | XCB_ICCCM_SIZE_HINT_P_MAX_SIZE` flags.
  - **Fix:** Gate fixed-size detection on both ICCCM hint flags being set.
- **`src/compositor/mwm_tiling.c:244,258,266,728,758,770,837-899`** — On narrow usable areas or high window counts, master/column/fibonacci/dwindle geometry math can produce negative or inverted tile dimensions (`uw - g_in * 2 - 320 < 0`).
  - **Fix:** Clamp minimum master/stack widths and stop splitting when remaining width/height falls below a safe minimum.
- **`src/compositor/modernwm-render.c:321-325`** — `apply_icc_color_transform()` un-premultiplies `((unsigned)r * 255u) / a` without clamping `r <= a`, overflowing `uint8_t` if any channel exceeds alpha.
  - **Fix:** Clamp each un-premultiplied channel to `255u` before narrowing to `uint8_t`.
- **`src/compositor/modernwm-render.c:998-1000,1033-1037`** — `pango_render_text()` and `pango_measure_text()` do not verify `cairo_status(cr)` or `pango_cairo_create_layout() != NULL` before use.
  - **Fix:** Check `layout != NULL` and Cairo surface/context status, falling back to the bitmap renderer on error.
- **`src/compositor/modernwm-render.c:1172-1178,1272-1273,1373`** — `acquire_canvas_buffer()` does not guard `width`/`height` multiplication overflow; `render_wallpaper_pixels()` divides/modulos by `sw`/`sh` without verifying `sw > 0 && sh > 0`.
  - **Fix:** Bound canvas dimensions before `malloc()` and require `sw > 0 && sh > 0` in `load_wallpaper_source()` / `render_wallpaper_pixels()`.
- **`src/compositor/modernwm-render.c:3152-3160`** — `xp_menu_eval_pos()` checks `server->status_bar_enabled` instead of `server->status_bar_enabled && !server->external_mbar_mapped` (unlike `update_desktop_scene()` at `mwm_tiling.c:1547`), misaligning Start menu hit-testing whenever `mbar` is mapped.
  - **Fix:** Use `bool reserve_bar = server->status_bar_enabled && !server->external_mbar_mapped;` in `xp_menu_eval_pos()`.
- **`src/compositor/modernwm-render.c:3370-3371`** — Absolute desktop icon paths are truncated to 127 bytes (`"%.127s"`) when copied into `icon_path[768]`, breaking long Flatpak/Nix icon paths.
  - **Fix:** Copy up to `sizeof(icon_path) - 1` (`"%.767s"`).

## Low / Warnings / Hygiene

- **`src/compositor/mwm_main.c:1-2` (and all `.c` files in `src/compositor/`)** — Unconditional `#define _GNU_SOURCE` / `_POSIX_C_SOURCE` / `_DEFAULT_SOURCE` triggers `-Wmacro-redefined` if provided via `CFLAGS`.
  - **Fix:** Wrap feature-test macros in `#ifndef ... #endif`.
- **`src/compositor/mwm_main.c:354,370,395`** — Early startup error paths leak `lcms_icc_profile` and wallpaper buffers loaded in `ensure_user_config_and_load()`.
  - **Fix:** Free ICC and wallpaper resources in the shared error teardown path.
- **`src/compositor/mwm_input.c:804-828`** — `server_create_transient_seat()` never registers a `tseat->events.destroy` listener.
  - **Fix:** Listen for `tseat->events.destroy` and null out `ts->transient_seat` (or omit storing the pointer if unused).
- **`src/compositor/mwm_metrics.c:540`** — Battery status only distinguishes `"Charging"` vs everything else, leaving remaining-time estimates computed during `"Full"` or `"Not charging"`.
  - **Fix:** Only compute discharge time when status is `"Discharging"` (and charge time when `"Charging"`).
- **`src/compositor/mwm_session.c:1813-1815`** — `scan_desktop_dir()` uses `stat()` (follows directory symlinks) and does not check `snprintf()` truncation on `full`.
  - **Fix:** Check `snprintf()` bounds and guard against symlink cycles.
- **`src/compositor/mwm_tiling.c:959-961`** — Unused parameter `bool unused_flag` in `focus_planet()`.
  - **Fix:** Remove the unused parameter and update call sites.
- **`src/compositor/mwm_tiling.c:1396-1397,1418-1419`** — `modernwm_mkdir_p()` + `chmod(..., 0700)` leaves a brief window with default umask and ignores return values.
  - **Fix:** Create the leaf vault directory directly with `mkdir(path, 0700)` and check return values.
- **`src/compositor/modernwm-render.c:2908`** — Start menu subtitle says `ALT+E * LAUNCH FILE MANAGER` while the default keybind is `Alt+F`.
  - **Fix:** Update the subtitle text to match the active/default file-manager binding.
- **`src/compositor/modernwm-render.c:3451-3452`** — Duplicate condition `strstr(app->exec, "mwm-config-cli") || strstr(app->exec, "mwm-config-cli")`.
  - **Fix:** Remove the duplicate `strstr()` branch.
