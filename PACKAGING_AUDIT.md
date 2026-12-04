# PACKAGING Module Audit (`packaging/` & `Makefile`)

Scope: `Makefile`, `packaging/install.sh`, `packaging/bin/modernwm`, `packaging/bin/modernwm-session`, `packaging/fedora/modernwm.spec`, `packaging/pam/mlock`, `packaging/waykey/waykey-policy.json`, `packaging/wayland/*` (audit only — no code modified).

## High

- **`Makefile:154-157,221-223,253-255,308-310,340-344,397-399,433-434,450`** — Seven parallelizable build targets (`compositor`, `mbar`, `mmenu`, `mnotify`, `mshot`, `waykeyd`, `config-cli`) run `wayland-scanner` directly into the same shared generated files (`src/compositor/xdg-shell-protocol.c`, `wlr-layer-shell-unstable-v1-protocol.c`, `wlr-layer-shell-unstable-v1-client-protocol.h`) without make file dependencies or atomic renames, causing race conditions and corrupted builds under `make -j`.
  - **Fix:** Make each generated protocol `.h`/`.c` file its own explicit Make target (writing via a temp file + `mv`) and list those files as prerequisites of the binary targets.
- **`packaging/install.sh:442-471` & `packaging/fedora/modernwm.spec:166-199`** — Both the installer and RPM `%post`/`%preun` directly edit `/etc/pam.d/{gdm-password,sddm,login,greetd,passwd}` (files owned by other RPM packages and managed by `authselect` on Fedora), using `mktemp` in `/tmp` + `mv` (cross-device move that temporarily strips SELinux labels) and appending `-password optional pam_waykey.so` to non-password stacks; `rpm -V` will fail and OS updates can overwrite or conflict with the edits.
  - **Fix:** Integrate `pam_waykey.so` via a dedicated `authselect` custom feature/profile (or document opt-in PAM wiring) instead of mutating foreign `/etc/pam.d/*` files in `%post` and `install.sh`.
- **`packaging/install.sh:8-12,86-88,240-267,474-480`** — Although `TARGET_HOME` and `TARGET_USER` are resolved for `sudo` invocations, `refresh_system_caches()`, `clean_previous_install()`, and `check_hardware_permissions()` still reference `$HOME` and `$USER`, so `sudo bash ./packaging/install.sh` cleans `/root/.local/...` instead of the invoking user's home and checks `/dev/dri/renderD128` as `root`.
  - **Fix:** Use `$TARGET_HOME` and `$TARGET_USER` consistently throughout `install.sh`.
- **`packaging/bin/modernwm:356-386`** — `--ipc` discovers sockets via `ls -t "$RT_DIR"/modernwm-ipc-*.sock` without verifying socket ownership (`-O "$SOCK"`), the `socat` fallback (`line 381`) passes `"UNIX-CONNECT:$SOCK"` unescaped (interpreting `:`/`,`/`!` in `$SOCK` as `socat` address options), and the `python3` client (`lines 368-378`) sets no socket timeout.
  - **Fix:** Verify `-S "$SOCK" && -O "$SOCK"`, set `s.settimeout(2.0)` in the Python client, and escape special characters (or drop `socat` / use a small native IPC subcommand).
- **`packaging/bin/modernwm-session:14-26`** — When `$HOME` is unset, `STATE_DIR` falls back to predictable world-writable `/tmp/.local/state/modernwm`, and `exec >"$LOG_FILE" 2>&1` follows symlinks at `$STATE_DIR/session.log`.
  - **Fix:** Skip the `STATE_DIR` path when `HOME` is unset (going straight to `mktemp` with `0600`) and refuse to overwrite a symlink at `$LOG_FILE`.

## Medium

- **`Makefile:458-460,80-82`** — All build targets are `.PHONY` (always recompiling from scratch on `make`), yet `install-native` only checks `[ ! -x "$(COMP_BIN)" ]` (existence, not freshness), so editing code and running `make install` silently installs stale binaries.
  - **Fix:** Use real file targets (`$(COMP_BIN): $(COMP_SRC) ...`) and make `install-native` depend on `native`.
- **`Makefile:14-15,190-193,199,224-231,256-259,283-286,311-314,345-348,366-369,375,400-403,414,420,442-445`** — Recipes overwrite `CFLAGS` and ignore caller `CFLAGS`, `CPPFLAGS`, and `LDFLAGS` (preventing Fedora RPM `%optflags`, custom debug symbols, and build-system overrides from taking effect).
  - **Fix:** Append `$(CFLAGS)`, `$(CPPFLAGS)`, and `$(LDFLAGS)` from the environment/command line in every compiler invocation.
- **`packaging/fedora/modernwm.spec:11,132-136,150,186` & `Makefile:7,472`** — Spec disables debuginfo (`%global debug_package %{nil}`), does not pass `%{?_smp_mflags}` or `%set_build_flags`, hardcodes `PAM_DIR` host-detection in `Makefile:7` (ignoring `%{_libdir}`), and runs `restorecon` on subpackage binaries (`mbar`, `mmenu`, `mwm-config-cli`) inside the base package `%post` rather than each subpackage's `%post`.
  - **Fix:** Pass `PAM_DIR=%{_libdir}/security`, honor `%set_build_flags`, enable standard debuginfo generation, and move subpackage `restorecon` calls into each subpackage's `%post`.
