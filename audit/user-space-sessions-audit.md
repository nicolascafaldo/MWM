# User-space & sessions audit — ModernWM

Date: 2026-12-15
Scope: packaging, systemd user units, session entries, installer, PAM wiring, and session/compositor
       interaction outside `src/compositor/` (the compositor itself is covered by the existing
       `audit/*.md` files and is intentionally NOT re-audited here).
Method: manual read of session scripts, systemd unit, PAM config, desktop files, .spec,
        install.sh, Makefile, mwm_session.c, mwm_main.c, mwm_ipc.c, mlock.c, waykey_common.c,
        pam_waykey.c, waykey_cli.c, waykeyd.c, IPC proto/server, config engine, internal header.
Conventions: severity (High/Medium/Low) × confidence (High/Medium/Low). Findings are recorded
        for future fixing; none are applied in this commit.

---

## Summary table

| ID | File(s) | Issue | Sev | Conf |
|----|---------|-------|-----|------|
| FS-01 | Makefile, install.sh | `modernwm.service` removal referenced but the unit is never shipped/installed | High | High |
| FS-02 | packaging/systemd/user/modernwm-session.target | Session target has no ExecStart; never launches the compositor or daemons | High | High |
| FS-03 | packaging/bin/modernwm-session, packaging/bin/modernwm | Duplicated `ensure_xdg_runtime_dir` + Wayland env exports; umask and resolver divergence | Medium | High |
| FS-04 | src/compositor/mwm_session.c | `cleanup_ecosystem_session` pkill's user-scoped processes by name (may kill unrelated user instances) | Medium | High |
| FS-05 | src/compositor/mwm_session.c | `resolve_sibling_or_path_bin` uses `access(X_OK)` then execv — TOCTOU / PATH-shadowing, no binary auth | Medium | High |
| FS-06 | packaging/pam/mlock, packaging/install.sh | pam_waykey.so optional; /etc/pam.d/mlock not wired into gdm/sddm/login/greetd/passwd by default | Medium | High |
| FS-07 | packaging/install.sh | Clean strips pam_waykey.so from PAM files unconditionally and removes units never installed | Medium | Medium |
| FS-08 | packaging/wayland/*.desktop, packaging/wayland/modernwm-portals.conf | Desktop/launcher inconsistencies; portal preferred-backends may conflict with wlr routing | Low | Medium |
| FS-09 | src/compositor/mwm_session.c | `start_ecosystem_daemons` hard-depends on systemd user session; silent degradation on non-systemd seats | Low | Medium |
| FS-10 | src/mlock/mlock.c, packaging/wayland/modernwm.desktop | mlock not integrated into session idle/autostart; no automatic screen lock on session idle | Low | Medium |

---

## Findings

### FS-01 — `modernwm.service` removal referenced, unit never shipped

**Files:** `Makefile` (uninstall, line 587), `packaging/install.sh` (lines 206–207, 284, 315, 362)

The uninstall target and the installer's clean path stop/disable/remove `modernwm.service` and
`/etc/systemd/user/modernwm.service`, `~/.config/systemd/user/modernwm.service`. No
`modernwm.service` unit file exists in the tree, is installed by `make install`, or is produced by
the RPM spec. Only `modernwm-session.target` is shipped.

**Impact:** Packaging/session-history inconsistency. Uninstall references a unit that was never
installed (harmless no-op today, but misleading), and any upgrade path from an older hypothetical
version that shipped `modernwm.service` is only partially handled — the target that actually ships
(`modernwm-session.target`) is never stopped/disabled by the same logic.

**Recommendation:** Either ship and install a `modernwm.service` unit (and keep the removal logic),
or remove every `modernwm.service` reference from Makefile uninstall and install.sh and replace it
with `modernwm-session.target` handling.

---

### FS-02 — Session target is a stub with no ExecStart

**File:** `packaging/systemd/user/modernwm-session.target`

The unit declares only `Description`, `Documentation`, `BindsTo=graphical-session.target`,
`Wants=graphical-session-pre.target`, and `After=graphical-session-pre.target`. There is no
`ExecStart`, so systemd never starts the compositor, waykeyd, or ecosystem daemons through it. The
actual session is launched by the DM desktop entry (`modernwm.desktop` → `modernwm-session`), not by
the systemd user unit.

**Impact:** On a pure systemd user-session boot (no display manager invoking `modernwm-session`),
ModernWM does not start. The unit is effectively decorative and can give operators a false sense
that the session is managed by systemd.

**Recommendation:** Add an `ExecStart` pointing at `modernwm-session` (with appropriate
`User=`, `Environment=`, `PAMName=`), or explicitly document that the DM desktop entry — not the
systemd unit — is the session entrypoint and that the unit exists only for
`graphical-session.target` binding.

---

### FS-03 — Duplicated session environment logic across two launchers

**Files:** `packaging/bin/modernwm-session`, `packaging/bin/modernwm`

Both scripts duplicate:
- `ensure_xdg_runtime_dir()` (~25 lines each: XDG_RUNTIME_DIR detection, /run/user/$uid, /tmp
  fallback, chmod 0700)
- Wayland/XDG env exports (`XDG_CURRENT_DESKTOP`, `XDG_SESSION_DESKTOP`, `XDG_SESSION_TYPE`,
  `MOZ_ENABLE_WAYLAND`, `GDK_BACKEND`, `CLUTTER_BACKEND`, `QT_QPA_PLATFORM`,
  `ELECTRON_OZONE_PLATFORM_HINT`, `SDL_VIDEODRIVER`, `_JAVA_AWT_WM_NONREPARENTING`,
  `XCURSOR_THEME/SIZE`)
- `DBUS_SESSION_BUS_ADDRESS` and `WAYKEY_CONTROL_SOCK` setup
- `dbus-run-session` and `systemd-inhibit` wrapping

Divergences between them:
- `modernwm-session` uses `umask 077`; `modernwm` uses `umask 022` (session log and runtime state
  get different default permissions depending on entrypoint).
- `modernwm-session` resolves the compositor from `$SCRIPT_DIR/modernwm-compositor` or
  `/usr/bin/modernwm-compositor`; `modernwm` resolves sibling → `build/` → `$PATH` →
  `/usr/bin/modernwm-compositor`. A helper installed in a non-/usr PREFIX is resolved differently
  by each entrypoint.

**Impact:** Environment drift between launching via a display manager (`modernwm-session`) and
launching manually (`modernwm`); umask mismatch can leave session logs/state world- or group-readable
depending on path; future env additions risk being added to only one script.

**Recommendation:** Factor the shared env/runtime logic into a single sourced snippet (e.g.
`packaging/bin/modernwm-env.sh`) sourced by both scripts, with one canonical `umask` and one
canonical binary resolver.

---

### FS-04 — `cleanup_ecosystem_session` kills user processes by name, not by ownership

**File:** `src/compositor/mwm_session.c` (`cleanup_ecosystem_session`, ~line 1337)

On session teardown the compositor runs `pkill -u "$UID_NUM" -x "$proc"` for
`mnotify mclip mlock mmenu swayosd-server kanshi gammastep udiskie`. This matches **every**
process owned by the user with those names, not only the processes this ModernWM session spawned
(and tracked). `start_ecosystem_daemons` (line ~1282) spawns mnotify/mclip/kanshi/udiskie/
swayosd-server/gammastep, but does not record their PIDs.

**Impact:** A user who independently runs `mnotify`, `mclip`, `kanshi`, `udiskie`, `gammastep`, or
`mlock` outside ModernWM will have them killed when a ModernWM session ends. Cross-application
interaction conflict: unrelated user daemons are treated as disposable session children.

**Recommendation:** Track spawned PIDs (e.g. in `struct modernwm_server`) and `kill()` only those on
cleanup, or scope cleanup to the process group/session the daemons were started in. Document the
daemon set so users know which names are reserved.

---

### FS-05 — `resolve_sibling_or_path_bin` TOCTOU + PATH-shadowing, no binary authentication

**File:** `src/compositor/mwm_session.c` (`resolve_sibling_or_path_bin`, ~line 1370; callers at lines
601, 621, 663, 1109, 1148, 1158, 1161)

The helper resolves `mnotify`, `msandbox`, `waykey`, `waykeyd`, `mpolkit`, and polkit-agent fallback
binaries by checking `access(X_OK)` on sibling dirs, `$PATH`, and fallback install dirs, then calls
`execv(path, argv)`. There is a classic TOCTOU between the `access()` check and `execv()`, and an
attacker-controlled or writable earlier `$PATH` entry can shadow the intended helper. No binary
authentication (hash/signature/mount-nosuid check) is performed. Polkit-agent fallbacks
(`/usr/libexec/soteria`, `hyprpolkitagent`, etc.) are resolved this way with no auth at all; only
`waykeyd` receives `verify_waykeyd_binary` treatment (in `pam_waykey.c`).

**Impact:** Privilege-adjacent helpers (polkit agent, waykeyd, secret-service daemon) can be
substituted by a same-named binary earlier in `$PATH` or swapped between check and exec. This is a
user-space / session integrity issue: the session's authentication agent and secret daemon are
attack-surface entries reachable via PATH manipulation.

**Recommendation:** Replace `access(X_OK)` + `execv` with `open()` + `fexecve()` (or `execveat` with
`AT_EACCESS`), restrict resolution to the trusted install sibling/`/usr/bin` tree (drop ambient
`$PATH` for installed-mode runs), and extend binary verification to polkit-agent helpers, not just
waykeyd.

---

### FS-06 — PAM wiring gap: pam_waykey.so is optional and never wired by default

**Files:** `packaging/pam/mlock`, `packaging/install.sh` (`--enable-pam`), `src/waykey/pam_waykey.c`

`packaging/pam/mlock` is installed to `/etc/pam.d/mlock` but contains only `auth` + `account`
`include system-auth` (no `password` stack, no `common-password`). `pam_waykey.so` is designed to be
mounted as `optional` and returns `PAM_IGNORE` on non-fatal conditions. The installer removes
`pam_waykey.so` references from `gdm-password`/`sddm`/`login`/`greetd`/`passwd` during clean, but
**never adds them** — wiring requires an explicit `--enable-pam` or a custom authselect profile. By
default no display manager or password change path invokes pam_waykey.so.

**Impact:** Waykey credential hand-off (login password → waykeyd over the 0600 control socket) is not
active in a default install; users get no waykey integration at login/unlock unless they manually
wire PAM. `pam_waykey.so` being `optional` means it can never lock a user out, but also cannot
guarantee credential delivery when it is present.

**Recommendation:** Document the exact PAM snippets for gdm/sddm/login/greetd/passwd, ship an
authselect profile or example include, and decide whether pam_waykey.so should be `required` in
`/etc/pam.d/mlock` for the locker path. Consider adding a `password` include to mlock for
passwd integration.

---

### FS-07 — Installer clean is over-broad and removes units never installed

**File:** `packaging/install.sh`

The clean path:
- `pkill -x` kills `waykeyd`, `modernwm-launcher`, `mnotify`, `mclip`, `mlock`, `mmenu`, `mshot`
  unconditionally — including a user's independently running waykeyd/secret service.
- Strips `pam_waykey.so` from PAM files even if the operator added them manually (no manifest
  tracking of what ModernWM installed).
- Removes `/etc/systemd/user/modernwm.service`, `/usr/lib*/systemd/user/modernwm.service`,
  `~/.config/systemd/user/modernwm.service` and `modernwm-session.target` from both system and user
  locations — but `modernwm.service` was never shipped, so this is a no-op that signals packaging
  confusion, and removing `modernwm-session.target` deletes a unit the current tree does install.

**Impact:** Clean can kill unrelated user daemons and delete user-intended PAM/config changes;
uninstall references and removes non-existent units while inconsistently handling the one unit that
*is* shipped.

**Recommendation:** Maintain an install manifest (list of files ModernWM actually installed) and
clean only those paths; scope `pkill` to PIDs ModernWM started; stop removing `modernwm.service`
(per FS-01) and treat `modernwm-session.target` as an installed artifact.

---

### FS-08 — Desktop/launcher and portal inconsistencies

**Files:** `packaging/wayland/modernwm.desktop`, `modernwm-app.desktop`,
`mwm-config-cli.desktop`, `modernwm-portals.conf`

- `modernwm.desktop` (session) → `Exec=modernwm-session`; `modernwm-app.desktop` → `Exec=modernwm`.
  Different bin names for "session" vs "app" launchers with overlapping `Name=`/`Comment=`; users
  launching the wrong one get a compositor with or without session env setup.
- `mwm-config-cli.desktop` → `Exec=mwm-config-cli` resolves via ambient `$PATH` (no
  `TryExec=` path hardening); inconsistent with the `/usr`-aware resolution in the shell launchers.
- No desktop entry or autostart for `mlock` (the screen locker is not launchable from an apps menu).
- `modernwm-portals.conf` sets `default=kde;gtk;gnome;lxqt` while routing ScreenCast/Screenshot to
  `wlr` — on a non-KDE/GNOME ModernWM session the preferred-backend list may pull in portal
  implementations the user does not run, conflicting with the `wlr` overrides.

**Impact:** User-space confusion about which entrypoint starts a full session; portal routing may
misbehave on desktops outside kde/gnome; locker undiscoverable.

**Recommendation:** Unify or clearly distinguish the two launchers (session vs bare compositor),
add `TryExec=` with absolute path to `mwm-config-cli.desktop`, add an `mlock.desktop` (or autostart
with `Hidden=true` for session-triggered launch), and align portal `default=` backends with the
wlroots-targeted deployment.

---

### FS-09 — Ecosystem daemons hard-depend on systemd user session

**File:** `src/compositor/mwm_session.c` (`start_ecosystem_daemons`, ~line 1282)

`start_ecosystem_daemons` calls `systemctl --user` to restart portal units and spawns
kanshi/udiskie/swayosd-server/gammastep/mnotify/mclip. On seats without a systemd user manager
(pure seatd/DRM, non-systemd distros) these calls silently fail and the daemons never start; there is
no fallback and no user-visible degradation notice.

**Impact:** Silent loss of portal integration (ScreenCast/Screenshot, secrets, notifications) and
ecosystem daemons on non-systemd seats; application interaction (screenshare, secret storage) works
on systemd desktops and breaks elsewhere with no diagnostic.

**Recommendation:** Guard daemon startup on `systemctl --user` availability (or `sd_booted()` /
`XDG_RUNTIME_DIR/bus`), log a notice when portals/daemons are skipped, and document non-systemd
limitations.

---

### FS-10 — mlock not integrated into session idle/autostart

**Files:** `src/mlock/mlock.c`, `packaging/wayland/modernwm.desktop`, `src/compositor/mwm_main.c`

`mlock` is a standalone PAM screen locker built on ext-session-lock-v1, but it is not referenced by
the session target, the `modernwm.desktop` desktop entry, or any autostart path. `mwm_main.c`
installs an idle inhibitor (`systemd-inhibit --what=idle`) but there is no idle → lock hook that
launches `mlock`. The locker is only reachable by manually running `mlock` or via IPC `--lock`.

**Impact:** No automatic screen lock on session idle; the locker exists but is not part of the
session's lock/suspend flow, so stepping away from a ModernWM session leaves the desktop unlocked.

**Recommendation:** Wire `mlock` into the session idle path (systemd-inhibit/unblock → ext-session-lock
activation → `mlock` launch) or document that users must launch `mlock` manually/bind it to a key.

---

## Out of scope (already covered elsewhere)

- `src/compositor/` — covered by `audit/compositor.md` and `audit/security-audit-cybertiel.md`
  (compositor caps, IPC token auth, sandbox, render paths). Not re-audited here per scope.
- `src/mbar/`, `src/mmenu/`, `src/mshot/`, `src/mclip/`, `src/mnotify/`, `src/msandbox/`,
  `src/launcher/`, wayland protocols — out of scope for this user-space/sessions pass.
- Security findings #1–#8 from `audit/security-audit-cybertiel.md` — all addressed in commits
  `21c527b` and `48f1459`; not re-litigated here except where they touch session/packaging logic
  (FS-05 notes the waykeyd binary-auth gap extends to polkit helpers).

---

## Relevant files

- `packaging/bin/modernwm-session` — DM session entry; env/socket exports; compositor launch
- `packaging/bin/modernwm` — compositor launcher; duplicates env/runtime logic
- `packaging/systemd/user/modernwm-session.target` — minimal unit, no ExecStart
- `packaging/pam/mlock` — PAM config for mlock (system-auth only)
- `packaging/wayland/modernwm.desktop` — session desktop entry (Exec=modernwm-session)
- `packaging/wayland/modernwm-app.desktop` — app launcher entry (Exec=modernwm)
- `packaging/wayland/mwm-config-cli.desktop` — config GUI entry (Exec=mwm-config-cli)
- `packaging/wayland/modernwm-portals.conf` — xdg-desktop-portal routing
- `packaging/fedora/modernwm.spec` — RPM spec; references modernwm.service removal never installed
- `packaging/install.sh` — installer; cleans modernwm.service + target; PAM via --enable-pam
- `Makefile` — install/uninstall targets; uninstall removes modernwm.service (never installed)
- `src/compositor/mwm_session.c` — start_polkit_agent, start_ecosystem_daemons,
  cleanup_ecosystem_session, resolve_sibling_or_path_bin, sync_session_environment
- `src/compositor/mwm_main.c` — compositor entry; server/session setup; idle inhibition
- `src/compositor/mwm_ipc.c` — per-session token auth, IPC socket binding, peer UID verification
- `src/mlock/mlock.c` — PAM screen locker; keyring lock/unlock via waykey_ctrl_*; pw_buf wipe paths
- `src/waykey/pam_waykey.c` — PAM module; verify_waykeyd_binary (F8) before exec
- `src/waykey/waykey_common.c` — env path validation, peer_is_waykeyd, waykey_ctrl_request
- `src/waykey/waykeyd.c`, `src/waykey/waykey_cli.c` — secret-service daemon + CLI (control socket)

---

## Resolution status & tracked TODOs

| ID | Status | Resolution |
|----|--------|------------|
| FS-01 | Fixed | `modernwm.service` removal dropped from Makefile uninstall + install.sh clean; stop/disable now targets the actually-shipped `modernwm-session.target` (commit b6b6d73). |
| FS-02 | Fixed | `modernwm-session.target` documented as a grouping/binding target (targets cannot carry `ExecStart`); DM desktop entry is the session entrypoint (commit 87a1fa3). |
| FS-03 | Fixed | Compositor binary is the single session-env source; shell wrappers no longer duplicate env logic; `modernwm-env.sh` deleted (commits 7b7278b, 400a6b4). |
| FS-04 | Open | C-scope: `cleanup_ecosystem_session` kills by name. See TODO below. |
| FS-05 | Open | C-scope: `resolve_sibling_or_path_bin` TOCTOU/PATH-shadowing. See TODO below. |
| FS-06 | Partial | mlock PAM config gained `password include system-auth` (commit 49ba808). `pam_waykey.so` wiring remains opt-in via `--enable-pam` (authselect systems should use a custom profile). |
| FS-07 | Fixed | Installer clean is manifest-driven: `install-native` writes `install-manifest`; clean removes only manifest-listed files, scoped pkill, `.bak`-scoped PAM strip (commit 6c2adb0). |
| FS-08 | Fixed | Absolute `TryExec` on `mwm-config-cli.desktop`; portal `default=gtk`; added `mlock.desktop` (NoDisplay) wired into Makefile/install.sh (commit 6c022da). |
| FS-09 | Open | C-scope: ecosystem daemons hard-depend on systemd user session. See TODO below. |
| FS-10 | Partial | `mlock.desktop` (NoDisplay) added so the locker is referenceable by session managers (commit 6c022da). The compositor-side idle→lock hook is C-scope. See TODO below. |

---

### Tracked TODOs — C-scope findings (require `src/compositor/` + wlroots build)

These live in `src/compositor/` which this audit explicitly scopes out (covered by `audit/compositor.md` / `audit/security-audit-cybertiel.md`), and cannot be compiled or tested in this environment (wlroots headers not installed). Recorded here as todos with recommended approaches so they are not lost.

#### TODO FS-04 — `cleanup_ecosystem_session` kills by name, not ownership

**File:** `src/compositor/mwm_session.c` (`cleanup_ecosystem_session`, ~line 1337)

**Problem:** Session teardown runs `pkill -u "$UID_NUM" -x "$proc"` for `mnotify mclip mlock mmenu swayosd-server kanshi gammastep udiskie`, killing every user-owned process with those names — including independently running instances unrelated to this ModernWM session. `start_ecosystem_daemons` (~line 1282) spawns daemons without recording their PIDs.

**Recommended approach:**
- Add a tracked-pid set to `struct modernwm_server` (e.g. a small array/linked list of `pid_t` + count, or a hash set).
- In `start_ecosystem_daemons`, record the PID of each spawned daemon immediately after `fork()` succeeds, before the child execs.
- In `cleanup_ecosystem_session`, `kill()` only the recorded PIDs (with `waitpid` to reap), then clear the set. Fall back to process-group scoping if PID tracking is unavailable.
- Document the reserved daemon name set so users know which names ModernWM manages.
- Do **not** keep the name-based `pkill` as the primary path; it is a cross-application conflict hazard.

#### TODO FS-05 — `resolve_sibling_or_path_bin` TOCTOU + PATH-shadowing, no binary auth

**File:** `src/compositor/mwm_session.c` (`resolve_sibling_or_path_bin`, ~line 1370; callers at lines 601, 621, 663, 1109, 1148, 1158, 1161)

**Problem:** Resolves `mnotify`, `msandbox`, `waykey`, `waykeyd`, `mpolkit`, polkit-agent fallbacks via `access(X_OK)` then `execv(path, argv)`. Classic TOCTOU between check and exec; ambient `$PATH` can shadow the intended helper; no binary authentication (hash/signature/nosuid). Only `waykeyd` gets `verify_waykeyd_binary` treatment (in `pam_waykey.c`).

**Recommended approach:**
- Replace `access(X_OK)` + `execv` with `open()` + `fexecve()` (or `execveat` with `AT_EACCESS`) to eliminate the TOCTOU window.
- Restrict resolution to the trusted install sibling tree and `/usr/bin` (or `PAM_DIR` for modules); drop ambient `$PATH` for installed-mode runs. Dev-tree runs may keep sibling-relative resolution.
- Extend binary verification (hash/mount check) to polkit-agent helpers and other privilege-adjacent helpers, not just `waykeyd`.
- Log a security-relevant warning when resolution falls outside the trusted tree.

#### TODO FS-09 — Ecosystem daemons hard-depend on systemd user session

**File:** `src/compositor/mwm_session.c` (`start_ecosystem_daemons`, ~line 1282)

**Problem:** Calls `systemctl --user` to restart portal units and spawns kanshi/udiskie/swayosd-server/gammastep/mnotify/mclip. On seats without a systemd user manager (pure seatd/DRM, non-systemd distros) these silently fail; no fallback, no user-visible notice.

**Recommended approach:**
- Guard daemon startup on systemd availability (`sd_booted()` / `systemctl --user` presence / `$XDG_RUNTIME_DIR/bus`).
- Spawn daemons directly (fork+exec) as a fallback on non-systemd seats rather than silently skipping.
- Log a notice (via the session log / syslog) when portals or daemons are skipped or fall back, so operators can diagnose.
- Document non-systemd seat limitations.

#### TODO FS-10 (compositor hook) — mlock not integrated into session idle path

**Files:** `src/mlock/mlock.c`, `src/compositor/mwm_main.c`

**Problem:** `mlock` (PAM screen locker on ext-session-lock-v1) is not wired into the session idle flow. `mwm_main.c` installs an idle inhibitor (`systemd-inhibit --what=idle`) but there is no idle → lock hook launching `mlock`. The locker is reachable only manually or via IPC `--lock`. (The `mlock.desktop` NoDisplay entry was added for discovery, commit 6c022da.)

**Recommended approach:**
- In `mwm_main.c`, hook the idle-inhibit/unblock cycle: when the session goes idle, unblock idle inhibition and activate ext-session-lock-v1, then launch `mlock`; on unlock/resume, re-inhibit idle.
- Bind `mlock` launch to the compositor's lock IPC (`--lock`) and to suspend/resume events.
- Keep `mlock.desktop` NoDisplay so it is not a menu app but is referenceable by session managers/scripts.
- Document that automatic screen lock requires this compositor-side hook; without it, stepping away leaves the desktop unlocked.

