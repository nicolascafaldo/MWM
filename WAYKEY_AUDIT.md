# WAYKEY Module Audit (`src/waykey/`)

Scope: `pam_waykey.c`, `waykey_common.{h,c}`, `waykey_policy.{h,c}`, `waykey_vault.{h,c}`, `waykey_ui.{h,c}`, `waykey_cli.c`, `waykeyd.c` (audit only — no code modified).

## High

- **`src/waykey/waykey_common.c:341`** — `waykey_write_all_fd()` uses `write()` instead of `send(..., MSG_NOSIGNAL)` on Unix sockets. Callers that do not ignore `SIGPIPE` (notably `pam_waykey.so` inside PAM hosts such as GDM/SDDM/login, and `waykey` CLI) can be killed by `SIGPIPE` if `waykeyd` closes the socket mid-write.
  - **Fix:** Use `send(fd, ..., MSG_NOSIGNAL)` for socket writes (falling back to `write()` only on non-socket FDs).
- **`src/waykey/waykey_common.c:402-408`, `423`** — TOCTOU in `waykey_ctrl_request()`: `lstat(sock_path)` checks `st.st_uid == target_uid`, then `connect()` connects by path without verifying `SO_PEERCRED` on the connected socket FD. When `pam_waykey.so` runs as root sending login passwords (`src/waykey/pam_waykey.c:208-222`, `304-315`), a swapped socket could receive credentials.
  - **Fix:** Call `getsockopt(fd, SOL_SOCKET, SO_PEERCRED, ...)` after `connect()` and verify `cred.uid == target_uid` before writing any payload.
- **`src/waykey/waykeyd.c:286-297`** — `bus_caller_is_sandboxed()` returns `false` (fail-open) if `sd_bus_query_sender_creds()` fails (e.g., sender raced exit or credential query error), treating an unverified caller as an unsandboxed host process.
  - **Fix:** Fail closed (return `true` or reject the request) when sender credentials cannot be verified.
- **`src/waykey/waykey_vault.c:1195-1208`** — `waykey_vault_delete_item()` wipes and removes the item from memory *before* calling `waykey_vault_save(v)` with no rollback on save failure (unlike `put_item`/`set_item_secret`/`set_item_attrs`), leaving RAM and disk diverged if persistence fails.
  - **Fix:** Save the vault (or keep a rollback copy of the removed item) before committing the in-memory deletion.
- **`src/waykey/waykeyd.c:2364-2443`, `2523`, `2705-2708`** — Stale D-Bus handle lifecycle:
  1. `WAYKEY_CTRL_SYNC_ENV` updates `DBUS_SESSION_BUS_ADDRESS` (line 2432) and calls `ensure_buses(d, true)` (line 2441), which checks `if (!d->ses_bus)` (line 2523) and never reconnects if `d->ses_bus` was already open on an old/stale bus address.
  2. `sd_bus_process()` return values `< 0` (disconnect errors) are discarded at lines `2705` and `2708`, so after a bus restart `d->ses_bus`/`d->sys_bus` remain permanently dead and `ensure_buses()` never reconnects.
  - **Fix:** On `DBUS_SESSION_BUS_ADDRESS` change or `sd_bus_process() < 0` / `!sd_bus_is_open()`, unref and NULL `d->ses_bus`/`d->sys_bus` (plus reset bus-bound state) so `ensure_buses()` cleanly reconnects.
- **`src/waykey/waykeyd.c:325-329`, `356-364`** — Polkit helper lifecycle & FD hygiene: `start_polkit_helper()` creates pipes via `pipe()` instead of `pipe2(..., O_CLOEXEC)` (leaving a fork/FD-leak window) and does not close inherited FDs before `execv()` of setuid `polkit-agent-helper-1`. `stop_polkit_helper()` sends `SIGTERM` and immediately runs a single `waitpid(..., WNOHANG)` without waiting or escalating to `SIGKILL`, leaving stray helpers behind.
  - **Fix:** Use `pipe2(..., O_CLOEXEC)`, close all non-stdio FDs in the child (`close_range(3, ~0U, 0)` or FD loop) before `execv()`, and reap the helper with a short bounded wait + `SIGKILL` fallback.
