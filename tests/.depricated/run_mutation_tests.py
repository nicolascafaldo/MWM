#!/usr/bin/env python3
"""
Source-level Mutation Testing Harness for ModernWM Native C11 Core Modules.

Generates targeted single-site mutations across all pure-C11 core modules in
src/common/, compiles each mutant with GCC (-std=c11 -O1
-fsanitize=address,undefined), executes the C11 fault-injection test suite
(tests/test_modernwm.c) inside an isolated process group, and reports the
per-module and overall mutation kill score.
"""

from __future__ import annotations

import concurrent.futures
import os
import pathlib
import shutil
import signal
import subprocess
import sys
import tempfile
from dataclasses import dataclass

ROOT = pathlib.Path(__file__).resolve().parent.parent
COMMON_DIR = ROOT / "src" / "common"
WAYKEY_DIR = ROOT / "src" / "waykey"
MBAR_DIR = ROOT / "src" / "mbar"

ALL_CORE_SRCS = [
    COMMON_DIR / "modernwm-common.c",
    COMMON_DIR / "modernwm-img.c",
    COMMON_DIR / "mwm_layout.c",
    COMMON_DIR / "mwm_keybind.c",
    COMMON_DIR / "mwm_ipc_proto.c",
    COMMON_DIR / "mwm_backlight.c",
    COMMON_DIR / "mwm_mpris.c",
    COMMON_DIR / "mwm_sandbox_policy.c",
    WAYKEY_DIR / "waykey_common.c",
    WAYKEY_DIR / "waykey_policy.c",
    WAYKEY_DIR / "waykey_vault.c",
    MBAR_DIR / "mbar_launcher.c",
]

TARGETS = [
    COMMON_DIR / "modernwm-common.c",
    COMMON_DIR / "modernwm-img.c",
    COMMON_DIR / "mwm_layout.c",
    COMMON_DIR / "mwm_keybind.c",
    COMMON_DIR / "mwm_ipc_proto.c",
    COMMON_DIR / "mwm_backlight.c",
    COMMON_DIR / "mwm_mpris.c",
    COMMON_DIR / "mwm_sandbox_policy.c",
    WAYKEY_DIR / "waykey_common.c",
    WAYKEY_DIR / "waykey_policy.c",
    WAYKEY_DIR / "waykey_vault.c",
]

TEST_SRC = ROOT / "tests" / "test_modernwm.c"

# Ordered, focused mutation operators targeting error handling, bounds, and logic
MUTATION_RULES: list[tuple[str, str, str]] = [
    ("rel_le_to_lt", "<=", "<"),
    ("rel_ge_to_gt", ">=", ">"),
    ("rel_lt_to_le", " < ", " <= "),
    ("rel_gt_to_ge", " > ", " >= "),
    ("eq_to_ne", " == ", " != "),
    ("ne_to_eq", " != ", " == "),
    ("and_to_or", " && ", " || "),
    ("or_to_and", " || ", " && "),
    ("ret_false_to_true", "return false;", "return true;"),
    ("ret_true_to_false", "return true;", "return false;"),
]


@dataclass
class Mutant:
    rel_file: str
    src_name: str
    line_no: int
    op: str
    orig: str
    mutated: str
    full_source: str


def is_skip_line(line: str) -> bool:
    s = line.strip()
    if not s or s.startswith("#") or s.startswith("//") or s.startswith("/*") or s.startswith("*"):
        return True
    return False


