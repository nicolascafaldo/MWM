# Audit findings — `src/waykey/`, `packaging/pam/`, `packaging/waykey/`

## F1 — High — Fake control-socket daemon harvests the PAM login password

- Locations: `waykey_common.c:416-449`, `pam_waykey.c:230-245`
- Client checks socket ownership + peer UID only — never that the peer is
  actually `waykeyd` (no `/proc/<pid>/exe` / inode identity). PAM module
  sends the cached token to whatever listens at the control socket.
- Exploit: same-UID process kills/squats `control.sock` before daemon
  start → at unlock/login, root PAM code sends the user's password to the
  fake daemon.
- Fix direction: verify peer binary identity (exe path == expected
  `waykeyd`, same exe inode as installed) after connect, before sending
  any credential; ideally a daemon-generated credential file (0600) the
  daemon proves knowledge of.

## F2 — Medium — Polkit agent doesn't authenticate `BeginAuthentication` sender

- Locations: `waykeyd.c:744-752, 758-766, 799-815, 856-872, 941-948`
- Methods are `SD_BUS_VTABLE_UNPRIVILEGED`; sender not verified as
  `polkitd`; subject PID + identities taken from the message. Forged calls
  bypass sandboxed-caller policy, spoof prompts, exhaust the 16-prompt
  queue. `CancelAuthentication` checks only cookie knowledge. (Password
  still goes to `polkit-agent-helper-1`/PAM; forged cookie should fail
  there. Reachability depends on system-bus policy — none shipped in-tree.)

## F3 — Medium — `WAYKEY_CTRL_PASSWD` rekeys unlocked vault without old password

- Locations: `waykeyd.c:2418-2432`, `pam_waykey.c:328-338` (contrast CLI `waykey_cli.c:210-218`)
- Daemon requires only "unlocked", receives only the new password. PAM
  change path ignores unlock-with-old-token failure. Same-UID lockout/
  persistence under attacker-chosen passphrase; PAM desync risk.
- Fix direction: require current password in daemon PASSWD handling;
  PAM path must check unlock result.

## F4 — Medium — Sandbox detection heuristic, fails open for non-msandbox sandboxes

- Locations: `waykey_common.c:256-335`, `waykeyd.c:323-337, 2129-2139`
- Signals: foreign userns, cgroup marker, mountinfo marker,
  `MODERNWM_SANDBOX=` in initial env (attacker-clearable). A shared-userns
  sandbox without markers is classified unsandboxed → Secret Service /
  control ops allowed. PID-reuse race on `/proc/<pid>` re-reads. Polkit
  path treats missing subject PID as unsandboxed (compounds F2).

## F5 — Low — Control-socket `SYNC_ENV` / `RELEASE_BUS` redirect the daemon's bus identity

- Locations: `waykeyd.c:2129-2139, 2435-2522, 2526-2540`
- Any same-UID caller can `setenv` `DBUS_SESSION_BUS_ADDRESS` etc. and
  apply, or release `org.freedesktop.secrets` — then claim the name on the
  real bus and impersonate the keyring to apps.

## F6 — Low — Secret Service property getters and Prompt objects lack sandbox/owner authz

- Locations: `waykeyd.c:1713-1735, 1888-1945, 2010-2093, 2587-2613`
- Read-only property handlers (Items, Label, Attributes…) skip the sandbox
  check → metadata enumeration when unlocked. `Prompt.Dismiss` has no
  sandbox/owner check; `Prompt.Run` transfers paths without owner
  comparison; prompt IDs sequential (`p%lu`), any `/prompt/` path accepted
  by fallback finder.

## F7 — Low — No rate limit/backoff on control-socket vault unlock

- Locations: `waykeyd.c:2200-2233`
- Unlimited silent guesses via control socket (UI path caps one prompt
  activation at 5, but new activations reset). Argon2id cost mitigates;
  relevant where fs is sandboxed but socket isn't.

## F8 — Low — PAM-spawned `waykeyd` inherits unspecified fds

- Locations: `pam_waykey.c:100-194`
- Privileged child double-forks/drops privs/execs without closing inherited
  fds (Polkit helper child closes 3..1023 — PAM child doesn't). A
  non-CLOEXEC privileged descriptor in the PAM app leaks into the
  long-lived user daemon.

## F9 — Low — Secret Service transport: DH-1024/CBC, plaintext sessions accepted

- Locations: `waykeyd.c:1232-1245`, `waykey_vault.c:1298-1335, 1371-1405`
- Legacy group + unauthenticated CBC; `"plain"` sessions accepted.
  Mostly protocol-compatibility debt; local-bus MITM precondition.

## Checked OK

Control socket: daemon UID/root peer check, dir 0700, socket 0600/umask
0177, post-connect peer recheck. Secret Service: session↔sender binding,
locked-vault read/write rejection, zeroed session keys. Vault: O_NOFOLLOW
+ fstat, bounded KDF params (Argon2id ranges), atomic 0600 saves,
length-checked deserialization. Policy JSON: 256 KiB/depth caps, strict
string rules, Prompt/Deny-only evaluation, sandboxed-deny first. PAM
module: returns `PAM_IGNORE` everywhere (never grants auth), tokens in
mlocked memory zeroed on cleanup, fixed daemon paths, fresh env, no
`WAYKEY_CONTROL_SOCK` override for root/remote. Polkit helper: fixed
paths, no shell, fd closing, bounded output. Residual: some vault
plaintext buffers zeroed but not consistently mlock()ed.