- **`src/waykey/waykey_cli.c:598-603`** — In `cmd_import_gnome()`, if `released_waykeyd_bus` is true and the external Secret Service check fails or returns early at line `602`, `WAYKEY_CTRL_RELEASE_BUS "0"` is never sent to re-acquire the bus name, leaving `waykeyd` permanently off `org.freedesktop.secrets`.
  - **Fix:** Jump to a single `cleanup:` label that always restores `WAYKEY_CTRL_RELEASE_BUS "0"` whenever `released_waykeyd_bus` is true.

## Medium

- **`src/waykey/waykey_vault.c:532-555`, `601-602`, `939`, `1110`** — `waykey_vault_put_item()` does not validate `label`, `type`, `content_type`, or attribute lengths against `deserialize_vault()`'s strict caps (`512`/`256`/`128`/`256`/`2048` at lines `532-555`). Writing an oversized string succeeds on save, then causes `deserialize_vault()` to reject the entire vault file on the next unlock. Also `snprintf` into `v->name`/`v->label` ignores truncation.
  - **Fix:** Enforce the exact same field/attribute length caps in `waykey_vault_put_item()` and `waykey_vault_set_item_attrs()`, and check `snprintf` truncation.
- **`src/waykey/waykey_vault.c:710-751`** — TOCTOU in `waykey_vault_unlock()`: `stat(v->file_path, &st)` checks file type and size before `open(..., O_NOFOLLOW)`, then reads `st.st_size` bytes without calling `fstat(fd, &st)` on the opened descriptor.
  - **Fix:** Replace pre-open `stat()` with `fstat(fd, &st)` after `open(..., O_RDONLY | O_NOFOLLOW)`.
- **`src/waykey/waykey_vault.c:678-702`** — `waykey_vault_save()` fsyncs the temp file before `rename()`, but never `fsync()`s the parent vault directory for crash durability.
  - **Fix:** Open the parent vault directory (`O_RDONLY | O_DIRECTORY`) and `fsync()` it after `rename()`.
- **`src/waykey/waykeyd.c:712-714`, `2335`** — `strtol(dv, NULL, 10)` and `strtoull((const char *)payload, NULL, 10)` ignore `endptr`, overflow, and trailing garbage (e.g., `WAYKEY_CTRL_DELETE` accepts `"123abc"` as item `123`).
  - **Fix:** Validate `errno == 0`, `endptr != str`, `*endptr == '\0'`, and numeric range before accepting parsed IDs/values.
- **`src/waykey/waykeyd.c:756-763`** — `polkit_begin_authentication()` only parses `unix-user` identities and silently skips `unix-group` identities (e.g., `wheel`), falling back to `getuid()` at line `775`.
  - **Fix:** Resolve `unix-group` memberships (checking whether the current user belongs to the group) or handle group identities explicitly.
- **`src/waykey/waykeyd.c:1168`, `1198`, `1409`, `1428`, `1456`, `1509`, `1765`** — Return values of `sd_bus_message_new_method_return(m, &reply)` are unchecked before appending to `reply`, risking null-pointer UB on OOM.
  - **Fix:** Check `if (r < 0) return r;` after every `sd_bus_message_new_method_return()` call.
- **`src/waykey/waykeyd.c:2508-2556`** — Return values of `sd_bus_add_object_vtable()`, `sd_bus_add_fallback_vtable()`, and `sd_bus_add_match()` on `d->ses_bus` are cast to `(void)` and ignored, hiding partial D-Bus object registration failures.
  - **Fix:** Check every registration return value and log/abort bus setup on error.
- **`src/waykey/waykey_policy.c:636-638`, `691-705`, `725-746`** — `wk_strdup()` return values are unchecked on OOM (leaving NULL pointers inside `WaykeyPolicyRule`/`WaykeyRuleItem`); `waykey_policy_load_file()` uses `fopen`/`fseek`/`ftell` without checking `fstat` `S_ISREG` (misbehaves on FIFOs/devices).
  - **Fix:** Check all `wk_strdup()` allocations and validate `fstat(fileno(fp), &st)` + `S_ISREG(st.st_mode)` before reading.