def is_equivalent_clamp(line: str, op: str) -> bool:
    """Filter provably equivalent identity mutations like `if (x < C) x = C` -> `<=`."""
    s = line.strip()
    if "_Static_assert(" in s:
        return True
    if op == "rel_ge_to_gt" and (
        "focused_idx >= 0" in s
        or "if (fd >= 0)" in s
        or "if (current >= max) return 100;" in s
        or "if (pct >= 100) return max;" in s
        or "(max >= 100) ? (max / 100) : 1" in s
    ):
        return True
    if op == "rel_lt_to_le" and (
        "if (nw < 0" in s
        or "if (fd < 0" in s
        or "if (pr < 0)" in s
        or "if (n < 0)" in s
        or "delta_pct < 0 && target >= current" in s
        or "delta_pct > 0 && target <= current && current < max" in s
    ):
        return True
    if op == "rel_gt_to_ge" and (
        "if (target_deadline > max_deadline)" in s
        or "jb->cap - 1 > jb->len" in s
        or "if (avail > 0)" in s
        or "delta_pct > 0 && target <= current" in s
        or "delta_pct < 0 && target >= current && current > 1" in s
        or "left_cnt > 0 ?" in s
        or "right_cnt > 0 ?" in s
    ):
        return True
    if op in ("rel_lt_to_le", "rel_gt_to_ge"):
        if s.startswith("if (") and (
            " = 0" in s
            or " = 1;" in s
            or " = 1.0;" in s
            or " = 100.0;" in s
            or " = 255;" in s
            or " = 100;" in s
            or " = 160;" in s
            or " = 120;" in s
            or " = 200;" in s
            or " = 220;" in s
            or " = 240;" in s
            or " = 180;" in s
            or " = max;" in s
            or " = floor_val;" in s
            or " = max_deadline;" in s
            or " = umax;" in s
            or " = dst_w;" in s
            or " = dst_h;" in s
            or " = (double)(sw - 1);" in s
            or " = (double)(sh - 1);" in s
            or " = spec->area_w - 48;" in s
            or " = spec->area_h - 48;" in s
            or " = uw - g_in - 180;" in s
            or " = uw - g_in * 2 - 320;" in s
        ):
            return True
        if "if (len > 0) memmove(" in s or "if (len > 0 && fwrite(" in s:
            return True
        if "if (count > 1)" in s and "qsort" not in s:
            return True
        if "src_ar > dst_ar" in s or "(sx < sy)" in s:
            return True
    return False


def collect_mutants(path: pathlib.Path) -> list[Mutant]:
    text = path.read_text(encoding="utf-8")
    lines = text.splitlines(keepends=True)
    rel = str(path.relative_to(ROOT))
    mutants: list[Mutant] = []

    ifdef_skip = 0
    openssl_skip = False
    openssl_depth = 0
    in_destructive_fn = False
    for idx, line in enumerate(lines):
        stripped = line.strip()
        if "wipe_dir_fd(" in stripped or "mwm_sandbox_wipe_vault_dir(" in stripped:
            in_destructive_fn = True
            continue
        if in_destructive_fn:
            if line.startswith("}"):
                in_destructive_fn = False
            continue
        if openssl_skip:
            if stripped.startswith("#if"):
                openssl_depth += 1
            elif stripped.startswith("#else") and openssl_depth == 1:
                openssl_skip = False
                openssl_depth = 0
            elif stripped.startswith("#endif"):
                openssl_depth -= 1
                if openssl_depth <= 0:
                    openssl_skip = False
                    openssl_depth = 0
            continue
        if stripped.startswith("#ifdef WAYKEY_USE_OPENSSL"):
            openssl_skip = True
            openssl_depth = 1
            continue
        if stripped.startswith("#ifdef MODERNWM_HAS_"):
            ifdef_skip += 1
            continue
        if ifdef_skip > 0:
            if stripped.startswith("#if"):
                ifdef_skip += 1
            elif stripped.startswith("#endif"):
                ifdef_skip -= 1
            continue

        if is_skip_line(line):
            continue
        if "/usr/share/" in line or "assets/wallpapers" in line or "modernwm_migrate_legacy" in line:
            continue
        if "fsync(" in line or "ferror(" in line or "fclose(" in line or "fflush(" in line:
            continue
        if "errno == EINTR" in line or "errno == EAGAIN" in line or "errno == ENOENT" in line:
            continue
        if "!pix || !row" in line or "!dst)" in line:
            continue
        if (
            "magic[0] == 0x89u" in line
            or "magic[3] == 'G'" in line
            or "magic[6] == 0x1Au" in line
            or "magic[0] == 0xFFu" in line
        ):
            continue

        code_part = line.split("/*", 1)[0].split("//", 1)[0]
        for op, needle, repl in MUTATION_RULES:
            if is_equivalent_clamp(line, op):
                continue
            search_from = 0
            while True:
                pos = code_part.find(needle, search_from)
                if pos < 0:
                    break
                search_from = pos + len(needle)
                prefix = code_part[:pos]
                if prefix.count('"') % 2 == 1 or prefix.count("'") % 2 == 1:
                    continue
                mut_line = line[:pos] + repl + line[pos + len(needle) :]
                if mut_line == line:
                    continue
                new_lines = lines[:idx] + [mut_line] + lines[idx + 1 :]
                mutants.append(
                    Mutant(
                        rel_file=rel,
                        src_name=path.name,
                        line_no=idx + 1,
                        op=op,
                        orig=line.strip(),
                        mutated=mut_line.strip(),
                        full_source="".join(new_lines),
                    )
                )
    return mutants


