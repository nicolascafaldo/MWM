# TESTS Module Audit (`tests/`)

Scope: `tests/test_modernwm.c`, `tests/run_mutation_tests.py` (audit only — no code modified).

## High

- **`tests/test_modernwm.c:197-202`, `212-220`, `471-478`, `2410-2416`** — Unbounded stack-buffer writes when `TMPDIR` is long:
  1. `long_comp[512]` (`197-201`) writes 300 bytes at `long_comp + lc_n` without checking `lc_n + 300 < sizeof(long_comp)`.
  2. `deep_dir[1024]` (`212-219`) appends `4 * 201 = 804` bytes to `tmp_root` without checking `cur + 201 < sizeof(deep_dir)`.
  3. `ldir1[300]` and `ldir2[500]` (`471-478`) append 180 bytes each without checking remaining buffer capacity.
  4. `cur_deep[768]` (`2410-2424`) appends 34 `"/d"` levels; if any `mkdir()` fails or truncates, the bottom-up cleanup loop (`d = 34` down to `0`) runs `rmdir()` past `deep_vault` into parent directories.
  - **Fix:** Check remaining buffer space before every `memset`/`snprintf` append (or size buffers from `PATH_MAX` and guard `tmp_root` length), and track actual created depth `created` for the `rmdir()` cleanup loop.
- **`tests/test_modernwm.c:55-60`, `2682-2690`** — `cleanup_tmp_root()` only deletes paths starting with `"/tmp/"` (`strncmp(path, "/tmp/", 5) != 0`), whereas `main()` honors any absolute `TMPDIR` (e.g. `/var/tmp` or custom CI paths). When `TMPDIR` is outside `/tmp/`, `cleanup_tmp_root()` silently leaks the entire test directory tree.
  - **Fix:** Match against the resolved `tmp_base` prefix (plus the `"modernwm-test-"` marker) instead of hardcoding `"/tmp/"`.

## Medium

- **`tests/test_modernwm.c:244-319`, `494-542`** — `test_paths_and_xdg()` and `test_wallpaper_modes_and_scan()` mutate `HOME`, `XDG_CONFIG_HOME`, and `XDG_STATE_HOME` via `setenv()`/`unsetenv()` without saving/restoring them (leaving `HOME=""` at line `539`), leaking mutated environment state into later tests.
  - **Fix:** Save and restore `HOME`, `XDG_CONFIG_HOME`, and `XDG_STATE_HOME` around both tests (as `test_mutation_hardening_edges()` already does at lines `2255-2260`, `2426-2427`).
- **`tests/test_modernwm.c:32-38`** — `rm_tree_fd()` returns immediately when `depth > 16` (`33`) without calling `close(dirfd)`, leaking the open directory descriptor.
  - **Fix:** Call `if (dirfd >= 0) close(dirfd);` when `depth > 16`.
- **`tests/test_modernwm.c:1767-1771`** — Hardcodes `mwm_mpris_send(...) == MWM_ERR_UNSUPPORTED`, which only holds when compiled without `MODERNWM_HAS_SYSTEMD`; building the test suite with `-DMODERNWM_HAS_SYSTEMD` causes false failures.
  - **Fix:** Guard the `MWM_ERR_UNSUPPORTED` assertion with `#ifndef MODERNWM_HAS_SYSTEMD` (or accept `MWM_ERR_IO`/`MWM_ERR_NOT_FOUND`/`MWM_OK` when `libsystemd` is enabled, as done at line `2433`).
- **`tests/run_mutation_tests.py:42-51`** — `TARGETS` mutates only `src/common/*.c` and omits `src/waykey/{waykey_common.c,waykey_policy.c,waykey_vault.c}` even though those three files are already compiled into `ALL_CORE_SRCS` (`37-39`) and covered by `test_modernwm.c`.
  - **Fix:** Include the `src/waykey/` core files in `TARGETS` (or document/add a flag to run waykey mutation testing).
- **`tests/run_mutation_tests.py:202-212`** — Mutation generator blind spots & false surviving mutants:
  1. `code_part = line.split("/*", 1)[0]` (`202`) does not strip `//` comments, so operators inside `//` comments can be mutated into equivalent surviving mutants.
  2. `code_part.find(needle)` (`206`) only mutates the *first* match of `needle` per line, skipping second/subsequent operators in compound boolean/relational expressions (`a && b && c`).
  - **Fix:** Strip `//` comments before scanning and iterate all non-string occurrences of `needle` on each line.
- **`tests/run_mutation_tests.py:261`, `279-300`, `383-401`** — `_run_bounded()` discards `stderr` (`stdout, _ = proc.communicate()`), so when baseline compilation or linking fails (`384-401`), the actual GCC error diagnostic is hidden.
  - **Fix:** Return `stderr` on non-zero exit codes and print it when baseline compile/link fails.

## Low / Warnings / Hygiene

- **`tests/test_modernwm.c:1267`** — Relies on `kb.valid` remaining `false` from the prior failing `mwm_keybind_parse("Mod+F", &kb)` call at line `1255` instead of explicitly setting `kb.valid = false` before testing `mwm_keybind_format()`.
- **`tests/test_modernwm.c:2677`** — `strtol(env_to, NULL, 10)` ignores `endptr`, silently accepting trailing garbage in `MWM_TEST_TIMEOUT_SEC`.
- **`tests/run_mutation_tests.py:263-273`** — On `TimeoutExpired`, `proc.stdout`/`proc.stderr` are closed after `proc.wait()` rather than via `proc.communicate()`, which works after `SIGKILL` but is less idiomatic than calling `proc.communicate()` after `killpg()`.
