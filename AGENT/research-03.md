Deep Technical & Security Audit: waykey Suite & Session/Keyring Integration

Audited all requested waykey, mlock, compositor session, sandbox, Makefile, PAM, and packaging files in /home/antigravity/nicolascafaldo/ModernWM against implementation_plan(1).md and KEYRING_BASELINE.md. Findings are prioritized from P0 (Critical) to P2 (Medium/Low) with exact locations, root causes, and concrete fixes.

P0 — Critical Bugs (Crashes, Broken Login Auto-Unlock, Silent App Breakage, Untested Crypto)
1. Stack Buffer Over-Read / _FORTIFY_SOURCE=2 Crash in WAYKEY_CTRL_LIST
Location: src/waykey/waykeyd.c:1652-1672
Root Cause: n += snprintf(line + n, sizeof(line) - (size_t)n, ...) accumulates snprintf's untruncated return value into n on a char line[512] stack buffer. Because waykey_vault.c:486,509 allows 512-byte labels and 2048-byte attribute values, any item with a long attribute/URL pushes n > 512. Line 1670 (memcpy(out + len, line, (size_t)n)) then over-reads the stack past line[512]—leaking waykeyd stack memory over IPC or immediately aborting (SIGABRT) under -D_FORTIFY_SOURCE=2 / ASan when running waykey list.
Concrete Fix: Append directly into the dynamically grown WkBuf/heap buffer (or clamp n after every snprintf so (size_t)n never exceeds sizeof(line) - 1).
2. pam_waykey.so Wipes Cached PAM_AUTHTOK in pam_sm_setcred Before pam_systemd Creates /run/user/<uid>
Location: src/waykey/pam_waykey.c:79-85, 151-181, 211-226
Root Cause: Login managers (login, sddm-helper, gdm-session-worker, greetd) invoke pam_setcred(PAM_ESTABLISH_CRED) before pam_open_session(). On a fresh boot/login, pam_systemd.so (a session module) has not run yet, so /run/user/<uid> does not exist. attempt_waykey_unlock() sees sock_ready == false, fails to spawn/unlock waykeyd, and unconditionally executes line 180: pam_set_data(pamh, PAM_WAYKEY_DATA_KEY, NULL, NULL). Moments later, pam_open_session() runs pam_systemd.so and calls pam_waykey's pam_sm_open_session(), but the cached password is already gone—completely breaking zero-prompt login unlock on fresh logins.
Concrete Fix:
In pam_sm_setcred, only run attempt_waykey_unlock on PAM_REFRESH_CRED | PAM_REINITIALIZE_CRED (screen unlock), OR in attempt_waykey_unlock only clear PAM_WAYKEY_DATA_KEY if waykey_ctrl_unlock(...) == WAYKEY_CTRL_OK (and unconditionally clear it at the end of pam_sm_open_session; pam_waykey_cleanup guarantees cleanup on pam_end() regardless).
3. waykeyd Spawned Without WAYLAND_DISPLAY and Before Session D-Bus Is Guaranteed Ready
Location: src/waykey/pam_waykey.c:71-149, packaging/bin/modernwm-session:64, 95-112, packaging/bin/modernwm:571, 605-622, src/waykey/waykey_ui.c:726, src/waykey/waykeyd.c:1945-1984, src/compositor/mwm_session.c:884
Root Cause:
Both pam_waykey.so (spawn_waykeyd_for_user) and modernwm-session/modernwm launch waykeyd --daemon before modernwm-compositor creates its WAYLAND_DISPLAY socket (and modernwm-session:64 explicitly unset WAYLAND_DISPLAY). waykey_ui_open() (waykey_ui.c:726) calls wl_display_connect(NULL), which hardcodes wayland-0 when WAYLAND_DISPLAY is unset—failing whenever the compositor binds wayland-1+.
When spawned inside PAM before systemd --user / dbus-broker creates /run/user/<uid>/bus—or in modernwm-session:98 before dbus-run-session -- wraps the compositor on line 111—sd_bus_open_user(&d.ses_bus) fails once at startup (waykeyd.c:1956) and never retries. waykeyd stays alive without org.freedesktop.secrets, while pgrep -x waykeyd (modernwm-session:97) and polkit_agent_already_running_for_uid() (mwm_session.c:884) prevent a healthy waykeyd from starting.
pam_waykey.c:121-129 scrubs XDG_SESSION_ID, XDG_SEAT, XDG_VTNR, LANG from envp.
Concrete Fix:
Add a WAYKEY_CTRL_SYNC_ENV control op (or pass WAYLAND_DISPLAY, DBUS_SESSION_BUS_ADDRESS, XDG_SESSION_ID from modernwm-compositor / modernwm-session once the compositor and session bus are up), and have waykeyd's poll() loop retry sd_bus_open_user / sd_bus_request_name and register_polkit_agent if initially unavailable or updated.
In waykey_ui_open() (waykey_ui.c:726), if wl_display_connect(NULL) fails or WAYLAND_DISPLAY is unset, scan $XDG_RUNTIME_DIR for an active wayland-[0-9]* socket owned by getuid().
In modernwm-session / modernwm, never start waykeyd outside dbus-run-session when DBUS_SESSION_BUS_ADDRESS is empty.
4. Locked Vault SearchItems & CreateCollection Break libsecret, Antigravity, and Chromium/Electron Safe Storage
Location: src/waykey/waykeyd.c:945-952, 977-1013, 1174-1201
Root Cause:
Because item attributes are encrypted inside .mkr, when login_vault is locked (autologin, fingerprint login per KEYRING_BASELINE.md #8/#22, or after waykey lock), ss_search_items and col_search_items immediately return unlocked = [], locked = [] without prompting.
secret-tool lookup and Antigravity see 0 unlocked and 0 locked items, never call Unlock(), and treat saved tokens as nonexistent.
Chromium (KeyStorageLibsecret) and Electron safeStorage look up "Chrome Safe Storage" via SearchItems, get ([], []), assume no encryption key has ever been created, and attempt to generate/overwrite a new key—risking permanent loss of existing encrypted browser cookies/tokens or failing with IsLocked.
ss_create_collection (waykeyd.c:945-952) returns (WAYKEY_LOGIN_COL_PATH, "/") (no prompt needed) even when login_vault is locked, causing the caller's immediate CreateItem to fail with IsLocked.
Concrete Fix:
When login_vault->exists_on_disk && !login_vault->unlocked, queue SearchItems asynchronously (sd_bus_message_ref(m) in QueuedPrompt), present the Wayland Keyring Unlock overlay, and upon unlock execute waykey_vault_search and send the D-Bus reply (or return ([], []) if dismissed).
In ss_create_collection, if !d->login_vault->unlocked, return ("/", prompt_path) so the client runs Prompt.Prompt to unlock/create the vault first ( emitting (WAYKEY_LOGIN_COL_PATH) in Prompt.Completed).
5. OpenSSL 3.0/3.1 Compile Breakage, Untested OpenSSL Crypto in make test, & Silent Toy-Cipher Fallback
Location: src/waykey/waykey_vault.c:30-39, 145-148, 179-205, 233-253, Makefile:588-590, tests/test_modernwm.c:2089-2221
Root Cause:
OSSL_KDF_PARAM_ARGON2_MEMCOST and OSSL_KDF_PARAM_ARGON2_LANES (waykey_vault.c:145-146) only exist in OpenSSL >= 3.2 headers; on OpenSSL 3.0/3.1, -DWAYKEY_USE_OPENSSL=1 fails to compile even though runtime PBKDF2 fallback code exists on line 166.
Makefile:588-590 (make test) omits -DWAYKEY_USE_OPENSSL=1 and -lcrypto, so zero unit tests ever run OpenSSL Argon2id, PBKDF2, AES-256-GCM, DH-1024, HKDF-SHA256, or AES-128-CBC-PKCS7 (waykey_dh_negotiate and waykey_aes128_cbc_* have 0 tests in test_modernwm.c).
Any translation unit compiling waykey_vault.c without -DWAYKEY_USE_OPENSSL=1 silently ships a weak 64-round FNV/XOR stream cipher (WK_KDF_SELFTEST).
Concrete Fix:
Define #ifndef OSSL_KDF_PARAM_ARGON2_MEMCOST ("memcost"), OSSL_KDF_PARAM_ARGON2_LANES ("lanes"), OSSL_KDF_PARAM_THREADS ("threads").
Require #if !defined(WAYKEY_USE_OPENSSL) && !defined(WAYKEY_ALLOW_TEST_CRYPTO) -> #error.
In Makefile test, detect $(PKG_CONFIG) --exists libcrypto and pass -DWAYKEY_USE_OPENSSL=1 + libcrypto flags (otherwise -DWAYKEY_ALLOW_TEST_CRYPTO=1), and add DH-1024 + AES-128-CBC-PKCS7 roundtrip/padding/tamper tests in tests/test_modernwm.c.
P1 — High-Severity Bugs (Crypto Interop, Secret Service Spec, Polkit Agent, Sandbox Isolation)
6. DH dh-ietf1024-sha256-aes128-cbc-pkcs7 Server Public Key Not Padded to 128 Bytes
Location: src/waykey/waykey_vault.c:1054-1060
Root Cause: While shared_buf correctly uses BN_bn2binpad(shared, shared_buf, 128) before RFC 5869 HKDF-SHA256, the server's public key uses BN_bn2bin(pub, spub) (pub_len = BN_num_bytes(pub)). ~1 in 256 handshakes produces a <128-byte array (leading zero stripped), which strict Secret Service clients (oo7, Rust secret-service, Go keyring, Chromium checks) reject.
Concrete Fix: Allocate 128 bytes and serialize with BN_bn2binpad(pub, spub, 128) == 128. Also validate key != NULL, iv_out != NULL, and (plain_len == 0 || plain != NULL) in waykey_aes128_cbc_encrypt (waykey_vault.c:1095).
7. Invalid Session Treated as Unencrypted Plaintext + Missing Session Peer Isolation
Location: src/waykey/waykeyd.c:763-771, 828-843, 860, 1151-1160
Root Cause:
In read_secret_struct (waykeyd.c:828-836), if find_session_by_path(d, ses_path) returns NULL (nonexistent/evicted session), if (ses && ses->encrypted) evaluates false and falls through to storing the raw bytes as plaintext instead of rejecting with NoSession!
ses->owner is stored at OpenSession (waykeyd.c:869) but never verified in find_session_by_path, ss_get_secrets, read_secret_struct, or ss_session_close. Any local D-Bus peer can guess /org/freedesktop/secrets/session/s1 and close or use another app's session. Also, slot = 0 eviction (waykeyd.c:860) always evicts slot 0 rather than the oldest ses->id, and disconnected D-Bus clients never have their sessions reaped via NameOwnerChanged.
Concrete Fix: Require ses != NULL in read_secret_struct (returning org.freedesktop.Secret.Error.NoSession in CreateItem/SetSecret), enforce strcmp(ses->owner, sd_bus_message_get_sender(m)) == 0, evict the minimum ses->id on saturation, and subscribe to NameOwnerChanged to scrub closed peers' aes_keys.
8. Unlock, Lock, and Prompt.Completed Ignore Requested Object Paths (/org/freedesktop/secrets/aliases/default & Item Paths)
Location: src/waykey/waykeyd.c:230-248, 1015-1066, 1508-1518
Root Cause:
ss_unlock and ss_lock never read the ao input parameter and hardcode WAYKEY_LOGIN_COL_PATH in the reply ao and in emit_keyring_prompt_completed. When libsecret, Chromium, or Electron call Service.Unlock(["/org/freedesktop/secrets/aliases/default"]) or Service.Unlock(["/org/freedesktop/secrets/collection/login/1"]), clients checking whether their requested object path is present in the returned unlocked array treat the unlock as failed.
ss_unlock returns /org/freedesktop/secrets/prompt/p<N> without tracking pending prompt objects; any caller can invoke Prompt on arbitrary /org/freedesktop/secrets/prompt/anything.
prompt_dismiss_m (waykeyd.c:1512) only checks d->active and ignores prompts waiting in d->queue.
Concrete Fix: Parse and validate input ao paths in ss_unlock/ss_lock (accepting WAYKEY_LOGIN_COL_PATH, WAYKEY_ALIAS_DEF_PATH, and valid item paths under WAYKEY_LOGIN_COL_PATH/), store a small pending-prompt table mapping prompt_path -> requested ao paths, return those exact paths in unlocked / Prompt.Completed, and handle queued prompts in prompt_dismiss_m.
9. Missing Writable Properties, Missing D-Bus Signals, & Phantom Item Fallback Paths
Location: src/waykey/waykeyd.c:1133-1148, 1319-1330, 1403-1469, 1607-1635, 1966-1968
Root Cause:
Per the Secret Service spec, Collection.Label (s), Item.Label (s), and Item.Attributes (a{ss}) must be ReadWrite (SD_BUS_WRITABLE_PROPERTY). Currently they are read-only, breaking libsecret / secret-tool metadata updates.
secret_collection_vtable omits ItemCreated(o), ItemDeleted(o), and ItemChanged(o) signals, and waykeyd never emits PropertiesChanged (Locked, Items) or CollectionChanged when locking/unlocking (via mlock, PAM, CLI, or D-Bus) or modifying items. Long-lived libsecret/Electron/Chromium proxies retain stale cached Locked state.
sd_bus_add_fallback_vtable for WAYKEY_LOGIN_COL_PATH (waykeyd.c:1966) has no object-find check, so querying properties on nonexistent item /org/freedesktop/secrets/collection/login/99999 returns fake empty properties instead of UnknownObject.
Concrete Fix: Add writable property setters for Collection.Label, Item.Label, and Item.Attributes (persisting via waykey_vault_save), emit sd_bus_emit_properties_changed on both WAYKEY_LOGIN_COL_PATH and WAYKEY_ALIAS_DEF_PATH plus CollectionChanged / ItemCreated / ItemDeleted / ItemChanged, and verify item existence in item property/method handlers.
10. Polkit Helper Zombie Leak, drain_polkit_helper Reentrancy Bug, & Premature Input Activation During fprintd
Location: src/waykey/waykeyd.c:155-170, 348-417, 695-704, 746-750, 1989-1994, src/waykey/waykey_ui.c:816-825
Root Cause:
Zombie leak: stop_polkit_helper() calls kill(d->helper_pid, SIGTERM) (which fails with EPERM because polkit-agent-helper-1 is setuid root), immediately calls waitpid(..., WNOHANG) once (returning 0 before the helper finishes exiting on stdin EOF), and sets d->helper_pid = 0. Because main() (waykeyd.c:1989) only calls waitpid when d.helper_pid > 0, every cancel, FAILURE retry, or Tab identity switch leaks a <defunct> zombie process.
Reentrancy bug: In drain_polkit_helper() (waykeyd.c:395-397), when handle_helper_line processes SUCCESS or max-retry FAILURE, activate_next_prompt(d) immediately activates the next queued Polkit prompt (d->has_active = true, new d->helper_out_fd >= 0). Line 397 (if (!d->has_active || d->helper_out_fd < 0) return;) then fails to return, corrupting the new helper's line buffer with trailing bytes from the old helper and reading from the new fd mid-loop.
fprintd / retry UI state: waykey_ui_set_error() (waykey_ui.c:822) unconditionally forces waiting_input = true. When pam_fprintd emits PAM_ERROR_MSG Failed to match fingerprint (while still waiting for another finger scan) or when FAILURE restarts polkit-agent-helper-1 (waykeyd.c:370-374), the password field becomes prematurely editable before PAM_PROMPT_ECHO_OFF.
unix-process Polkit subject: Fallback registration (waykeyd.c:695-704) omits "start-time" (t), and unregister_polkit_agent (waykeyd.c:747-750) sends an empty {} dict.
Concrete Fix:
Reap children in main() via while ((p = waitpid(-1, &st, WNOHANG)) > 0) { if (p == d.helper_pid) d.helper_pid = 0; }.
Snapshot uint64_t gen (or pid_t orig_pid = d->helper_pid) in drain_polkit_helper and immediately return if d->helper_pid != orig_pid || !d->has_active.
Do not set waiting_input = true inside waykey_ui_set_error for Polkit mode (let PAM_PROMPT_ECHO_OFF/ON control waiting_input; keep waiting_input = true only for Keyring mode).
11. Untrusted .mkr Header KDF Cost DoS, Signed int Overflow, & KDF Downgrade Fallthrough
Location: src/waykey/waykey_vault.c:129-177, 717-742
Root Cause: waykey_vault_unlock feeds unauthenticated header parameters (kdf_id, mem_kib, iters, lanes) into derive_master_key before AEAD verification. A tampered .mkr file can set mem_kib = 0xFFFFFFFF (4 TiB allocation attempt), iters = 0x7FFFFFFF (hours-long CPU hang), iters >= 0x80000000 (negative (int)pbkdf_iters UB on line 168), or an unknown kdf_id (e.g. 99) which under WAYKEY_USE_OPENSSL silently falls through to PBKDF2 instead of failing.
Concrete Fix: Strictly allowlist *kdf_id (0, WK_KDF_ARGON2ID, WK_KDF_PBKDF2) and enforce strict parameter bounds before KDF execution (mem_kib in 8192..524288, Argon2 iters in 1..32, lanes in 1..16, PBKDF2 iters in 10000..5000000).
12. msandbox Detection Bypass, Symlink TOCTOU in Directory Helpers, & Missing Polkit Caller PID
Location: src/waykey/waykey_common.c:55-76, 103-122, 214-263, src/common/mwm_sandbox_policy.c:86-98, src/waykey/waykeyd.c:496-498, 572-576, 604-606
Root Cause:
waykey_is_pid_sandboxed() (waykey_common.c:246-247) only reads the first 4095 bytes of /proc/<pid>/environ. If msandbox runs in Landlock-only mode (msandbox.c:465-486 when net_enabled and userns unshare fails), an environment >4 KiB (or process stack scrubbing of environ) bypasses waykey_is_pid_sandboxed().
mwm_sandbox_is_forbidden_host_path() (mwm_sandbox_policy.c:86-98) blocks /.local/share/keyrings but omits /.local/share/modernwm and /waykey.
waykey_ensure_private_dir() (waykey_common.c:55-76) and mkdir_p_private() (waykey_common.c:103-122) perform lstat() followed by path-based chmod()/chown() (TOCTOU symlink race; and when geteuid() == 0 on an existing dir at line 60, skips ownership enforcement and chmods arbitrary owner's dir). mkdir_p_private also creates parent dirs (~/.local/share/modernwm) with mode 0755 instead of 0700.
polkit_begin_authentication (waykeyd.c:496) looks for "polkit.subject-pid" in details, which upstream polkitd does not populate by default—leaving caller_pid == 0 (Caller: polkitd (PID 0) and sandboxed = false) on most real Fedora Polkit prompts.
Concrete Fix:
Read /proc/<pid>/environ in a loop up to 64 KiB and also check PR_GET_NO_NEW_PRIVS (NoNewPrivs: 1 in /proc/<pid>/status) or Landlock/mountinfo markers; add "/.local/share/modernwm" and "/waykey" to k_forbidden_fragments.
Replace path-based lstat+chmod+chown with open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) + fstat + fchown + fchmod(fd, 0700), and use 0700 for intermediate private dirs.
In polkit_begin_authentication, inspect polkit.exec.path / command_line in details and avoid displaying Caller: polkitd (PID 0) when caller_pid == 0.
P2 — Medium / Low Bugs (IPC DoS, Memory Hygiene, CLI, mlock, Session & RPM Packaging)
13. Control Socket Slowloris Freeze of Single-Threaded waykeyd
Location: src/waykey/waykey_common.c:265-312, src/waykey/waykeyd.c:2044
Root Cause: accept4 omits SOCK_NONBLOCK, and waykey_read_all_fd / waykey_write_all_fd pass the full timeout_ms (2000 ms) to poll() on every loop iteration. A local client trickling 1 byte per second stalls single-threaded waykeyd (freezing Polkit, Secret Service, and Wayland UI) for minutes/hours.
Concrete Fix: Pass SOCK_NONBLOCK to accept4 and enforce a single monotonic deadline (clock_gettime(CLOCK_MONOTONIC)) across the entire waykey_read_all_fd / waykey_write_all_fd call.
14. Plaintext Heap Residue (realloc), Missing mlock()/explicit_bzero(), & Ignored waykey_vault_save() Errors
Location: src/waykey/waykey_vault.c:325-336, 444-455, 917-946, src/waykey/waykey_common.c:24-30, 383
Root Cause:
wkbuf_grow() uses realloc() while serializing plaintext secrets, leaving unzeroized plaintext copies in freed heap chunks.
Unlocked WaykeyItem.secret buffers and waykey_ctrl_request response buffers (waykey get) are not mlock()'d; waykey_secure_zero() lacks explicit_bzero() / compiler memory barrier (__asm__ __volatile__("" ::: "memory")).
waykey_vault_put_item() (waykey_vault.c:945) ignores waykey_vault_save(v) failure ((void)), returning a non-zero item ID when disk write fails—silently losing newly saved credentials on next lock/logout—and does not check wk_dupstr() for NULL.
Concrete Fix: Replace realloc in wkbuf_grow with malloc + memcpy + waykey_secure_zero + free; mlock item secrets and IPC response buffers; use explicit_bzero / barrier in waykey_secure_zero; roll back and return 0 if waykey_vault_save(v) or wk_dupstr fails in waykey_vault_put_item.
15. waykey import-gnome Architectural Deadlock & Locked-Source Silent Failure
Location: src/waykey/waykey_cli.c:504-514, 568-658, src/waykey/waykeyd.c:1765-1767, 1873-1883
Root Cause: cmd_import_gnome() refuses to run when waykeyd owns org.freedesktop.secrets and instructs the user to stop waykeyd or run waykeyd holding only its control socket—but stopping waykeyd breaks send_ctrl_set_item(), and waykeyd has no --no-secrets-bus / release-bus command! It also never calls Service.Unlock if the source GNOME collection is locked (silently skipping all items) and overwrites imported content_type with "text/plain".
Concrete Fix: Either add a --bus-name <unique_or_alt_name> option / temporary D-Bus name release control op on waykeyd (so gnome-keyring-daemon can own org.freedesktop.secrets while waykeyd listens on control.sock), call Service.Unlock on col_path if Collection.Locked == true, and preserve content_type in WAYKEY_CTRL_SET.
16. RPM Spec Never Wires pam_waykey.so into PAM + install.sh Uninstall Leak + Password Change Desync
Location: packaging/fedora/modernwm.spec:163-169, packaging/install.sh:284-294, 418-450, src/waykey/pam_waykey.c:237-256, src/waykey/waykey_cli.c:175-207
Root Cause:
modernwm.spec %post never configures /etc/pam.d/{gdm-password,sddm,login,greetd}, so RPM installations never auto-unlock at login.
install.sh --clean-only deletes /usr/lib64/security/pam_waykey.so without removing injected pam_waykey.so lines from /etc/pam.d/* (and %preun in modernwm.spec is absent).
pam_sm_chauthtok ignores PAM_OLDAUTHTOK (so WAYKEY_CTRL_PASSWD fails whenever the vault is locked during passwd), password optional pam_waykey.so is never added to PAM stacks, and waykey passwd CLI (waykey_cli.c:175) changes the vault password without verifying the current password first.
Concrete Fix: Add idempotent PAM registration + %preun / clean_previous_install cleanup in both modernwm.spec and install.sh (including -password optional pam_waykey.so), unlock with PAM_OLDAUTHTOK before re-keying in pam_sm_chauthtok (or directly re-key .mkr if waykeyd isn't running), and verify current password in waykey passwd.
17. mlock Double Argon2id Unlock, Ignored [session] Config Knobs, & Session Exit Leak
Location: src/mlock/mlock.c:484, 493-495, packaging/pam/mlock:3,5, packaging/bin/modernwm-session:95-107, packaging/bin/modernwm:605-617, src/compositor/mwm_session.c:1038-1052
Root Cause:
mlock's PAM worker calls pam_setcred(PAM_REFRESH_CRED) (triggering pam_waykey.so unlock even when keyring_lock_with_mlock = false) and then calls waykey_ctrl_unlock() a second time on line 494 (running Argon2id twice on every unlock). Also MLOCK_PW_CAP is 256 vs WAYKEY_MAX_PASS_LEN 1024.
modernwm-session and modernwm unconditionally start waykeyd --daemon without checking polkit_agent / secret_service in modernwm.config.
cleanup_ecosystem_session() (mwm_session.c:1045) does not lock or stop waykeyd when waykeyd was started outside server->polkit_agent_pid.
Concrete Fix: Remove pam_waykey.so from /etc/pam.d/mlock (let mlock.c:493 alone gate waykey_ctrl_lock/waykey_ctrl_unlock on cfg.keyring_lock_with_mlock), raise MLOCK_PW_CAP to 1025, honor [session] config settings in modernwm/modernwm-session, and lock/clean up waykeyd on session teardown.
18. Remaining Protocol, UI & Parser Edge Cases
src/waykey/waykeyd.c:995, 1089, 1188: ss_search_items, col_search_items, and ss_get_secrets cap results/inputs at 256 on the stack despite WAYKEY_VAULT_MAX_ITEMS = 4096. Allocate dynamically up to v->n_items.
src/waykey/waykeyd.c:1112-1115: ss_get_secrets ignores append_secret_struct() failure after opening 'e' container, corrupting the D-Bus reply message. Encrypt before opening the dict entry container.
src/waykey/waykeyd.c:954-968, 1235: Duplicate "org.freedesktop.Secret.Item.Attributes" keys in CreateItem overwrite attrs[] (*n_out = 0) without freeing prior strdups. Free existing attrs before re-reading and on error paths.
src/waykey/waykeyd.c:1617-1630: WAYKEY_CTRL_UNLOCK skips the collection name in the request frame and always unlocks login. Validate that the requested collection is "login" (or support named collections).
src/waykey/waykey_ui.c:391, 519, 838-868:
waykeyd polls wl_display_get_fd without flushing/dispatching pending Wayland events before poll(), and waykey_ui_dispatch omits wl_display_cancel_read if flush fails.
pending_event is a single scalar; IDENTITY_CHANGED / CANCEL should also zero submitted_secret (submitted_len = 0).
Single wl_buffer is overwritten in-place without waiting for wl_buffer.release, and modernwm.config palette presets (implementation_plan(1).md line 62) are hardcoded rather than loaded.
src/waykey/waykey_policy.c:134-146: jp_parse_string rejects valid RFC 8259 \uXXXX JSON escapes; waykey_common.c:166,172,178 omits /usr/local/share/modernwm/waykey-policy.json and truncation checks on out.
