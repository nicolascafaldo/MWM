# ModernWM security audit — findings index

Read-only audit (Assurance mode), working tree as of 2026-12-08 (uncommitted
changes included). Five component researchers + deterministic pattern scan
(0 classic dangerous-pattern hits) + independent verification of every
headline finding against the code. No buffer overflows were found in the
audited parsers; the glaring issues are auth/sandbox semantics.

| File | Module | Findings |
|---|---|---|
| [compositor.md](compositor.md) | `src/compositor/` | 9 (2 High) |
| [sandbox-policy.md](sandbox-policy.md) | `src/common/` | 10 (3 Medium) |
| [waykey.md](waykey.md) | `src/waykey/`, `packaging/pam/`, `packaging/waykey/` | 9 (1 High) |
| [msandbox-launch.md](msandbox-launch.md) | `src/msandbox/`, `packaging/bin/`, `packaging/install.sh`, `Makefile` | 12 (3 Medium) |
| [clients.md](clients.md) | `src/mbar/`, `src/mwm-config/`, `src/mlock/`, `src/mmenu/`, `src/mshot/`, `src/mclip/`, `src/mnotify/`, `src/launcher/` | 10 (2 Medium) |

## Task breakdown for fix sub-agents

Each task = one sub-agent fixing the findings in one file, then `make test`
must pass. Order matters where noted (compositor filter fix first — several
clients' fail-open issues are mitigations, not root causes).

1. **Task A — Compositor gates** (`compositor.md` F1, F2, F5):
   gate virtual keyboard/pointer to trusted clients; add foreign-userns
   check to `mwm_client_is_sandboxed`; session-lock/screencopy consent.
2. **Task B — Sandbox policy library** (`sandbox-policy.md` F1–F5):
   allow-list/canonicalize vault+socket paths, fail-closed mode parsing,
   tighten wipe anchor, GPU default off.
3. **Task C — msandbox launcher** (`msandbox-launch.md` F1, F2, F3):
   fail closed when Landlock missing, render-node-only GPU bind, scrub
   kernel keyrings. (Depends on B for policy defaults.)
4. **Task D — Waykey auth** (`waykey.md` F1–F4):
   authenticate `waykeyd` peer binary in PAM client, require old password
   for rekey, authenticate Polkit sender, harden sandbox detection.
5. **Task E — Clients fail-closed** (`clients.md` F1, F2 + `compositor.md` F3/F4):
   mclip/launcher must fail closed on IPC failure; clipboard attribution.
6. **Task F — Hardening sweep** (all remaining Low findings across files):
   rate limits, bounds clamps, fd inheritance, log perms, seccomp/rlimits,
   NOEXEC tmpfs, PDEATHSIG, prompt/property authz, DH upgrade or removal.

## Suggested fix order

A → B → C → D → E → F, `make test` green after each task.
