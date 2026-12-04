# LAUNCHER Module Audit (`src/launcher/`)

Scope: `modernwm-launcher.c` (audit only — no code modified).

## High

- **`src/launcher/modernwm-launcher.c:392-396`** — `try_modernwm_ipc_exec()` interpolates `cmd` directly into `"exec %s\n"` without rejecting or stripping `\r`/`\n` characters; a newline in `--run` or `<query>` injects arbitrary follow-up commands into the compositor's line-delimited IPC protocol.
  - **Fix:** Reject commands containing `\r` or `\n` before sending over the IPC socket.
- **`src/launcher/modernwm-launcher.c:370-390`** — `try_modernwm_ipc_exec()` connects directly to `$MODERNWM_IPC_SOCK` without verifying via `lstat()` that the path is a real socket (`S_ISSOCK`) owned by `getuid()`.
  - **Fix:** Verify `lstat(sock, &st) == 0 && S_ISSOCK(st.st_mode) && st.st_uid == getuid()` before calling `connect()`.
- **`src/launcher/modernwm-launcher.c:457-473`** — When `try_modernwm_ipc_exec()` succeeds, the command is handed to the compositor's `exec` handler (which runs `/bin/sh -c`), whereas the standalone fallback (`lines 476-496`) tokenizes directly into `execvp()`; additionally `in_terminal` hardcodes `"%s -e %s"` (`line 464`), which breaks `wezterm` (listed in `terms[]` at `line 342`, requires `start --`).
  - **Fix:** Handle terminal-specific exec flags (`wezterm start --`, `gnome-terminal --`, `-e`), and align shell-escaping or argv-based IPC execution across both paths.

## Medium

- **`src/launcher/modernwm-launcher.c:146-152`** — `strip_desktop_field_codes()` strips `%` plus any following character rather than only valid freedesktop Exec field codes (`%f`, `%F`, `%u`, `%U`, `%i`, `%c`, `%k`, etc.), corrupting commands like `date +%Y`.
  - **Fix:** Only strip defined freedesktop `%[fFuUdDnNickvm]` codes and unescape `%%`.
- **`src/launcher/modernwm-launcher.c:252-253,272-273,300,304,309,321,352`** — `snprintf()` return values are unchecked when constructing filesystem paths; truncated paths are silently passed to `parse_desktop_file()`, `stat()`, `scan_desktop_dir()`, and `access()`.
  - **Fix:** Check `n > 0 && (size_t)n < sizeof(buf)` and skip truncated entries.
- **`src/launcher/modernwm-launcher.c:412-455`** — `split_exec_argv()` silently truncates commands that exceed `max_args - 1` (63 args) or `buf_cap` (1024 bytes) instead of failing, executing a partial command line.
  - **Fix:** Return an error when argument count or buffer capacity is exceeded.
- **`src/launcher/modernwm-launcher.c:635-648`** — `--run` joins `argv[2..]` with raw spaces without quoting, breaking any argument containing spaces or quotes when re-tokenized by `split_exec_argv()` or IPC `exec`.
  - **Fix:** Quote/escape arguments for IPC or pass `argv + 2` directly to `execvp()` in standalone mode.
- **`src/launcher/modernwm-launcher.c:719-740`** — Escape-sequence handling calls `read()` without `EINTR` retry and only reads 2 bytes after `ESC`, causing 4-byte CSI keys (PageUp/PageDown/Delete/Home/End) to leak trailing bytes like `~` into `query`.
  - **Fix:** Retry `read()` on `EINTR` and consume full CSI sequences until the terminating byte (`0x40..0x7E`).

## Low / Warnings / Hygiene

- **`src/launcher/modernwm-launcher.c:11-12`** — Unconditional `#define _GNU_SOURCE` and `#define _POSIX_C_SOURCE 200809L` trigger `-Wmacro-redefined` if passed via `CFLAGS`.
  - **Fix:** Wrap feature-test macros in `#ifndef ... #endif`.
- **`src/launcher/modernwm-launcher.c:170-178`** — `add_entry_unique()` performs $O(N^2)$ linear deduplication up to `LAUNCHER_MAX_APPS` (2048) during `$PATH` scanning.
  - **Fix:** Deduplicate with a small open-addressed hash table or sort-and-unique pass.
- **`src/launcher/modernwm-launcher.c:519-536`** — `SIGTSTP`/`SIGCONT`/`SIGWINCH` are not handled, so suspending or resizing the terminal leaves raw mode/layout stale.
  - **Fix:** Handle `SIGTSTP` (restore termios before stop), `SIGCONT` (re-enable raw mode), and `SIGWINCH` (redraw).
