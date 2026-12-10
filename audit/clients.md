# Audit findings — client tools

Scope: `src/mlock/`, `src/mbar/`, `src/mmenu/`, `src/mshot/`, `src/mclip/`,
`src/mnotify/`, `src/launcher/modernwm-launcher.c`, `src/mwm-config/`.
Headline: **no critical/high auth bypass in `mlock`'s PAM path** (fail-closed
1-byte result channel, EOF-safe). Top issues are fail-open sandbox checks.

## F1 — Medium — mclip clipboard isolation fails open; `--paste` skips check

- Locations: `src/mclip/mclip.c:156-187, 450-463`
- `active_workspace_clipboard_is_isolated()` returns false ("not isolated")
  on *any* failure: IPC missing/timeout/parse/malloc. Caller then persists
  the offer to host history DB (`history_save`). IPC hiccup on a sandboxed
  workspace leaks its clipboard to the host. `--paste` bypasses the check
  by design. (Note: its workspace scan shares mbar's outer-object skip
  pattern — see compositor audit sibling bug, fixed in mbar only.)
- Fix direction: fail closed (treat unknown as isolated: skip persisting);
  attribute paste by compositor-side data-control filtering.

## F2 — Medium — Launcher and mmenu fall back to unsandboxed exec on IPC failure

- Locations: `src/launcher/modernwm-launcher.c:444-488, 597-601, 623-649`; `src/mmenu/mmenu.c:690-698`
- IPC routing exists "so active workspace sandboxing is always respected",
  yet any IPC failure (timeout, squatted socket, reply spacing) silently
  `execvp`s directly from the host-side process, outside the sandbox.
- Fix direction: fail closed — if a sandbox policy could apply and IPC
  fails, refuse to launch and surface the error.

## F3 — Low — IPC reply reads can hang (byte-drip); mbar accumulates unbounded

- Locations: `src/mbar/mbar.c:520-558`, `src/mmenu/mmenu.c:373-402`, `src/mclip/mclip.c:101-128`, `src/mshot/mshot.c:299-325`
- mbar: unbounded realloc growth within 300 ms deadline (then truncates).
  Others: 300 ms *per-recv* timeout reset by each dripped byte → indefinite
  stall vs a fake IPC server squatting the uid-owned socket path.

## F4 — Low — mmenu interpolates `$HOME`/`$TERMINAL` unescaped into shell IPC command

- Locations: `src/mmenu/mmenu.c:766-772, 690-713`
- `xdg-open "<HOME>"` shipped to compositor IPC `exec` → `/bin/sh -c` when
  metachars present. Requires attacker-controlled HOME of menu process.

## F5 — Low — mwm-config sends wallpaper paths over line IPC without CR/LF escaping

- Locations: `src/mwm-config/mwm-config-wayland.c`; `src/mwm-config/mwm-config-engine.c` (wallpaper IPC)
- A wallpaper file named with embedded newline+quotes corrupts the request.
  Current compositor reads one request per connection (verified), so
  impact is truncation today; latent injection hazard. Launcher already
  rejects CR/LF — match it.

## F6 — Low — Notification and MPRIS surfaces are same-session spoofing channels

- Locations: `src/mnotify/mnotify.c:656-665, 581-606, 623-625`; `src/common/mwm_mpris.c:58-97`
- `Notify` unprivileged, sender `app_name`/`replaces_id`/sync-tags trusted
  → fake/replaced toasts. Any session-bus player can become the bar's
  "Playing" media. Deception only.

## F7 — Low — mlock: no retry backoff; password answered to echo-on prompts

- Locations: `src/mlock/mlock.c:365-409, 506-510, 1097-1109, 1413-1417`
- Conversation returns password for both ECHO_OFF and ECHO_ON; only
  display resets after failure (input blocked only while verifying).
  Deployment-dependent (PAM stack usually adds faildelay).

## F8 — Low — Signed-overflow-prone arithmetic on IPC-supplied integers

- Locations: `src/mshot/mshot.c:268-276, 362-378, 760-769, 436-439, 523-529`; `src/mmenu/mmenu.c:516-525, 1093`; `src/mbar/mbar.c:670, 1587`
- Unchecked `long`→`int` casts, `x+w` overflow, unbounded scale multiplied
  before range check, `atoi` on unbounded digit runs. Fake/compromised IPC
  peer → client crash/mis-crop UB.

## F9 — Low — Config TUI writes config strings to terminal unsanitised

- Resolved: the terminal TUI has been removed from `mwm-config-cli`.
- Previously `flush_canvas` emitted cell bytes raw — ESC/OSC sequences in config
  values (paths, rules, binds) could inject terminal escapes (e.g. OSC 52) on open.

## F10 — Low — Config-save SIGUSR2 fallback can signal the wrong process

- Locations: `src/mwm-config/mwm-config-engine.c` (`signal_compositor_usr2`)
- `/proc` scan matches argv[0] basename; spoofable argv[0] or PID-reuse race
  → SIGUSR2 to an innocent same-uid process on every save.

## Checked OK

- **mlock**: 1-byte fail-closed PAM result (EOF/killed child → failed),
  empty password never forks verify, conversation bounds (64 msgs, zeroed
  responses), signals ignored, `PR_SET_DUMPABLE=0`, core limit 0,
  mlocked+zeroed password buffer, keyring unlock only after PAM success,
  output-dims int32 guards, bounded config parsing.
- **mbar**: uid-owned+live-probed IPC socket, bounded workspace parse,
  async wpctl with deadline/SIGKILL-reap, fixed-argv volume/brightness,
  clamped rounding/border at render, stride/size validated.
- **mmenu**: fixed-cap recv, bounded JSON unescape, surface ≤8192 clamp.
- **mshot**: `O_EXCL|O_NOFOLLOW|0600` output, no /tmp fallback philosophy,
  stride/format whitelists rechecked at save, dims clamped, argv-only
  helper invocation.
- **mclip**: history DB magic/version/count/size validated, O_NOFOLLOW,
  atomic save, 0700 state dir, capped offer reads, control-stripped list.
- **mnotify**: thorough text sanitizer (tags/entities/C0-C1/UTF-8), no
  markup rendering, app_icon/image-data never fetched, urgency/timeout
  clamped, stack capped at 5.
- **launcher**: fully bounded .desktop parsing, control stripping,
  CR/LF rejection + quote-escaping for IPC, no `sh -c` standalone path.
- **mwm-config**: errno/endptr-checked numerics, exact-6-hex colours,
  CR/LF-stripping escape on save, mkstemp+0600+atomic rename, uid-owned
  socket discovery, bounded GUI text editing, UTF-8-safe keymap handling
  (length-bounded variant).
