#!/usr/bin/env python3
"""Clean-room C11 mutation testing CLI for ModernWM."""

from __future__ import annotations

import argparse
import atexit
import os
import random
import signal
import sys
import tempfile
import threading
import time
from pathlib import Path

_REPO_ROOT = Path(__file__).resolve().parents[2]
if str(_REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT))

from tests.mutation.builder import build_and_verify_baseline, get_active_lines  # noqa: E402
from tests.mutation.config import (  # noqa: E402
    ALL_OPERATORS,
    REPO_ROOT,
    TARGET_MODULES,
    detect_toolchain,
    get_short_temp_base,
)
from tests.mutation.engine import calibrate_timeouts, evaluate_mutants  # noqa: E402
from tests.mutation.operators import Mutant, generate_mutants  # noqa: E402
from tests.mutation.report import compute_summary, format_console_report, write_json_report  # noqa: E402
from tests.mutation.runner import ProcessTracker, rmtree_force  # noqa: E402


def _resolve_target_files(requested: list[str] | None) -> list[str]:
    if not requested:
        return list(TARGET_MODULES)
    resolved: list[str] = []
    for item in requested:
        norm = item.strip().lstrip("./")
        matches = [
            m for m in TARGET_MODULES
            if m == norm or m.endswith("/" + norm) or Path(m).name == norm
        ]
        if not matches:
            raise ValueError(f"Unknown target module {item!r}. Valid: {', '.join(TARGET_MODULES)}")
        for m in matches:
            if m not in resolved:
                resolved.append(m)
    return resolved