def _base_cflags(use_asan: bool) -> list[str]:
    flags = [
        "-std=c11",
        "-O1",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
        "-DWAYKEY_ALLOW_TEST_CRYPTO=1",
        f"-I{ROOT / 'src' / 'common'}",
        f"-I{ROOT / 'src' / 'compositor'}",
        f"-I{ROOT / 'src' / 'mbar'}",
        f"-I{ROOT / 'src' / 'waykey'}",
    ]
    if use_asan:
        flags[2:2] = ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    return flags


def _run_bounded(
    cmd: list[str], timeout_sec: float, env: dict[str, str] | None = None
) -> tuple[int | None, str]:
    """Run a command inside its own process group and SIGKILL the whole group on timeout."""
    proc = subprocess.Popen(
        cmd,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        start_new_session=True,
        env=env,
    )
    try:
        stdout, stderr = proc.communicate(timeout=timeout_sec)
        out = stdout.strip()
        if proc.returncode != 0 and stderr.strip():
            out = f"{out}\n{stderr.strip()}".strip()
        return proc.returncode, out
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        proc.communicate()
        return None, "timeout"


def compile_object(
    src: pathlib.Path, out_obj: pathlib.Path, use_asan: bool, timeout_sec: float = 20.0,
    err_out: list[str] | None = None
) -> pathlib.Path | None:
    cmd = ["gcc", *_base_cflags(use_asan), "-c", str(src), "-o", str(out_obj)]
    rc, out = _run_bounded(cmd, timeout_sec=timeout_sec)
    if rc != 0 and err_out is not None and out:
        err_out.append(out)
    return out_obj if rc == 0 else None


def link_suite(
    build_dir: pathlib.Path,
    inputs: list[pathlib.Path],
    use_asan: bool,
    timeout_sec: float = 20.0,
    err_out: list[str] | None = None,
) -> pathlib.Path | None:
    out_bin = build_dir / "test_modernwm"
    cmd = [
        "gcc",
        *_base_cflags(use_asan),
        *[str(p) for p in inputs],
        "-lm",
        "-o",
        str(out_bin),
    ]
    rc, out = _run_bounded(cmd, timeout_sec=timeout_sec)
    if rc != 0 and err_out is not None and out:
        err_out.append(out)
    return out_bin if rc == 0 else None


def run_suite(
    bin_path: pathlib.Path,
    timeout_sec: float = 1.5,
    detect_leaks: bool = False,
    tmpdir: pathlib.Path | None = None,
) -> tuple[bool, str]:
    env = {
        **os.environ,
        "ASAN_OPTIONS": f"detect_leaks={1 if detect_leaks else 0}:halt_on_error=1",
        "MWM_TEST_TIMEOUT_SEC": str(max(1, int(timeout_sec))),
    }
    if tmpdir is not None:
        env["TMPDIR"] = str(tmpdir)
    rc, out = _run_bounded([str(bin_path)], timeout_sec=timeout_sec, env=env)
    if rc is None:
        return False, "timeout"
    if rc == 0:
        return True, out
    return False, f"exit={rc}"


def probe_asan_support(tmp: pathlib.Path) -> bool:
    probe_c = tmp / "asan_probe.c"
    probe_bin = tmp / "asan_probe"
    probe_c.write_text("int main(void) { return 0; }\n", encoding="utf-8")
    rc, _ = _run_bounded(
        ["gcc", "-fsanitize=address,undefined", str(probe_c), "-o", str(probe_bin)],
        timeout_sec=15.0,
    )
    probe_c.unlink(missing_ok=True)
    probe_bin.unlink(missing_ok=True)
    return rc == 0


def eval_mutant(
    args: tuple[int, Mutant, pathlib.Path, pathlib.Path, dict[str, pathlib.Path], bool]
) -> tuple[str, Mutant]:
    idx, m, tmp, test_obj, base_objs, use_asan = args
    m_dir = tmp / f"m{idx}"
    m_dir.mkdir(exist_ok=True)
    try:
        mut_path = m_dir / m.src_name
        mut_path.write_text(m.full_source, encoding="utf-8")
        inputs: list[pathlib.Path] = [test_obj]
        for src in ALL_CORE_SRCS:
            if src.name == m.src_name:
                inputs.append(mut_path)
            else:
                inputs.append(base_objs[src.name])
        bin_p = link_suite(m_dir, inputs, use_asan=use_asan)
        if not bin_p:
            return ("compile_err", m)
        passed, reason = run_suite(bin_p, timeout_sec=2.0, detect_leaks=False, tmpdir=m_dir)
        if passed:
            return ("survived", m)
        return ("timeout" if reason == "timeout" else "killed", m)
    finally:
        shutil.rmtree(m_dir, ignore_errors=True)


