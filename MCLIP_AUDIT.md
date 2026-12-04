# MCLIP Module Audit (`src/mclip/`)

Scope: `mclip.c` (audit only — no code modified).

## High

- **`src/mclip/mclip.c:149,173`** — When both `XDG_STATE_HOME` and `HOME` are unset, `resolve_db_path()` falls back to world-writable `/tmp/.local/state/modernwm/clipboard.db` without per-UID path separation, and `history_load()` opens it via `fopen()` (following symlinks).
  - **Fix:** Fail closed (or use `getpwuid(getuid())->pw_dir` / `0700` per-UID runtime dir) and open the DB with `O_NOFOLLOW | O_CLOEXEC`.
- **`src/mclip/mclip.c:328-365`** — `dev_data_offer()` stores only one global `app->pending_offer` and overwrites `pending_has_utf8`/`pending_has_plain` on every `data_offer` event. Interleaved `data_offer` events (e.g., primary selection + clipboard) corrupt the MIME flags for the active offer and leak any previous unconsumed `pending_offer`.
  - **Fix:** Allocate a small per-offer struct storing its MIME flags and attach it as the offer listener's `user_data`, freeing it in `dev_selection`/`dev_primary_selection` (and destroying superseded offers).
- **`src/mclip/mclip.c:388-400`** — `src_send()` writes `app->serve_data` synchronously to the client-supplied pipe `fd` using blocking `write()` with no timeout or `O_NONBLOCK`; a stalled/malicious paste recipient hangs the serving daemon indefinitely.
  - **Fix:** Set `O_NONBLOCK` on `fd` and write with a bounded `poll()` deadline (or handle writes asynchronously in a child/poll loop).
- **`src/mclip/mclip.c:445-473`** — `connect_data_control()` and `serve_payload()` do not check NULL returns from `zwlr_data_control_manager_v1_get_data_device()` or `zwlr_data_control_manager_v1_create_data_source()`, and error paths at `lines 452,471` leak `app->display` and protocol proxies.
  - **Fix:** Validate both proxy creations for NULL and clean up proxies/display on all failure paths.

## Medium

- **`src/mclip/mclip.c:80-96`** — `ipc_query()` connects to `$MODERNWM_IPC_SOCK` without checking `lstat()` (`S_ISSOCK` and `st_uid == getuid()`).
  - **Fix:** Validate socket type and UID ownership via `lstat()` before `connect()`.
- **`src/mclip/mclip.c:122-138`** — `active_workspace_clipboard_is_isolated()` scans JSON with `strchr(p, '{')` / `strchr(p, '}')` and skips objects >= 1024 bytes; a workspace name containing `}` or `"sandbox_clipboard":"shared"` can bypass sandbox clipboard isolation.
  - **Fix:** Parse workspace JSON strings respecting backslash escapes and balanced braces without a fixed 1024-byte object cutoff.
- **`src/mclip/mclip.c:317-321,346-347`** — When an XWayland client offers only `UTF8_STRING`, `offer_mime()` sets `pending_has_utf8 = true`, but `dev_selection()` unconditionally requests `"text/plain;charset=utf-8"`, failing to read the selection.
  - **Fix:** Record the exact offered MIME string matched (preferring `text/plain;charset=utf-8`, then `UTF8_STRING`, then `text/plain`) and pass that exact string to `read_offer_text()`.
- **`src/mclip/mclip.c:494,658,671`** — Signal handlers installed via `signal()` (which sets `SA_RESTART` on glibc) do not interrupt blocking `wl_display_dispatch()`, so `SIGTERM`/`SIGINT` can stall daemon shutdown until the next Wayland event; `--paste` (`line 658`) also has no timeout if the compositor never emits a `selection` event.
  - **Fix:** Install signal handlers with `sigaction()` without `SA_RESTART`, use `wl_display_prepare_read()` + `poll()`, and add a bounded timeout to `--paste`.
- **`src/mclip/mclip.c:146-162`** — `resolve_db_path()` does not check `snprintf()` truncation when constructing `dir` and `out`.
  - **Fix:** Verify `snprintf()` return values fit in destination buffers.
- **`src/mclip/mclip.c:171-220`** — `history_load()`/`history_save()` have no file magic/version header and silently ignore `modernwm_write_file_atomic()` failures (`line 218`).
  - **Fix:** Check and log/propagate save errors and consider a versioned header with checksum/bounds validation.
- **`src/mclip/mclip.c:587-614`** — `--copy` from stdin silently truncates at `MCLIP_MAX_ENTRY_BYTES` (256 KiB), whereas `--copy <TEXT>` (`line 589`) has no size cap.
  - **Fix:** Apply a consistent size limit and warn/error on truncation.

## Low / Warnings / Hygiene

- **`src/mclip/mclip.c:12-14`** — Unconditional `#define _GNU_SOURCE` / `_POSIX_C_SOURCE` / `_DEFAULT_SOURCE` triggers `-Wmacro-redefined` if supplied via `CFLAGS`.
  - **Fix:** Guard feature-test macros with `#ifndef ... #endif`.
- **`src/mclip/mclip.c:65,455`** — `app->serve_mime` is stored but never read.
  - **Fix:** Remove the unused field.
- **`src/mclip/mclip.c:252-256`** — `monotonic_ms()` returns `long` rather than `int64_t`/`long long`, risking 32-bit overflow.
  - **Fix:** Return `int64_t` using `(int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL`.
- **`src/mclip/mclip.c:497-499,659-660,672-673`** — Shutdown paths leak `app->mgr`, `app->seat`, and `app->registry` proxies before `wl_display_disconnect()`.
  - **Fix:** Destroy all bound Wayland proxies on cleanup.