def _resolve_operators(raw: str | None) -> list[str]:
    if not raw:
        return list(ALL_OPERATORS)
    ops = [part.strip().upper() for part in raw.split(",") if part.strip()]
    invalid = [o for o in ops if o not in ALL_OPERATORS]
    if invalid:
        raise ValueError(f"Unknown operators: {invalid}. Valid: {', '.join(ALL_OPERATORS)}")
    return ops


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    p = argparse.ArgumentParser(
        description="Clean-room C11 source-level mutation testing harness for ModernWM."
    )
    p.add_argument("--files", nargs="+", help="Target C module path(s) or filename(s).")
    p.add_argument("--operators", help=f"Comma-separated operators (default: {','.join(ALL_OPERATORS)}).")
    p.add_argument("--jobs", type=int, default=max(1, min(os.cpu_count() or 2, 4)), help="Worker count.")
    san = p.add_mutually_exclusive_group()
    san.add_argument("--sanitizers", action="store_true", help="Require ASan + UBSan.")
    san.add_argument("--no-sanitizers", action="store_true", help="Disable ASan + UBSan.")
    p.add_argument("--no-ifdef-filter", action="store_true", help="Do not filter dead #ifdef lines.")
    p.add_argument("--timeout", type=float, default=None, help="Override hard per-mutant timeout (s).")
    p.add_argument("--max-mutants", type=int, default=None, help="Cap total evaluated mutants.")
    p.add_argument("--sample", type=int, default=None, help="Deterministically sample N mutants.")
    p.add_argument("--seed", type=int, default=42, help="Seed for --sample (default: 42).")
    p.add_argument("--min-score", type=float, default=None, help="Fail if mutation score < pct.")
    p.add_argument("--show-survivors", type=int, default=40, help="Max survivors printed (-1=all).")
    p.add_argument("--list", action="store_true", help="Dry-run: count mutants without building.")
    p.add_argument("--json", dest="json_out", type=Path, default=None, help="Write JSON report.")
    p.add_argument("--cc", default=None, help="Override C compiler (default: $CC or gcc).")
    p.add_argument("--quiet", action="store_true", help="Suppress progress updates.")
    p.add_argument("--keep-tmp", action="store_true", help="Keep temporary workspace on exit.")
    return p.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    if args.jobs < 1:
        print("[mutate:error] --jobs must be >= 1", file=sys.stderr)
        return 2

    try:
        target_files = _resolve_target_files(args.files)
        operators = _resolve_operators(args.operators)
    except ValueError as exc:
        print(f"[mutate:error] {exc}", file=sys.stderr)
        return 2

    use_san = True if args.sanitizers else (False if args.no_sanitizers else None)
    try:
        toolchain = detect_toolchain(cc=args.cc, use_sanitizers=use_san)
    except RuntimeError as exc:
        print(f"[mutate:error] {exc}", file=sys.stderr)
        return 2

    workspace_root = Path(tempfile.mkdtemp(prefix="mm", dir=get_short_temp_base()))
    tracker = ProcessTracker()
    stop_event = threading.Event()

    def _cleanup() -> None:
        tracker.kill_all()
        if not args.keep_tmp:
            rmtree_force(workspace_root)

    atexit.register(_cleanup)
    prev_int = signal.getsignal(signal.SIGINT)
    prev_term = signal.getsignal(signal.SIGTERM)

    def _on_sig(signum, _frame) -> None:
        stop_event.set()
        tracker.kill_all()
        raise KeyboardInterrupt(f"Received signal {signum}")

    signal.signal(signal.SIGINT, _on_sig)
    signal.signal(signal.SIGTERM, _on_sig)

    wall_start = time.monotonic()
    try:
        pre_dir = workspace_root / "pre"
        pre_dir.mkdir(parents=True, exist_ok=True)
        sources: dict[str, str] = {}
        all_mutants: list[Mutant] = []
        for rel in target_files:
            path = REPO_ROOT / rel
            if not path.is_file():
                print(f"[mutate:error] Source file not found: {rel}", file=sys.stderr)
                return 2
            src_text = path.read_text(encoding="utf-8")
            sources[rel] = src_text
            act = None if args.no_ifdef_filter else get_active_lines(toolchain, rel, pre_dir, tracker=tracker)
            all_mutants.extend(generate_mutants(rel, src_text, operators, active_lines=act))

        if args.sample is not None and args.sample < len(all_mutants):
            rng = random.Random(args.seed)
            indices = sorted(rng.sample(range(len(all_mutants)), args.sample))
            all_mutants = [all_mutants[i] for i in indices]

        if args.max_mutants is not None:
            all_mutants = all_mutants[: max(0, args.max_mutants)]

        if args.list:
            by_file: dict[str, int] = {}
            by_op: dict[str, int] = {}
            for m in all_mutants:
                by_file[m.rel_path] = by_file.get(m.rel_path, 0) + 1
                by_op[m.operator] = by_op.get(m.operator, 0) + 1
            print(f"[mutate] Generated {len(all_mutants)} active mutants across {len(target_files)} module(s):")
            for rel in target_files:
                print(f"  {rel:<36} {by_file.get(rel, 0):>5}")
            print("[mutate] By operator: " + ", ".join(f"{op}={by_op.get(op, 0)}" for op in operators))
            return 0

        if not all_mutants:
            print("[mutate] No mutants generated for the selected files/operators.")
            return 0

        san_desc = (
            ("on+lsan" if toolchain.lsan_enabled else "on(no-lsan)")
            if toolchain.sanitizers_enabled
            else "off"
        )
        print(
            f"[mutate] Toolchain: cc={Path(toolchain.cc).name} "
            f"sanitizers={san_desc} crypto={toolchain.crypto_mode} jobs={args.jobs}"
        )
        print(f"[mutate] Workspace: {workspace_root} ({len(all_mutants)} mutants queued)")

        baseline = build_and_verify_baseline(
            toolchain, workspace_root, jobs=args.jobs, tracker=tracker
        )
        print(
            f"[mutate] Baseline verified in {baseline.elapsed_sec:.3f}s: {baseline.assertions_line}"
        )

        c_alarm_sec, hard_timeout = calibrate_timeouts(baseline.elapsed_sec, args.timeout)
        print(f"[mutate] Watchdog: C alarm={c_alarm_sec}s, PGID SIGKILL={hard_timeout:.1f}s")

        def _progress(done: int, total: int, killed: int, survived: int, equiv: int, cerr: int) -> None:
            if not args.quiet and (done % 25 == 0 or done == total):
                valid = killed + survived
                sc = (100.0 * killed / valid) if valid else 100.0
                elapsed = time.monotonic() - wall_start
                print(
                    f"[mutate] Progress: {done}/{total} "
                    f"(killed={killed}, survived={survived}, equiv={equiv}, cerr={cerr}, "
                    f"score={sc:.1f}%, {elapsed:.1f}s)",
                    flush=True,
                )

        results = evaluate_mutants(
            toolchain=toolchain,
            baseline=baseline,
            mutants=all_mutants,
            sources=sources,
            workspace_root=workspace_root,
            jobs=args.jobs,
            c_alarm_sec=c_alarm_sec,
            hard_timeout=hard_timeout,
            tracker=tracker,
            stop_event=stop_event,
            on_progress=_progress,
        )

        total_wall = time.monotonic() - wall_start
        print(
            format_console_report(
                results, total_wall_sec=total_wall, show_survivors=args.show_survivors
            )
        )

        summary = compute_summary(results)
        if args.json_out is not None:
            write_json_report(
                args.json_out,
                results,
                meta={
                    "cc": toolchain.cc,
                    "sanitizers": toolchain.sanitizers_enabled,
                    "lsan": toolchain.lsan_enabled,
                    "crypto_mode": toolchain.crypto_mode,
                    "jobs": args.jobs,
                    "baseline_sec": round(baseline.elapsed_sec, 4),
                    "total_wall_sec": round(total_wall, 4),
                    "operators": operators,
                    "files": target_files,
                },
            )
            print(f"[mutate] JSON report written to {args.json_out}")

        if summary["infra_errors"] > 0:
            print(
                f"[mutate:error] {summary['infra_errors']} infrastructure error(s) occurred.",
                file=sys.stderr,
            )
            return 3
        if args.min_score is not None and summary["score_pct"] < args.min_score:
            print(
                f"[mutate:fail] Mutation score {summary['score_pct']:.2f}% "
                f"< required {args.min_score:.2f}%",
                file=sys.stderr,
            )
            return 2
        return 0
    except KeyboardInterrupt:
        print("\n[mutate] Interrupted — all child process groups terminated.", file=sys.stderr)
        return 130
    except RuntimeError as exc:
        print(f"[mutate:error] {exc}", file=sys.stderr)
        return 1
    finally:
        signal.signal(signal.SIGINT, prev_int)
        signal.signal(signal.SIGTERM, prev_term)
        atexit.unregister(_cleanup)
        _cleanup()


if __name__ == "__main__":
    raise SystemExit(main())
