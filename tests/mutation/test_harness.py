#!/usr/bin/env python3
"""Self-audit & adversarial test suite for the clean-room mutation harness.

Verifies every hang, flake, and failure vector:
- C11 lexer forward-progress guarantee on malformed/unterminated tokens
- Context filtering: comments, strings, #define, sizeof, case labels, pointer */casts/decls
- Preprocessor #ifdef active-line filtering (`gcc -E`)
- Trivial Compiler Equivalence (TCE) via deterministic .o hashing
- Infinite loops (while(1)) killed cleanly within watchdog timeout
- Orphaned forked children holding inherited stdout/stderr FDs open
- Massive stderr output flood loops (zero pipe deadlock, zero disk flood)
- Read-only/chmod-000 directories and files cleaned up cleanly
- Signal crashes (SIGSEGV), ASan/UBSan exit codes, and silent exit(0) handling
- Short TMPDIR compliance with Linux 108-byte sockaddr_un.sun_path limit
"""

from __future__ import annotations

import os
import stat
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

_REPO_ROOT = Path(__file__).resolve().parents[2]
if str(_REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT))

from tests.mutation.builder import build_and_verify_baseline, build_mutant_binary, get_active_lines  # noqa: E402
from tests.mutation.c_lexer import tokenize_c  # noqa: E402
from tests.mutation.config import (  # noqa: E402
    ASAN_EXIT_CODE,
    REPO_ROOT,
    TARGET_MODULES,
    UBSAN_EXIT_CODE,
    detect_toolchain,
    get_short_temp_base,
)
from tests.mutation.operators import generate_mutants  # noqa: E402
from tests.mutation.runner import (  # noqa: E402
    MutantStatus,
    ProcessTracker,
    build_clean_test_env,
    classify_test_outcome,
    rmtree_force,
    run_command_isolated,
)


class TestCLexerAndOperators(unittest.TestCase):
    def test_lexer_never_hangs_on_malformed_inputs(self) -> None:
        adversarial = [
            "/* unterminated comment",
            '"unterminated string \\',
            "'unterminated char \\",
            "#define FOO \\\n  1 + 2 \\\n",
            "@@@$$$```",
            "",
            "// comment with splice \\\nstill comment",
        ]
        for sample in adversarial:
            toks = tokenize_c(sample)
            self.assertEqual("".join(t.text for t in toks), sample)

    def test_skips_comments_strings_preproc_sizeof_case_and_pointers(self) -> None:
        code = r"""
#include <stdio.h>
#define MAX_X (10 + 20)
/* a < b && c == d */
static const int k_tbl[2] = { 1 + 2, 3 * 4 };
struct Foo { int a; };

int demo(const char *ptr, struct Foo *f, size_t n, int *out) {
  const char *s = "a < b && true";
  struct dirent *de = NULL;
  sd_bus *bus = NULL;
  if (out) *out = 1;
  size_t sz = sizeof(int *) + sizeof(n + 1);
  int *p = (int *)ptr;
  switch (n) {
    case 1 + 1:
      return 0;
    default:
      break;
  }
  if (n > 0 && !f) {
    int y = (int)n * 2;
    return y > 1 ? 1 : -1;
  }
  return (int)sz + (p != NULL) + (de != NULL) + (bus != NULL);
}
"""
        muts = generate_mutants("src/demo.c", code)
        s1_start = code.find("sizeof(int *)")
        s1_end = s1_start + len("sizeof(int *)")
        s2_start = code.find("sizeof(n + 1)")
        s2_end = s2_start + len("sizeof(n + 1)")

        for m in muts:
            self.assertNotEqual(m.apply(code), code)
            self.assertNotIn("#include", m.line_text)
            self.assertNotIn("#define", m.line_text)
            self.assertNotIn("k_tbl", m.line_text)
            self.assertNotIn('const char *s =', m.line_text)
            self.assertNotIn("case 1 + 1", m.line_text)
            self.assertFalse(m.start > s1_start and m.end < s1_end, f"Mutated inside sizeof: {m}")
            self.assertFalse(m.start > s2_start and m.end < s2_end, f"Mutated inside sizeof: {m}")
            if m.operator == "AOR" and m.original == "*":
                self.assertNotIn("struct dirent *de", m.line_text)
                self.assertNotIn("sd_bus *bus", m.line_text)
                self.assertNotIn("if (out) *out = 1", m.line_text)
                self.assertNotIn("(int *)ptr", m.line_text)

        ops_found = {m.operator for m in muts}
        self.assertTrue({"ROR", "LCR", "AOR", "NEG", "RET"}.issubset(ops_found))

    def test_ifdef_active_line_filtering_skips_dead_mpris_systemd_code(self) -> None:
        tc = detect_toolchain(use_sanitizers=False)
        rel = "src/common/mwm_mpris.c"
        src = (REPO_ROOT / rel).read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory(prefix="mmi", dir=get_short_temp_base()) as d:
            active = get_active_lines(tc, rel, Path(d))
            self.assertIsNotNone(active)
            raw = generate_mutants(rel, src)
            filtered = generate_mutants(rel, src, active_lines=active)
            self.assertLess(len(filtered), len(raw))
            self.assertGreater(len(filtered), 10)

    def test_all_project_modules_generate_valid_slices(self) -> None:
        for rel in TARGET_MODULES:
            src = (REPO_ROOT / rel).read_text(encoding="utf-8")
            muts = generate_mutants(rel, src)
            self.assertGreater(len(muts), 0, f"Expected mutants for {rel}")
            for m in muts:
                self.assertEqual(src[m.start : m.end], m.original)
                self.assertNotEqual(m.original, m.replacement)


