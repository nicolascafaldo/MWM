"""Parallel mutation evaluation orchestrator with fast interrupt cancellation and TCE."""

from __future__ import annotations

import math
import queue
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
from typing import Callable

from .builder import BaselineBuild, build_mutant_binary
from .config import REPO_ROOT, ToolchainInfo
from .operators import Mutant
from .report import MutantResult
from .runner import (
    MutantStatus,
    ProcessTracker,
    build_clean_test_env,
    classify_test_outcome,
    rmtree_force,
    run_command_isolated,
)


def calibrate_timeouts(baseline_sec: float, override_timeout: float | None) -> tuple[int, float]:
    """Return (c_alarm_sec, hard_kill_timeout_sec) calibrated from baseline runtime."""
    if override_timeout is not None:
        hard_timeout = max(1.0, float(override_timeout))
        c_alarm_sec = max(1, int(math.floor(hard_timeout)))
        return c_alarm_sec, hard_timeout
    c_alarm_sec = max(2, min(10, int(math.ceil(baseline_sec * 10.0)) + 1))
    hard_timeout = float(c_alarm_sec) + 1.5
    return c_alarm_sec, hard_timeout


def evaluate_mutants(
    *,
    toolchain: ToolchainInfo,
    baseline: BaselineBuild,
    mutants: list[Mutant],
    sources: dict[str, str],
    workspace_root: Path,
    jobs: int,
    c_alarm_sec: int,
    hard_timeout: float,
    tracker: ProcessTracker,
    stop_event: threading.Event,
    on_progress: Callable[[int, int, int, int, int, int], None] | None = None,
) -> list[MutantResult]:
    """Compile and execute mutants in parallel with fixed short-path slots and clean cancellation."""
    slot_queue: queue.Queue[int] = queue.Queue()
    for slot_id in range(jobs):
        slot_queue.put(slot_id)

    total = len(mutants)
    progress_lock = threading.Lock()
    done_count = 0
    killed_count = 0
    survived_count = 0
    equiv_count = 0
    cerr_count = 0

    def _run_one(mutant: Mutant) -> MutantResult:
        if stop_event.is_set():
            return MutantResult(mutant, MutantStatus.INFRA_ERROR, 0.0, "interrupted")

        slot_id = slot_queue.get()
        w_build = workspace_root / f"w{slot_id}"
        w_tmp = workspace_root / f"t{slot_id}"
        m_start = time.monotonic()
        try:
            if stop_event.is_set():
                return MutantResult(mutant, MutantStatus.INFRA_ERROR, 0.0, "interrupted")

            rmtree_force(w_build)
            rmtree_force(w_tmp)
            w_build.mkdir(parents=True, exist_ok=True)
            w_tmp.mkdir(parents=True, exist_ok=True)

            build_res = build_mutant_binary(
                toolchain,
                baseline,
                mutant,
                sources[mutant.rel_path],
                w_build,
                compile_timeout=15.0,
                link_timeout=15.0,
                tracker=tracker,
            )
            if build_res.equivalent:
                return MutantResult(
                    mutant,
                    MutantStatus.EQUIVALENT,
                    time.monotonic() - m_start,
                    "TCE identical .o",
                )
            if build_res.binary_path is None:
                return MutantResult(
                    mutant,
                    MutantStatus.COMPILE_ERROR,
                    time.monotonic() - m_start,
                    build_res.error[:240],
                )

            if stop_event.is_set():
                return MutantResult(mutant, MutantStatus.INFRA_ERROR, 0.0, "interrupted")

            stdout_log = w_build / "out.txt"
            env = build_clean_test_env(
                private_tmpdir=w_tmp,
                c_timeout_sec=c_alarm_sec,
                lsan_enabled=toolchain.lsan_enabled,
            )
            outcome = run_command_isolated(
                [str(build_res.binary_path)],
                timeout=hard_timeout,
                cwd=REPO_ROOT,
                env=env,
                stdout_path=stdout_log,
                stderr_path=None,
                tracker=tracker,
            )
            status = classify_test_outcome(outcome)
            detail = ""
            if status == MutantStatus.KILLED_SIGNAL and outcome.returncode is not None:
                detail = f"signal {-outcome.returncode}"
            elif status == MutantStatus.KILLED_TIMEOUT:
                detail = f"timeout ({outcome.elapsed_sec:.2f}s)"
            return MutantResult(mutant, status, time.monotonic() - m_start, detail)
        except Exception as exc:
            return MutantResult(
                mutant,
                MutantStatus.INFRA_ERROR,
                time.monotonic() - m_start,
                f"{type(exc).__name__}: {exc}",
            )
        finally:
            rmtree_force(w_tmp)
            rmtree_force(w_build)
            slot_queue.put(slot_id)

    ordered: list[MutantResult | None] = [None] * total
    pool = ThreadPoolExecutor(max_workers=jobs)
    try:
        fut_map = {pool.submit(_run_one, m): idx for idx, m in enumerate(mutants)}
        for fut in as_completed(fut_map):
            idx = fut_map[fut]
            res = fut.result()
            ordered[idx] = res
            with progress_lock:
                done_count += 1
                if res.status.is_killed:
                    killed_count += 1
                elif res.status == MutantStatus.SURVIVED:
                    survived_count += 1
                elif res.status == MutantStatus.EQUIVALENT:
                    equiv_count += 1
                elif res.status == MutantStatus.COMPILE_ERROR:
                    cerr_count += 1
                if on_progress is not None:
                    on_progress(
                        done_count, total, killed_count, survived_count, equiv_count, cerr_count
                    )
    except BaseException:
        stop_event.set()
        tracker.kill_all()
        pool.shutdown(wait=True, cancel_futures=True)
        raise
    else:
        pool.shutdown(wait=True)

    return [r for r in ordered if r is not None]