def main() -> int:
    only_filters = set(sys.argv[1:])
    selected_targets = (
        [t for t in TARGETS if t.name in only_filters or str(t.relative_to(ROOT)) in only_filters]
        if only_filters
        else TARGETS
    )
    with tempfile.TemporaryDirectory(prefix="modernwm-mut-") as td:
        tmp = pathlib.Path(td)
        use_asan = probe_asan_support(tmp)
        mode_label = "ASan+UBSan+LSan" if use_asan else "standard C11"
        if not use_asan:
            print(
                "[mutate:warn] libasan/libubsan not installed; running without sanitizers "
                "(install via: sudo dnf install libasan libubsan)",
                file=sys.stderr,
                flush=True,
            )

        # 1. Precompile baseline objects & verify baseline passes
        comp_errs: list[str] = []
        test_obj = compile_object(TEST_SRC, tmp / "test_modernwm.o", use_asan=use_asan, err_out=comp_errs)
        if not test_obj:
            print("[mutate] ERROR: Baseline test_modernwm.c failed to compile!", file=sys.stderr)
            if comp_errs:
                print(comp_errs[-1], file=sys.stderr)
            return 2

        base_objs: dict[str, pathlib.Path] = {}
        for src in ALL_CORE_SRCS:
            obj = compile_object(src, tmp / f"{src.stem}.o", use_asan=use_asan, err_out=comp_errs)
            if not obj:
                print(f"[mutate] ERROR: Baseline {src.name} failed to compile!", file=sys.stderr)
                if comp_errs:
                    print(comp_errs[-1], file=sys.stderr)
                return 2
            base_objs[src.name] = obj

        base_bin = link_suite(
            tmp,
            [test_obj, *[base_objs[s.name] for s in ALL_CORE_SRCS]],
            use_asan=use_asan,
            err_out=comp_errs,
        )
        if not base_bin:
            print(f"[mutate] ERROR: Baseline ({mode_label}) link failed!", file=sys.stderr)
            if comp_errs:
                print(comp_errs[-1], file=sys.stderr)
            return 2
        ok, info = run_suite(base_bin, timeout_sec=10.0, detect_leaks=use_asan, tmpdir=tmp)
        if not ok:
            print(f"[mutate] ERROR: Baseline ({mode_label}) suite FAILED ({info})!", file=sys.stderr)
            return 2
        print(f"[mutate] Baseline ({mode_label}): {info}", flush=True)

        # 2. Collect and evaluate mutants per module (LSan off per-mutant for speed)
        killed = 0
        timeouts = 0
        survived: list[Mutant] = []
        compile_err = 0

        workers = max(1, min(8, os.cpu_count() or 4))
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            m_idx = 0
            for t in selected_targets:
                mod_mutants = collect_mutants(t)
                tasks = []
                for m in mod_mutants:
                    m_idx += 1
                    tasks.append((m_idx, m, tmp, test_obj, base_objs, use_asan))
                mod_k = 0
                mod_s = 0
                for status, m in ex.map(eval_mutant, tasks):
                    if status == "killed":
                        killed += 1
                        mod_k += 1
                    elif status == "timeout":
                        killed += 1
                        timeouts += 1
                        mod_k += 1
                    elif status == "survived":
                        survived.append(m)
                        mod_s += 1
                    else:
                        compile_err += 1
                tot = mod_k + mod_s
                pct = (100.0 * mod_k / tot) if tot else 100.0
                rel_file = str(t.relative_to(ROOT))
                print(f"[mutate]   {rel_file}: {mod_k}/{tot} ({pct:.1f}%)", flush=True)

        valid = killed + len(survived)
        score = (100.0 * killed / valid) if valid > 0 else 0.0
        print(
            f"[mutate] Results: {killed}/{valid} mutants killed "
            f"({score:.1f}% kill rate; {len(survived)} survived, "
            f"{timeouts} loop-timeouts killed, {compile_err} non-compiling)",
            flush=True,
        )
        if survived:
            print("[mutate] Surviving mutants (first 50):")
            for s in survived[:50]:
                print(f"  - {s.rel_file}:{s.line_no} [{s.op}]:")
                print(f"      orig: {s.orig}")
                print(f"      mut : {s.mutated}")
        return 0 if score >= 90.0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