class TestHangAndFailureIsolation(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp(prefix="mma", dir=get_short_temp_base()))
        self.tracker = ProcessTracker()
        self.tc = detect_toolchain(use_sanitizers=False)

    def tearDown(self) -> None:
        self.tracker.kill_all()
        rmtree_force(self.tmp)

    def _compile_c(self, name: str, code: str) -> Path:
        c_path = self.tmp / f"{name}.c"
        bin_path = self.tmp / name
        c_path.write_text(code, encoding="utf-8")
        res = subprocess.run(
            [self.tc.cc, "-std=c11", "-O1", str(c_path), "-o", str(bin_path)],
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(res.returncode, 0, res.stderr)
        return bin_path

    def test_infinite_loop_killed_promptly(self) -> None:
        b = self._compile_c("inf", "int main(void){ for(;;){} }")
        t0 = time.monotonic()
        out = run_command_isolated(
            [str(b)],
            timeout=1.0,
            stdout_path=self.tmp / "inf.out",
            stderr_path=None,
            tracker=self.tracker,
        )
        self.assertEqual(classify_test_outcome(out), MutantStatus.KILLED_TIMEOUT)
        self.assertLess(time.monotonic() - t0, 2.5)

    def test_forked_orphan_holding_stdout_does_not_hang_and_is_killed(self) -> None:
        pid_file = self.tmp / "child.pid"
        code = f"""
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <sys/types.h>
#include <unistd.h>
int main(void) {{
  pid_t p = fork();
  if (p == 0) {{
    sleep(30);
    return 0;
  }}
  FILE *f = fopen("{pid_file}", "w");
  if (f) {{ fprintf(f, "%ld\\n", (long)p); fclose(f); }}
  return 1;
}}
"""
        b = self._compile_c("orphan", code)
        t0 = time.monotonic()
        out = run_command_isolated(
            [str(b)],
            timeout=2.0,
            stdout_path=self.tmp / "orphan.out",
            stderr_path=None,
            tracker=self.tracker,
        )
        self.assertLess(time.monotonic() - t0, 2.0, "Runner hung waiting on orphaned child!")
        self.assertEqual(classify_test_outcome(out), MutantStatus.KILLED_ASSERT)
        self.assertTrue(pid_file.exists())
        child_pid = int(pid_file.read_text().strip())
        time.sleep(0.05)
        with self.assertRaises(ProcessLookupError):
            os.kill(child_pid, 0)

    def test_output_flood_does_not_deadlock(self) -> None:
        code = """
#include <stdio.h>
int main(void) {
  for (;;) {
    fputs("FAIL: simulated runaway error spam line\\n", stderr);
  }
}
"""
        b = self._compile_c("flood", code)
        t0 = time.monotonic()
        out = run_command_isolated(
            [str(b)],
            timeout=1.0,
            stdout_path=self.tmp / "flood.out",
            stderr_path=None,
            tracker=self.tracker,
        )
        self.assertEqual(classify_test_outcome(out), MutantStatus.KILLED_TIMEOUT)
        self.assertLess(time.monotonic() - t0, 2.5)

    def test_segfault_and_exit_classifications(self) -> None:
        b_seg = self._compile_c("segv", "#include <signal.h>\nint main(void){ raise(SIGSEGV); return 0; }\n")
        self.assertEqual(
            classify_test_outcome(run_command_isolated([str(b_seg)], timeout=2.0, stdout_path=self.tmp / "s.out")),
            MutantStatus.KILLED_SIGNAL,
        )

        b_silent = self._compile_c("silent0", "int main(void){ return 0; }\n")
        self.assertEqual(
            classify_test_outcome(run_command_isolated([str(b_silent)], timeout=2.0, stdout_path=self.tmp / "z.out")),
            MutantStatus.KILLED_ASSERT,
        )

        b_pass = self._compile_c(
            "pass0",
            '#include <stdio.h>\nint main(void){ puts("[modernwm-test] PASS: 1 assertions passed"); return 0; }\n',
        )
        self.assertEqual(
            classify_test_outcome(run_command_isolated([str(b_pass)], timeout=2.0, stdout_path=self.tmp / "p.out")),
            MutantStatus.SURVIVED,
        )

        b_asan = self._compile_c("asan_rc", f"int main(void){{ return {ASAN_EXIT_CODE}; }}")
        self.assertEqual(
            classify_test_outcome(run_command_isolated([str(b_asan)], timeout=2.0, stdout_path=self.tmp / "a.out")),
            MutantStatus.KILLED_ASAN,
        )

        b_ubsan = self._compile_c("ubsan_rc", f"int main(void){{ return {UBSAN_EXIT_CODE}; }}")
        self.assertEqual(
            classify_test_outcome(run_command_isolated([str(b_ubsan)], timeout=2.0, stdout_path=self.tmp / "u.out")),
            MutantStatus.KILLED_UBSAN,
        )

    def test_tce_detects_compiler_equivalent_mutant(self) -> None:
        baseline = build_and_verify_baseline(self.tc, self.tmp, jobs=2, tracker=self.tracker)
        rel = "src/common/mwm_backlight.c"
        src = (REPO_ROOT / rel).read_text(encoding="utf-8")
        muts = generate_mutants(rel, src, enabled_operators=["ROR"])
        target = next(
            m for m in muts if "if (pct < 1) pct = 1;" in m.line_text and m.replacement == "<="
        )
        wdir = self.tmp / "w_tce"
        wdir.mkdir()
        bres = build_mutant_binary(self.tc, baseline, target, src, wdir, tracker=self.tracker)
        self.assertTrue(bres.equivalent, "Expected TCE to classify `pct < 1` -> `pct <= 1` as EQUIVALENT")
        self.assertIsNone(bres.binary_path)

    def test_rmtree_force_cleans_chmod_000_trees(self) -> None:
        locked_dir = self.tmp / "locked_dir"
        locked_dir.mkdir()
        locked_file = locked_dir / "secret"
        locked_file.write_text("data", encoding="utf-8")
        os.chmod(locked_file, 0)
        os.chmod(locked_dir, stat.S_IRUSR)
        rmtree_force(locked_dir)
        self.assertFalse(locked_dir.exists())

    def test_short_tmpdir_fits_unix_sun_path(self) -> None:
        env = build_clean_test_env(private_tmpdir=self.tmp / "t0", c_timeout_sec=3)
        worst_sock = f"{env['TMPDIR']}/modernwm-test-XXXXXX/modernwm-ipc-test.sock"
        self.assertLess(len(worst_sock), 108, f"Socket path too long for sun_path: {worst_sock}")


if __name__ == "__main__":
    unittest.main(verbosity=2)