- **`packaging/install.sh:270-282`** — `clean_previous_install()` walks `type -ap "$name"` across `$PATH` and runs `as_root rm -f` on every match outside `$REPO_ROOT`, risking deletion of unrelated binaries that share a name (e.g. `waykey`) in custom `PATH` directories.
  - **Fix:** Restrict cleanup to known install prefixes (`/usr`, `/usr/local`, `$PREFIX`, `$TARGET_HOME/.local`).
- **`packaging/install.sh:659`** — Palette migration checks for `"pc98-jade"` instead of `"pc98-emerald"` (the actual preset ID in `mwm-config-cli.h:49`), so users on `pc98-emerald` do not get stale color overrides cleaned.
  - **Fix:** Replace `pc98-jade` with `pc98-emerald`.
- **`packaging/install.sh:595` & `packaging/bin/modernwm:334`** — Default generated `modernwm.config` sets `[sandbox] audio = true`, disagreeing with `src/mwm-config/mwm-config-cli.c:583` (`sandbox_audio = false`).
  - **Fix:** Align the default `audio` value across `install.sh`, `packaging/bin/modernwm`, and `mwm-config-cli.c`.
- **`packaging/wayland/modernwm.desktop:5-6`, `packaging/wayland/modernwm-app.desktop:5-6`, `packaging/wayland/99-modernwm-fonts.conf:5`** — Hardcoded `/usr/bin/*` and `/usr/share/fonts/modernwm` paths break when installed with a non-default `PREFIX` (e.g. `/usr/local`).
  - **Fix:** Substitute `@PREFIX@` during `make install` (or use `Exec=modernwm` / `Exec=modernwm-session` matching `mwm-config-cli.desktop`).
- **`packaging/wayland/modernwm-portals.conf:6` & `packaging/fedora/modernwm.spec:62-63` & `packaging/install.sh:357`** — `modernwm-portals.conf` routes default portals to `kde;gtk;gnome;lxqt`, but neither `modernwm.spec` nor `install.sh` requires or recommends any general portal backend (`xdg-desktop-portal-gtk`/`kde`), only `xdg-desktop-portal-wlr`.
  - **Fix:** Add `Recommends: xdg-desktop-portal-gtk` in `modernwm.spec` and include `xdg-desktop-portal-gtk` in `install_fedora_deps()`.
- **`packaging/bin/modernwm:120,126,132`** — `--output-set`, `--backlight`, and `--media` embed `"$*"` directly into `IPC_CMD` without rejecting newlines, permitting multi-command IPC injection if passed untrusted input.
  - **Fix:** Reject or strip `\n`/`\r` from `IPC_CMD` before sending over the IPC socket.
- **`packaging/bin/modernwm:489-491` & `packaging/bin/modernwm-session:53-57`** — Fallback runtime directories created in `/tmp/modernwm-runtime-${uid}.XXXXXX` are never removed on session exit because `exec` replaces the shell.
  - **Fix:** Run the compositor as a child (or register a cleanup trap when a temporary `/tmp` runtime dir was created) and remove it on exit.
- **`packaging/install.sh:723-724`** — Running `install.sh` under `sudo` invokes `make native` as `root`, leaving root-owned artifacts in `build/` and `src/compositor/*-protocol.*`.
  - **Fix:** Run `make native` as `$TARGET_USER` when invoked via `sudo` (or warn against running `install.sh` directly under `sudo`).
- **`Makefile:580-604`** — `make test` only exercises `src/common/*` and three `waykey` helper files; it never builds or tests the compositor or any of the standalone client binaries.
  - **Fix:** Add a build-check target (or integration smoke tests) to `make test` so regressions across all modules are caught.

## Low / Warnings / Hygiene

- **`packaging/install.sh:58-60` & `packaging/bin/modernwm:239-241`** — Unrecognized CLI arguments are silently ignored (`*) shift ;;`) instead of printing an error and exiting non-zero.
  - **Fix:** Report unknown options to `stderr` and exit with status `2`.
- **`packaging/install.sh:157-167`** — `known_pkgs` lists RPM names (`mwm-lock`, `mwm-notify`, `modernwm-extras`) that are not produced by `packaging/fedora/modernwm.spec`.
  - **Fix:** Keep `known_pkgs` synchronized with the actual subpackages defined in `modernwm.spec`.
- **`Makefile:635` & `packaging/install.sh:315-317`** — `clean` and `clean_previous_install()` still delete legacy `dist`, `node_modules`, and `server.js` paths unrelated to the C11 codebase.
  - **Fix:** Remove the stale Node.js paths from cleanup targets.
- **`Makefile:135`** — `compositor` checks `wlroots-0.19`, `wlroots-0.18`, and `wlroots` as fallbacks even though the compositor relies on `wlroots-0.20`-specific APIs.
  - **Fix:** Require `wlroots-0.20` explicitly or guard incompatible versions cleanly.
- **`packaging/bin/modernwm:403-418`** — Running from a checkout symlinks `~/.local/share/fonts/modernwm` and `~/.config/fontconfig/conf.d/99-modernwm-fonts.conf` directly into the source tree, leaving broken symlinks if the repo moves.
  - **Fix:** Copy the font files/config or only install them during `make install`.
- **`packaging/waykey/waykey-policy.json:44-48`** — `org.freedesktop.NetworkManager.settings.modify.system` is classified `"risk": "elevated"` yet sets `"audit": false`.
  - **Fix:** Set `"audit": true` for elevated system-wide network configuration changes.
- **`packaging/fedora/modernwm.spec:6,215`** — Uses placeholder `.invalid` URL and maintainer email (`modernwm.desktop.invalid`).
  - **Fix:** Replace with the real project URL and maintainer contact before publishing RPMs.
