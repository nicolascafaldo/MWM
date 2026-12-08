# Audit findings — `src/compositor/`

Threat model: (a) untrusted Wayland client incl. sandboxed apps, (b) same-UID
local process, (c) other-UID local process, (d) attacker-controlled config
values/titles/geometry. All findings verified against code unless marked
conditional.

## F1 — High — Virtual keyboard/pointer injection fires compositor keybindings

- Locations: `mwm_main.c:587-602`, `mwm_input.c:819-841`, `mwm_input.c:674-687`, `mwm_input.c:186-275`
- `server_new_virtual_keyboard()` attaches the device with no client trust
  check. Virtual-key events flow through the same `keyboard_handle_key` path
  as hardware, so any client can send Alt+Return (`kb_terminal` →
  spawn terminal in workspace), lock/exit binds, or configured custom binds
  (`spawn_in_active_workspace(..., custom_binds[i].command)`). With virtual
  pointer too: full input injection as the user (type into a freshly spawned
  terminal or a sudo prompt in another window).
- Fix direction: only allow virtual keyboard/pointer from trusted clients
  (e.g. exclude from privileged-global filter for untrusted/sandboxed, or
  require explicit opt-in), and/or never route virtual input to compositor
  keybindings.

## F2 — High (conditional) — Sandbox global-filter bypass for main-socket user-namespace sandboxes

- Locations: `mwm_tiling.c:1195-1226`, `mwm_input.c:904-943`; contrast `mwm_shell.c:489-496`
- `mwm_client_is_sandboxed()` recognizes only dedicated-sandbox-socket
  clients and security-context clients. Window classification *does* add a
  `mwm_pid_in_foreign_user_ns()` check, but the global filter gate does not.
  A bwrap-style client with the host socket bind-mounted but no
  security-context proxy is treated as fully trusted: screencopy
  (screen read), data-control (clipboard theft), layer-shell overlay,
  output-manager, idle-inhibit, DRM lease (`mwm_input.c:946-954` grants
  unconditionally once bound), virtual keyboard (→ F1).
- Fix direction: add the foreign-userns check to `mwm_client_is_sandboxed()`
  (reuse the window-classification logic).

## F3 — Medium — Clipboard isolation bypassed: regular selection always attributed to host

- Locations: `mwm_input.c:1591-1602`, `mwm_input.c:1523-1545`, `mwm_tiling.c:1099`
- `selection_source_caller_domain()` is a stub returning `-1` (host). A
  sandboxed app's clipboard is recorded as host-owned, so
  `mwm_clipboard_sync_for_focus` doesn't clear on focus change; user paste
  in a host terminal delivers attacker text (pastejacking) despite
  `MWM_CLIP_ISOLATED`. Primary selection attributes correctly by focus.
- Fix direction: attribute regular selection by owning client→workspace
  (dedicated socket tracking / security-context / focus at set time), and
  treat unattributed as sandboxed (fail closed), not host.

## F4 — High (conditional) — IPC socket is a same-UID unauthenticated shell/exit/sandbox console

- Locations: `mwm_ipc.c:956-981`, `558-564`, `555-557`, `632-663`, `1011-1033`; peer check `src/common/mwm_ipc_proto.c:323-341`
- Other-UID protection is solid (0600, `SO_PEERCRED` UID, foreign-userns
  rejection). Residual boundary is exactly "same real UID + same user
  namespace". Any same-UID helper, or a mount/net-namespace-only sandbox
  that can reach the socket (`MODERNWM_IPC_SOCK` exported at
  `mwm_main.c:1042` / `mwm_session.c:834-849`, predictable name
  `modernwm-ipc-<pid>.sock`), gets arbitrary command execution (`exec`,
  shell when metachars present), session exit, output reconfig, sandbox
  destruction. Minor: PID-reuse race after `accept4`;
  `peer_pid==0` passes userns test (`mwm_tiling.c:1186`).
- Fix direction: per-connection token/secret in runtime dir (0600) required
  on first request; reject `peer_pid==0`; consider dropping shell form of
  `exec` or restricting to argv form.

## F5 — Medium — Any client can take the session lock (phishing) and screencopy without consent

- Locations: `mwm_output.c:700-739`, `667-684`, `mwm_input.c:505-519`, `mwm_main.c:403,498`, `mwm_shell.c:1396-1420`, `mwm_session.c:945-984`
- Any client binding `ext_session_lock_manager_v1` can create a fake lock
  surface, harvest the typed password, then self-unlock (compositor never
  authenticates unlock). Layer-shell OVERLAY + exclusive keyboard
  auto-focus, and app_id/title containing "pinentry"/"authentication
  required" classified as trusted dialogs, aid fake prompts. Screencopy
  exposed with no portal/consent.
- Fix direction: restrict session-lock manager to trusted clients (same
  gate as F1/F2); portal/consent for screencopy.

## F6 — Medium — Unbounded client objects → memory/fd exhaustion; per-commit regex cost

- Locations: `mwm_shell.c:499-552`, `1522-1574`, `646-665`, `688-701`, `mwm_output.c:496-498`, `mwm_tiling.c:119-180,418-428`
- No per-client/global caps on clients, toplevels, layer surfaces, popups,
  idle inhibitors. Every toplevel commit runs POSIX regexes over
  client-controlled title/app_id for up to 32 rules × 4 subjects.
  IPC `get_windows`/`get_outputs` rebuild up to 4 MiB replies on the loop.
- Fix direction: per-client object caps; cache rule results keyed by
  title/app_id hash; budget IPC reply building.

## F7 — Low — Client floating geometry unbounded (signed-overflow UB potential)

- Locations: `mwm_shell.c:261-269`, `mwm_tiling.c:448-455`, `modernwm-render.c:1606,1641-1652,187-188`
- `set_window_geometry` near INT_MAX flows into `tx+tw` etc. without upper
  clamp (map path clamps; this path doesn't). Guards appear to neuter
  wraps in practice; clamp at source anyway.

## F8 — Low — Output mode/refresh unbounded on IPC path; `llround` overflow

- Locations: `mwm_ipc.c:231-239,244-254`, `mwm_config.c:1293-1301`
- No maxima (scale correctly bounded 0.25–8.0); `hz=1e308` → `llround`
  overflow → implementation-defined cast; IPC path commits custom mode
  without `test_state` (config path does, `mwm_output.c:36-41`).

## F9 — Low (by design, conditional) — Config file is effectively code

- Locations: `mwm_tiling.c:1818-1821`, `mwm_session.c:2075-2078,1077-1092,1139,1309-1324`, `modernwm-render.c:1326-1332`, `mwm_config.c:502-514,731`
- `[idle] lock_command`, `[menu] command`, custom binds, `[session]
  polkit_agent` are arbitrary execution; wallpaper/ICC paths opened as-is
  (symlinks followed). `resolve_sibling_or_path_bin` prefers a binary next
  to the compositor: planting `mlock` in a writable build dir yields
  execution. Risk gated on config-write access (→ F4 reload chain).

## Checked OK

IPC other-UID auth + bounds/caps, config numeric clamping, atomic config
writes, cursor-theme sanitization, fixed-literal metrics commands,
force-kill pid verification (never trusts XWayland `_NET_WM_PID`),
sandbox socket 0600 + peer-euid accept, pidfd supervisor termination,
destroy-handler pointer clearing, overflow-checked canvas allocation,
lock-state input confinement, no format-string sinks, JSON escaping.
