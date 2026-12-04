Deep Technical & Security Audit: msandbox & ModernWM Companion Utilities

Audited against /home/antigravity/implementation_plan.md across src/msandbox/, src/common/mwm_sandbox_policy.{h,c}, src/mclip/, src/mshot/, src/mnotify/, src/mbar/, src/mmenu/, src/launcher/, and their compositor integration boundaries.

Part 1 — msandbox & mwm_sandbox_policy Security / Architecture Findings
P0-1. Mount Tree Fails to Hide Real $HOME, /run/user/$UID, Host Sockets (modernwm-ipc, waykey, wayland-0, bus), and Lacks pivot_root
Locations: src/msandbox/msandbox.c:231-264, src/msandbox/msandbox.c:478-486, src/common/mwm_sandbox_policy.c:155-184
Root Cause:
setup_namespaces() (msandbox.c:247-254) sets / to MS_REC | MS_PRIVATE and only bind-mounts <vault_dir>/tmp onto /tmp. It never calls pivot_root (implementation_plan.md:96), never overmounts real $HOME, and never mounts an isolated tmpfs over /run/user/$UID.
When Landlock is unavailable or disabled on the host kernel (apply_landlock() returns 0 at msandbox.c:151-153), main() (msandbox.c:483) still launches the child as long as ns_isolated == true. In that state, the sandboxed app has full read-write access to real $HOME, ~/.ssh, ~/.gnupg, ~/.config/modernwm, ~/.local/share/modernwm/keyring, /run/user/$UID/modernwm-ipc-*.sock, /run/user/$UID/waykey/control.sock, and /run/user/$UID/wayland-0.
Even when Landlock is active, Landlock v1–v5 does not restrict stat(), chdir(), access() metadata probing on real $HOME, nor abstract UNIX sockets when --net is set (CLONE_NEWNET omitted).
pol->audio_enabled (--audio at msandbox.c:385-388) is completely dead code: neither msandbox.c nor mwm_sandbox_build_fs_rules() (mwm_sandbox_policy.c:155-184) ever mounts or adds Landlock rules for PipeWire/PulseAudio or /dev/snd.
Concrete Fix:
Assemble a minimal new root on a tmpfs (size=64M,mode=0755), bind-mount RO OS trees (/usr, /lib, /lib64, /bin, /sbin, /etc/fonts, /etc/ssl, /etc/pki, /etc/ld.so.cache, minimal /dev with null, zero, urandom, optional /dev/dri), mount a fresh tmpfs (mode=0700) at <newroot>/tmp (or bind persistent vault tmp) and <newroot>/run/user/<uid>, bind-mount <vault_dir>/home onto <newroot><real_home> (or overmount /home with tmpfs containing only the vault home), bind-mount only the dedicated wp-security-context-v1 socket into <newroot>/run/user/<uid>/wayland-0 (plus pipewire-0 only when pol->audio_enabled), pivot_root(newroot, oldroot) and umount2("/oldroot", MNT_DETACH).
For MWM_SANDBOX_EPHEMERAL, back <vault_dir> (or sandbox $HOME + /tmp) with tmpfs (size=512M,mode=0700) inside CLONE_NEWNS as specified in implementation_plan.md:47, 143.
P0-2. Missing CLONE_NEWPID, Missing PID-1 Fork/Zombie Reaper, Cross-Process kill() Escape, and Missing Ephemeral Vault Cleanup
Locations: src/msandbox/msandbox.c:235, 400, 465-497, src/compositor/mwm_tiling.c:1130-1141
Root Cause:
setup_namespaces() (msandbox.c:235) omits CLONE_NEWPID (int flags = CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS;), violating implementation_plan.md:19, 96, 141.
Because uid_map maps orig_uid -> orig_uid (msandbox.c:241-242) and the child stays in the host PID namespace (without Landlock v6 LANDLOCK_SCOPE_SIGNAL), a sandboxed process can kill(pid, SIGKILL) any host process owned by the same user — including mlock (screen locker!), waykeyd, mbar, or modernwm itself, and can inspect /proc/<host_pid>/!
Under Linux semantics, unshare(CLONE_NEWPID) only places subsequently forked children into the new PID namespace as PID 1. msandbox.c:495 calls execvp() directly without forking a child or running a PID-1 reaper loop, and never mounts a fresh proc (/proc) inside the child's PID+mount namespace.
Because msandbox execvp()s directly, standalone msandbox --mode ephemeral never cleans up pol.vault_dir on exit. Meanwhile in the compositor, mwm_workspace_wipe_sandbox() (mwm_tiling.c:1133-1140) sends async planet_send_close(p) and immediately calls mwm_sandbox_wipe_vault_dir() before sandboxed processes terminate, racing open FDs/CWD and causing rmdir to fail with ENOTEMPTY.
Concrete Fix:
Add CLONE_NEWPID to unshare(flags), then fork():
Child (PID 1 in new PIDNS): mount private /proc (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL)), complete pivot_root/mounts + Landlock + PR_SET_NO_NEW_PRIVS, then fork() the target argv[cmd_idx] and act as a tiny PID-1 init loop (waitpid(-1, &st, 0) reaping all orphaned descendants, forwarding SIGTERM/SIGINT/SIGHUP to child pgrp, exiting when child and descendants finish).
Outer msandbox parent (or tmpfs unmount on namespace destruction): if pol.mode == MWM_SANDBOX_EPHEMERAL, wait for the PID-1 child to exit and run mwm_sandbox_wipe_vault_dir(pol.vault_dir) (in addition to tmpfs auto-teardown). Track PID-1 supervisor PIDs in modernwm_workspace (implementation_plan.md:151) so workspace wipe/disable sends SIGTERM/SIGKILL to the namespace init before wiping disk state.
P0-3. Broken End-to-End wp-security-context-v1 Socket Wiring (GUI Apps Cannot Start in Sandboxed Workspaces, or Bypass Global Filter)
Locations: src/compositor/mwm_tiling.c:1084-1124, src/compositor/mwm_session.c:614-617, src/msandbox/msandbox.c:306-322, src/compositor/mwm_shell.c:402-431
Root Cause:
ws->sandbox_sock_path (modernwm-compositor.h:231) is never populated anywhere in src/compositor/ (only cleared to '\0' at mwm_tiling.c:1096).
Therefore spawn_in_active_workspace() (mwm_session.c:614) never passes --wayland-sock to msandbox. configure_sandbox_env() (msandbox.c:321) then calls unsetenv("WAYLAND_DISPLAY") and mwm_sandbox_build_fs_rules() adds no Wayland socket rule — every Wayland client launched on a sandboxed workspace immediately fails to connect to Wayland.
Conversely, if a user manually passes --wayland-sock /run/user/$UID/wayland-0, msandbox.c:314 sets XDG_RUNTIME_DIR=/run/user/$UID (host runtime dir) and wlr_security_context_manager_v1_lookup_client() returns NULL in modernwm_global_filter() (mwm_input.c:839-842), completely bypassing the privileged Wayland protocol blocklist (zwlr_screencopy_manager_v1, zwlr_data_control_manager_v1, zwp_virtual_keyboard_manager_v1, ext_session_lock_manager_v1, etc.).
In mwm_shell.c:403-431, the fallback detect_planet_sandbox_context() reads /proc/<pid>/environ (MODERNWM_SANDBOX_WS=), which is client-writable memory (unsetenv / stack overwrite) and must not be trusted for security pinning when wp-security-context-v1 is absent.
Concrete Fix:
Mint a real wp-security-context-v1 listening socket (sandbox_engine = "modernwm-workspace", instance_id = "ws-N") either in mwm_workspace_set_sandbox() (storing path in ws->sandbox_sock_path under a 0700 dir and keeping close_fd open until workspace teardown) and/or directly inside msandbox prior to unshare() when --wayland-sock is omitted (connecting to host WAYLAND_DISPLAY, binding <vault_dir>/run/wayland-0, committing wp_security_context_v1, and closing the host Wayland connection before unshare).
Always set XDG_RUNTIME_DIR inside the sandbox to the isolated 0700 runtime directory (<vault_dir>/run or /run/user/<uid> tmpfs), never the host's XDG_RUNTIME_DIR.
P0-4. Inherited File Descriptor Leak Bypasses Both Landlock & Mount Namespace
Locations: src/msandbox/msandbox.c:465-495, src/compositor/mwm_session.c:516-529, 1140-1155
Root Cause:
Landlock explicitly does not restrict FDs opened prior to landlock_restrict_self() (/usr/include/linux/landlock.h:101-102), and any leaked directory FD allows openat()/fchdir() traversal outside mount overrides. Neither msandbox.c nor prepare_child_process() calls close_range(3, ~0U, 0).
Concrete Fix:
Call syscall(SYS_close_range, 3, ~0U, 0) at msandbox startup (with a /proc/self/fd loop fallback closing all FDs >= 3 on older libc/kernels). Also add close_range(3, ~0U, CLOSE_RANGE_CLOEXEC) in prepare_child_process().
P1-5. Symlink Traversal Bypass on --vault / --wayland-sock & Incomplete Forbidden Host Path List
Locations: src/common/mwm_sandbox_policy.c:82-143, src/msandbox/msandbox.c:113-128, 189-213
Root Cause:
mwm_sandbox_is_forbidden_host_path() (mwm_sandbox_policy.c:82-117) only checks substrings on the raw uncanonicalized string, and apply_landlock() (msandbox.c:190) opens rules with open(rules[i].path, O_PATH | O_CLOEXEC) without O_NOFOLLOW, while ensure_dir_p() (msandbox.c:113-128) walks mkdir() without O_NOFOLLOW. If --vault /tmp/v is a symlink to /home/user/.ssh or /home/user, validation succeeds and msandbox grants full fs_rw Landlock access to ~/.ssh or $HOME!
k_forbidden_fragments (mwm_sandbox_policy.c:86-98) fails to block:
Real $HOME itself (e.g. --vault /home/user or --vault /home/user/Documents passes validation!),
waykey secret storage (/.local/share/modernwm/keyring, see src/waykey/waykey_common.c:144) and control socket (/waykey/control.sock / /waykey),
Host $XDG_RUNTIME_DIR (/run/user/<uid> as a vault dir, /bus, /wayland-0, /pipewire-0),
System roots (/usr, /etc, /bin, /lib, /lib64, /sbin, /var, /proc, /sys, /dev, /root).
Concrete Fix:
Create vault directories step-by-step using openat(..., O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) + mkdirat(), resolve canonical path via /proc/self/fd/<fd> (readlink) or realpath(), re-run mwm_sandbox_is_forbidden_host_path() on the canonical path, and reject if vault_dir equals or contains real $HOME (unless strictly under $XDG_STATE_HOME/modernwm/sandboxes/) or $XDG_RUNTIME_DIR.
Open vault_dir and wayland_socket in apply_landlock() with O_PATH | O_NOFOLLOW | O_CLOEXEC, and check ll_add_rule() return value instead of casting (void)ll_add_rule(...) (msandbox.c:211). Also add /dev/zero RO/RW to mwm_sandbox_build_fs_rules().
P1-6. Landlock Struct Size / ABI v4–v6+ Handling (IOCTL_DEV, NET, scoped) & Silent Namespace Fallback
Locations: src/msandbox/msandbox.c:32-80, 149-264, 465-486
Root Cause:
When <linux/landlock.h> is present (msandbox.c:33-36), msandbox uses the build host's struct landlock_ruleset_attr (e.g., ABI v4 16-byte struct on Linux 6.7–6.11 headers lacking scoped, or 24-byte struct on 6.12+ headers) and passes sizeof(attr) unconditionally (msandbox.c:176). If compiled against newer headers (24 bytes) and run on an older kernel (e.g., 5.15 expecting 8 bytes if any newer field is set, or vice versa unable to use ABI v5 LANDLOCK_ACCESS_FS_IOCTL_DEV (1ULL << 15) and ABI v6 LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET | LANDLOCK_SCOPE_SIGNAL when built on older headers despite targeting Linux >= 7.1 per implementation_plan.md:19, 97).
apply_landlock() only checks abi >= 2 (REFER) and abi >= 3 (TRUNCATE), ignoring:
ABI v4: handled_access_net (LANDLOCK_ACCESS_NET_BIND_TCP | LANDLOCK_ACCESS_NET_CONNECT_TCP when !pol->net_enabled),
ABI v5: LANDLOCK_ACCESS_FS_IOCTL_DEV (1ULL << 15 — must be in handled_access_fs, stripped from non-GPU files like /dev/null, and allowed on /dev/dri when pol->gpu_enabled),
ABI v6: scoped (LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET | LANDLOCK_SCOPE_SIGNAL — prevents abstract UNIX socket escapes when --net is used and blocks cross-domain signals).
In setup_namespaces() (msandbox.c:240-254), failures of uid_map, gid_map, mount(..., MS_REC | MS_PRIVATE), and /tmp bind-mount are all ignored (void) while returning true. And at msandbox.c:466, if pol.net_enabled == true and setup_namespaces() returns false, msandbox silently drops all namespace isolation without aborting!
Concrete Fix:
Define an explicit struct mwm_ll_ruleset_attr { uint64_t handled_access_fs; uint64_t handled_access_net; uint64_t scoped; }; and compute attr_size dynamically from abi (abi <= 3 ? 8 : (abi <= 5 ? 16 : 24)), masking handled_access_fs, handled_access_net, and scoped strictly to bits supported by abi.
Check every write_proc_file and mount return code in setup_namespaces() and fail closed (return 1) whenever setup_namespaces() fails unless an explicit --allow-degraded flag is ever desired (never silent).
P1-7. Denylist Environment Scrubbing Leaks Loader & Host Secret Variables
Locations: src/msandbox/msandbox.c:266-323
Root Cause:
configure_sandbox_env() only unsetenv()s 9 variables (msandbox.c:296-304), leaking LD_PRELOAD, LD_LIBRARY_PATH, LD_AUDIT, WAYKEY_POLICY_PATH, PIPEWIRE_REMOTE, PULSE_SERVER, cloud/API tokens (GITHUB_TOKEN, AWS_*, etc.), and leaving host XDG_RUNTIME_DIR intact when pol->wayland_socket is empty.
Concrete Fix:
Snapshot allowlisted host vars (TERM, LANG, LC_*, TZ, USER, LOGNAME, sanitized default PATH), call clearenv(), and populate only the clean sandbox environment.
Part 2 — Companion Utilities Bugs, Security Issues & Phase 3/4 Gaps
P0-8. modernwm-launcher & mmenu & mbar: Command Injection (/bin/sh -c) AND Active Sandbox Workspace Bypass
Locations:
src/launcher/modernwm-launcher.c:246, 337-372
src/mmenu/mmenu.c:385-425
src/mbar/mbar.c:754-771, 1320-1352
src/compositor/mwm_ipc.c:380-520
Root Cause:
Sandbox Escape via UI Launchers: mbar, mmenu, and modernwm-launcher run on the host outside any sandbox. When the user switches to an active Sandboxed Workspace and launches an app via mmenu (Start -> Web Browser / Terminal / File Manager, mmenu.c:408-419), mbar (Apps, mbar.c:1323), or modernwm-launcher (launch_detached(), modernwm-launcher.c:337-372), they fork and exec directly in their unsandboxed host context instead of routing through compositor IPC spawn_in_active_workspace()! The user gets an unsandboxed app on a workspace badged as sandboxed, violating implementation_plan.md:48. (mwm_ipc.c currently lacks an exec <cmd> IPC handler calling spawn_in_active_workspace.)
/bin/sh -c Command Injection (implementation_plan.md:77 violation): modernwm-launcher.c:344, 365 formats .desktop Exec= strings and $PATH filenames (ent->d_name) into snprintf(full_cmd, ..., "%s -e %s", term, command) and passes full_cmd to execl("/bin/sh", "sh", "-c", full_cmd, NULL). Any shell metacharacters (;, $(), `, |, &) in a .desktop file or executable filename trigger arbitrary command execution.
Terminal Escape Injection in Launcher TUI: modernwm-launcher.c:198-204, 458-463 does not strip ESC/control bytes from .desktop Name=/Exec= before printing to the raw TTY, and lacks SIGINT/SIGTERM handlers to call restore_termios() (modernwm-launcher.c:384-396). Also collect_all_entries() (modernwm-launcher.c:263-276) ignores XDG_DATA_HOME and XDG_DATA_DIRS, and find_terminal_command() (286) still lists konsole/gnome-terminal.
Concrete Fix:
Add an exec <cmd> IPC command in src/compositor/mwm_ipc.c that delegates to spawn_in_active_workspace(server, cmd) so any app launched from modernwm-launcher or mmenu automatically inherits the active workspace's msandbox policy.
Replace /bin/sh -c in modernwm-launcher.c, mmenu.c, and mbar.c with direct argv tokenization + execvp/posix_spawn, sanitize control chars < 0x20 / 0x7F in TUI strings, respect XDG_DATA_HOME/XDG_DATA_DIRS, and trap SIGINT/SIGTERM to restore termios.
P1-9. mclip: Missing Phase 4 Sandbox Clipboard Isolation, Zombie/Pipe Hang on --copy, and Blocking Pipe DoS
Locations: src/mclip/mclip.c:179-212, 349-382, 417-446
Root Cause:
Zero Sandbox Clipboard Isolation (implementation_plan.md:20, 43, 89, 98, 167): mclip.c has no awareness of sandboxed workspaces or MwmSandboxClipboard (MWM_CLIP_ISOLATED / MWM_CLIP_ONEWAY_PASTE / MWM_CLIP_SHARED). Because standard wl_data_device_manager remains exposed to sandboxed Wayland clients, sandboxed apps can read host clipboard secrets on focus, and host mclip --daemon ingests and persists sandbox selections into host clipboard.db.
Stdout/Stdin FD Leak & Zombie in serve_payload() (mclip.c:368-376): mclip --copy / --copy-file / --select forks a background daemon process without closing/redirecting STDIN_FILENO/STDOUT_FILENO/STDERR_FILENO to /dev/null and without double-forking. Command substitutions like $(mclip --copy foo) hang forever waiting for EOF on stdout!
Unbounded Blocking read() DoS in read_offer_text() (mclip.c:181, 204): Uses pipe() (missing O_CLOEXEC) and blocking read(fds[0], ...) with no poll() timeout; a hung or malicious client offering text selection stalls mclip --daemon indefinitely.
Minor C11 Bugs: strtoul(argv[2], NULL, 10) (mclip.c:435) lacks endptr/sign validation; --copy-file (489-495) uses fseek/ftell without fstat regular-file check; --list (421-423) outputs raw ESC bytes (0x1B) to terminal.
Concrete Fix:
Enforce workspace clipboard isolation at the compositor seat selection boundary + mclip (clear/swap wlr_seat selection when focusing a MWM_CLIP_ISOLATED workspace, ignore sandbox offers in host mclip --daemon, and add an IPC/CLI action for explicit one-way host-to-sandbox paste).
Double-fork and redirect FDs 0, 1, 2 to /dev/null in serve_payload(); use pipe2(fds, O_CLOEXEC | O_NONBLOCK) + poll() with a 1500 ms deadline in read_offer_text(); sanitize control chars < 0x20 in --list.
P1-10. mshot: 10-bit/HDR SHM Format Corruption, Premature wl_buffer_destroy, /tmp SHM Churn, and Missing --window / Dimension Readout
Locations: src/mshot/mshot.c:84-94, 167-237, 386-423, 494-537, 553-713, src/compositor/mwm_input.c:63-71
Root Cause:
SHM Pixel Format & Stride Bugs (mshot.c:386-423, 510-529): frame_buffer() accepts any wl_shm_format without checking support (on 10-bit/HDR outputs using XRGB2101010/ABGR2101010, save_captured_png() misinterprets 10-bit pixels as 8-bit ARGB32), does not guard against multiple buffer events before buffer_done (leaking mmap/wl_buffer), and casts src_base + sy * app->buf_stride to const uint32_t * (mshot.c:516) without verifying (app->buf_stride % 4) == 0 (UBSan alignment fault).
Wayland Protocol Race & /tmp Churn (mshot.c:84-94, 233-236): create_shm_file() uses mkstemp("/tmp/mshot-shm-XXXXXX") without memfd_create or FD_CLOEXEC, creating/unlinking a filesystem file on every pointer motion event, and render_selection_overlay() calls wl_buffer_destroy(buf) immediately after wl_surface_commit instead of waiting for wl_buffer.release.
Helper Race (mshot.c:691-700): spawn_helper() forks mclip --copy-file asynchronously without waiting for mclip to read the file before mshot exits (and without reaping children).
Missing Phase 3 Features (implementation_plan.md:41, 54, 85):
No --window active-window capture mode (Alt+PrintScreen),
No live W × H pixel badge or tiled-window hover-snap in render_selection_overlay() (mshot.c:190-210),
mwm_input.c:66-70 runs mshot without --copy on PrintScreen/Shift+PrintScreen.
Concrete Fix:
Switch create_shm_file() to memfd_create("mshot-shm", MFD_CLOEXEC) and attach a wl_buffer_listener to destroy overlay buffers on .release.
Support XRGB2101010/ABGR2101010/BGR888 conversion (or select preferred 8-bit format on buffer_done), enforce buf_stride % 4 == 0 (or memcpy per pixel), and waitpid() on mclip’s outer fork before mshot returns.
Add --window (querying active window geometry via ModernWM IPC), render live W × H readout + window snap in Cairo overlay, and pass --copy from compositor screenshot keybinds.
P1-11. mbar & mmenu: Every-2s /bin/sh popen(), Hardcoded GNOME/GTK Applets, Protocol Bind Crash Risk, and Missing MPRIS/Backlight/Shield Polish
Locations:
src/mbar/mbar.c:391-402, 450-521, 738, 1074-1099, 1320-1352, 1411-1420
src/mmenu/mmenu.c:270-281, 329-359, 408-419, 852-865
Root Cause:
Phase 2 & 3 Shell-Out / GNOME/GTK Coupling Violations:
mbar.c:738 calls popen("wpctl get-volume ...", "r") synchronously inside the main Wayland loop every 2 seconds.
mbar.c:1339-1350 hardcodes GTK/GNOME/Cinnamon applets (nm-connection-editor, blueman-manager, blueberry, gsimplecal) and hardcodes foot (foot -e btop, etc.), while mmenu.c:418 hardcodes thunar || nautilus — violating implementation_plan.md:90.
Wayland Version Bind Bug (mbar.c:1412, 1416, mmenu.c:855, 859): Both bind wl_compositor v4 and wl_seat v5 unconditionally without ver < N ? ver : N, causing protocol termination on compositors exposing lower versions.
IPC Socket & JSON Bugs (mbar.c:450-521, mmenu.c:329-383): Neither sets signal(SIGPIPE, SIG_IGN), SOCK_CLOEXEC, or SO_RCVTIMEO/SO_SNDTIMEO on the UNIX socket (blocking read() stalls the UI if compositor hangs). mbar.c:502 searches "active": across the entire remaining JSON buffer without clamping to obj_end, misattributing active state if a field is omitted. Both duplicate config/JSON/palette code instead of linking src/common/modernwm-common.c.
Missing Phase 3/4 mbar Capabilities (implementation_plan.md:42, 49, 55, 84, 87):
No MPRIS2 track metadata/controls pill in mbar (and src/common/mwm_mpris.c lacks metadata query),
No backlight brightness pill / scroll control in mbar (src/common/mwm_backlight.c is unused by mbar),
Sandboxed workspaces only prepend text "S:" (mbar.c:1081-1083) instead of drawing the vector shield badge specified in implementation_plan.md:49, 55 (and mmenu caps workspaces at MMENU_MAX_WS = 8 instead of 9 and shows no sandbox indicator).
P2-12. mnotify: Mid-Codepoint UTF-8 Truncation, Preset Color Override Bug, and Missing OSD Synchronous/Value Hints
Locations: src/mnotify/mnotify.c:292-303, 307-347, 444-482, 1061-1153
Root Cause:
sanitize_notif_text() (mnotify.c:314-345) copies byte-by-byte up to out + 1 < cap and allows C1 control bytes (0x80..0x9F). Truncating multi-byte UTF-8 characters mid-sequence at cap - 1 produces invalid UTF-8, causing pango_layout_set_text() (609, 762, 779, 798) to fail UTF-8 validation and drop/warn on notification text.
Config Palette Override Bug (mnotify.c:292-303, also duplicated in mbar.c:391-402 and mmenu.c:270-281): if (has_preset && strcasecmp(preset, "custom") != 0) uses an else branch for has_void/has_acc/... overrides, silently discarding per-key [palette] overrides whenever a named preset is also present in modernwm.config.
Missing OSD Progress Bar & Synchronous Replacement Hints (implementation_plan.md:42, 54): dbus_notify() (mnotify.c:444-482) ignores value (int32 0..100 progress bar for brightness/volume OSD) and x-canonical-private-synchronous / synchronous hints (causing rapid volume/brightness adjustments to stack 5 separate cards unless the caller manually tracks --replace ID), and mnotify --send (1061-1097) lacks --value / --sync flags.
Concrete Fix:
Backtrack incomplete trailing UTF-8 continuation/lead bytes at the end of sanitize_notif_text(), apply ov_* color overrides after apply_palette_preset() unconditionally (in mnotify, mbar, and mmenu), and parse value (0..100 rendered bar) + x-canonical-private-synchronous slot replacement in dbus_notify() and mnotify --send.
