# Audit findings — `src/common/` (sandbox policy focus)

Headline: no buffer overflows in audited parsers (bounded copies
throughout). Risk is semantic: path validation is a lexical deny-list, and
three defaults fail open.

## F1 — Medium — Sandbox path validation is a deny-list; arbitrary host paths get RW rules

- Locations: `mwm_sandbox_policy.c:122-141, 161-176, 206-235, 281-284`
- Only exact roots blocked (`/`, `/usr`, `/etc`, `/home`, `/run`, …) plus
  specific fragments. Descendants pass: `/home/otheruser/...`,
  `/var/lib/<svc>/data`, `/etc/cron.d/x`. Runtime-socket denylist misses
  `systemd/private`, `gnupg/S.gpg-agent`, `kwallet.socket`,
  `ssh-agent.socket`. Socket path = parent `sandboxes/` dir or another
  workspace's sandbox socket (only `modernwm-ipc*` blocked) grants RW over
  all vaults / cross-workspace access. In-tree compositor generates these
  paths internally today, so this is a boundary-library flaw.
- Fix direction: allow-list — vault must be under the sandbox state base;
  socket must be exactly the per-workspace socket the compositor created.

## F2 — Medium — No canonicalisation: symlink components redirect vault/socket/wipe

- Locations: `mwm_sandbox_policy.c:72-83, 118-197, 199-237`
- All checks are raw-string (`strstr`/`strncmp`); nothing resolves
  symlinks. `msandbox` re-canonicalises with `realpath()`+revalidate
  (`msandbox.c:1038-1068`); the compositor caller does not
  (`mwm_tiling.c:1530-1540`).
- Fix direction: canonicalise (realpath/freopen-style dirfd walks) in the
  library before validating, for all callers.

## F3 — Medium — Vault wipe anchors on `/sandboxes/` substring anywhere; `rmdir` TOCTOU

- Locations: `mwm_sandbox_policy.c:357-368`
- `strstr(vault_dir, "/sandboxes/")` passes for any path containing the
  substring (`/srv/production/sandboxes/data`). `open()` follows
  intermediate symlinks (only final component `O_NOFOLLOW`); final
  `rmdir(pathname)` re-resolves after the fd walk. Interior entries are
  safe (dirfd-anchored `openat(O_NOFOLLOW)`, depth cap).
- Fix direction: prefix-match against canonical sandbox base; unlink via
  parent dirfd, never pathname re-resolution.

## F4 — Low/Medium — HOME anchoring bypasses

- Locations: `mwm_sandbox_policy.c:145-152, 213-223`; cf. `modernwm-common.c:137-150`
- "Under `/sandboxes/`" check accepts any later occurrence
  (`~/Documents/sandboxes/evil`). Checks use `getenv("HOME")` only;
  `resolve_home_dir()` passwd fallback means protections are skipped when
  `HOME` is unset/relative (common under systemd).
- Fix direction: prefix-match against resolved home + canonical sandboxes
  base; use passwd home consistently.

## F5 — Low/Medium — Three fail-open defaults/parses

- Locations: `mwm_sandbox_policy.c:18-29, 61-70, 199-204, 303`
- Garbage mode → `MWM_SANDBOX_OFF` (indistinguishable from explicit off):
  a config typo `workspace_2 = ephemerall` disables sandboxing on the
  compositor reload path (`mwm_config.c:1210,1351-1357`) and wipes the
  vault. GPU defaults `true` → RW `/dev/dri`. No enum range validation in
  `validate()`; `resolve_vault_dir` treats any non-EPHEMERAL as persistent.
- Fix direction: parse_mode returns an error/UNKNOWN that callers keep
  previous policy on; GPU default off; validate enum ranges.

## F6 — Low — MPRIS trusts any player; title/artist unsanitised here

- Locations: `mwm_mpris.c:58-98, 168-183`
- First "Playing" player wins; control/bidi chars pass through bounded
  (128 B) copies to the bar. Same-session spoof only (sandboxed apps get
  no host bus by default).

## F7 — Low — Image dimension caps checked after decoder allocation

- Locations: `modernwm-img.c:30, 60-75, 185-195`
- PNG/JPEG fully decode before `img_dims_safe()` (BMP/PNM pre-check file
  size). Memory-DoS only; copies bounded.

## F8 — Low (latent) — `mwm_layout_solve()` lacks upper-bound/NaN guards

- Locations: `mwm_layout.c:63-85`
- No in-tree caller; compositor config clamps gaps/ratios. Dead-code
  hardening: clamp above, reject NaN.

## F9 — Low (latent) — Backlight API writes to caller-supplied sysfs root

- Locations: `mwm_backlight.c:106-149`
- All in-tree callers pass NULL; device-name truncation mismatch
  (`device[128]` vs `sysfs_dir[256]`). Defence-in-depth only.

## F10 — Low (latent) — JSON extraction truncates silently; `\u0000` embeds NUL

- Locations: `modernwm-common.c:337-374`
- Parser-differential only; reachable input is same-UID IPC.

## Checked OK

Workspace bounds (0..8 everywhere), rule building (bounds before index,
overflow → error, never partial), wipe interior (dirfd-anchored, depth
cap), atomic writes (`O_EXCL|O_NOFOLLOW`, 0600), bounded string copies,
JSON helpers (depth-1 keys, ERANGE-checked ints), IPC proto caps +
fail-closed peer check, MPRIS memory safety, backlight math, BMP/PNM
decoder pre-checks and caps, keybind `is_safe_global`.