- **`src/waykey/waykey_ui.c:217`, `224`** — Hardcodes `0x0001U` instead of `MFD_CLOEXEC` in `syscall(SYS_memfd_create, ...)`; the `mkstemp()` fallback does not explicitly enforce `fchmod(fd, 0600)`.
  - **Fix:** Include `<sys/mman.h>` for `MFD_CLOEXEC` (with `#ifndef` fallback) and call `fchmod(fd, 0600)` on the `mkstemp()` fallback FD.
- **`src/waykey/waykey_ui.c:106-111`, `361-364`** — `parse_hex_rgb()` accepts strings longer than 6 hex digits (`#RRGGBBAA` silently parsed as `#RRGGBB`); `render_ui()` does not check `cairo_surface_status()`, `cairo_status()`, or `pango_cairo_create_layout() == NULL`.
  - **Fix:** Require exact length (`strlen(s) == 6`) in `parse_hex_rgb()` and guard Cairo/Pango error statuses before rendering.
- **`src/waykey/waykey_ui.c:640`, `728-738`** — `kb_keymap()` calls `mmap()` without checking `size == 0`; `kb_key()` never wipes stack buffer `char utf8[16]` after copying password keystrokes into `ui->secret`.
  - **Fix:** Guard `if (size == 0)` before `mmap()` and `explicit_bzero(utf8, sizeof(utf8))` immediately after appending to `ui->secret`.
- **`src/waykey/waykey_cli.c:124`, `247`, `275-287`** — `waykey_ctrl_request()` `mlock()`s returned `resp` buffers (`waykey_common.c:454`), but `cmd_status()`, `cmd_list()`, and `cmd_get()` call `free(resp)` without calling `waykey_unlock_mem(resp, rlen + 1)`.
  - **Fix:** Always call `waykey_unlock_mem(resp, rlen + 1)` (after wiping secret payloads) before `free(resp)`.
- **`src/waykey/waykey_cli.c:688-693`** — `cmd_import_gnome()` calls `strdup(ak)` / `strdup(av)` without NULL checks before passing them to `send_ctrl_set_item()`, risking `strlen(NULL)` on OOM.
  - **Fix:** Check both `strdup()` results and abort/cleanup the item import on allocation failure.
- **`src/waykey/waykey_common.c:304-314`** — `waykey_is_pid_sandboxed()` reads at most 64 KiB of `/proc/<pid>/environ`; if a process has a larger environment block, `MODERNWM_SANDBOX=` past byte 65536 is missed.
  - **Fix:** Stream-read `/proc/<pid>/environ` in chunks (or rely primarily on user-namespace/mountinfo checks while scanning full environ).

## Low / Warnings / Hygiene

- **`src/waykey/waykeyd.c:66-75`, `158-170`, `449-453`, `480-482`** — Unused dead code for `PROMPT_KIND_SEARCH_UNLOCK` (never enqueued now that `SearchItems` replies immediately).
- **`src/waykey/waykeyd.c:2480-2492`** — `on_name_owner_changed()` does not check whether `name` is a unique bus name (`name[0] == ':'`) before scanning sessions; harmless on well-known names when `new_owner` is non-empty, but wastes work on every name change.
- **`src/waykey/waykey_common.c:129-130`** — `mkdir_p_private()` uses `strstr(tmp, "/modernwm")` substring matching to decide `0700` vs `0755` and ignores `mkdir()` errors on intermediate components.
- **`src/waykey/pam_waykey.c:1-2`, `waykey_cli.c:1-2`, `waykey_ui.c:5-7`, `waykey_common.c:6`, `waykey_policy.c:6`, `waykeyd.c:14-16`, `waykey_vault.c:16`** — Unconditional `#define _GNU_SOURCE` / `#define _DEFAULT_SOURCE` causes `-Wmacro-redefined` if passed via `CFLAGS`.
