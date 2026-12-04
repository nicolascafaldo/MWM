"""Process-group-safe execution, timeout enforcement, and workspace cleanup utilities."""

from __future__ import annotations

import os
import shutil
import signal
import stat
import subprocess
import threading
import time
from dataclasses import dataclass
from enum import Enum
from pathlib import Path
from typing import Sequence

from .config import ASAN_EXIT_CODE, SANITIZED_ENV_KEYS, UBSAN_EXIT_CODE


class MutantStatus(str, Enum):
    KILLED_ASSERT = "KILLED_ASSERT"
    KILLED_ASAN = "KILLED_ASAN"
    KILLED_UBSAN = "KILLED_UBSAN"
    KILLED_SIGNAL = "KILLED_SIGNAL"
    KILLED_TIMEOUT = "KILLED_TIMEOUT"
    SURVIVED = "SURVIVED"
    EQUIVALENT = "EQUIVALENT"
    COMPILE_ERROR = "COMPILE_ERROR"
    INFRA_ERROR = "INFRA_ERROR"

    @property
    def is_killed(self) -> bool:
        return self in (
            MutantStatus.KILLED_ASSERT,
            MutantStatus.KILLED_ASAN,
            MutantStatus.KILLED_UBSAN,
            MutantStatus.KILLED_SIGNAL,
            MutantStatus.KILLED_TIMEOUT,
        )

    @property
    def is_valid_mutant(self) -> bool:
        return self.is_killed or self == MutantStatus.SURVIVED


@dataclass(frozen=True)
class RunOutcome:
    returncode: int | None
    timed_out: bool
    elapsed_sec: float
    stdout_snippet: str
    stderr_snippet: str


class ProcessTracker:
    """Thread-safe registry of active child process groups for guaranteed cleanup."""

    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._pgids: set[int] = set()

    def add(self, pgid: int) -> None:
        with self._lock:
            self._pgids.add(pgid)

    def remove(self, pgid: int) -> None:
        with self._lock:
            self._pgids.discard(pgid)

    def kill_all(self) -> None:
        with self._lock:
            pgids = list(self._pgids)
        for pgid in pgids:
            kill_process_group(pgid)


def kill_process_group(pgid: int) -> None:
    """Send SIGKILL to an entire process group, ignoring already-exited groups."""
    if pgid <= 0:
        return
    try:
        os.killpg(pgid, signal.SIGKILL)
    except (ProcessLookupError, PermissionError, OSError):
        pass


def _handle_rm_error(func, path: str, _exc_info) -> None:
    """Make read-only files/directories writable so mutant artifacts always clean up."""
    try:
        parent = os.path.dirname(path)
        if parent and os.path.exists(parent):
            os.chmod(parent, stat.S_IRWXU)
    except OSError:
        pass
    try:
        if os.path.isdir(path) and not os.path.islink(path):
            os.chmod(path, stat.S_IRWXU)
        elif not os.path.islink(path):
            os.chmod(path, stat.S_IRUSR | stat.S_IWUSR)
    except OSError:
        pass
    try:
        func(path)
    except OSError:
        pass


def rmtree_force(path: str | Path) -> None:
    p = Path(path)
    if not p.exists() and not p.is_symlink():
        return
    if p.is_symlink() or p.is_file():
        try:
            p.unlink()
        except OSError:
            pass
        return
    shutil.rmtree(p, onerror=_handle_rm_error)


def build_clean_test_env(
    *,
    private_tmpdir: str | Path,
    c_timeout_sec: int,
    lsan_enabled: bool = True,
) -> dict[str, str]:
    """Create a deterministic environment for executing a test binary."""
    env = dict(os.environ)
    for k in SANITIZED_ENV_KEYS:
        env.pop(k, None)
    env["TMPDIR"] = str(private_tmpdir)
    env["MWM_TEST_TIMEOUT_SEC"] = str(max(1, min(60, int(c_timeout_sec))))
    detect_leaks = "1" if lsan_enabled else "0"
    env["ASAN_OPTIONS"] = (
        f"detect_leaks={detect_leaks}:halt_on_error=1:abort_on_error=0:"
        f"exitcode={ASAN_EXIT_CODE}:symbolize=0:handle_segv=1"
    )
    env["UBSAN_OPTIONS"] = (
        f"halt_on_error=1:print_stacktrace=0:exitcode={UBSAN_EXIT_CODE}"
    )
    return env


def run_command_isolated(
    cmd: Sequence[str],
    *,
    timeout: float,
    cwd: str | Path | None = None,
    env: dict[str, str] | None = None,
    stdout_path: str | Path | None = None,
    stderr_path: str | Path | None = None,
    tracker: ProcessTracker | None = None,
    max_read_bytes: int = 8192,
) -> RunOutcome:
    """Run a subprocess in its own process group with zero pipe-hang risk."""
    t0 = time.monotonic()
    out_fh = None
    err_fh = None
    proc: subprocess.Popen[bytes] | None = None
    pgid = -1
    timed_out = False
    returncode: int | None = None

    try:
        out_fh = open(stdout_path, "wb") if stdout_path is not None else subprocess.DEVNULL
        err_fh = open(stderr_path, "wb") if stderr_path is not None else subprocess.DEVNULL

        proc = subprocess.Popen(
            list(cmd),
            cwd=str(cwd) if cwd is not None else None,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=out_fh,
            stderr=err_fh,
            start_new_session=True,
            close_fds=True,
        )
        pgid = proc.pid
        if tracker is not None:
            tracker.add(pgid)

        try:
            returncode = proc.wait(timeout=timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            kill_process_group(pgid)
            try:
                returncode = proc.wait(timeout=5.0)
            except subprocess.TimeoutExpired:
                proc.kill()
                try:
                    returncode = proc.wait(timeout=2.0)
                except subprocess.TimeoutExpired:
                    returncode = -signal.SIGKILL
    finally:
        if pgid > 0:
            kill_process_group(pgid)
        if proc is not None and proc.poll() is None:
            try:
                proc.kill()
                proc.wait(timeout=2.0)
            except Exception:
                pass
        if pgid > 0 and tracker is not None:
            tracker.remove(pgid)
        if out_fh not in (None, subprocess.DEVNULL):
            try:
                out_fh.close()
            except OSError:
                pass
        if err_fh not in (None, subprocess.DEVNULL):
            try:
                err_fh.close()
            except OSError:
                pass

    elapsed = time.monotonic() - t0
    stdout_snippet = _read_bounded(stdout_path, max_read_bytes) if stdout_path is not None else ""
    stderr_snippet = _read_bounded(stderr_path, max_read_bytes) if stderr_path is not None else ""

    return RunOutcome(
        returncode=returncode,
        timed_out=timed_out,
        elapsed_sec=elapsed,
        stdout_snippet=stdout_snippet,
        stderr_snippet=stderr_snippet,
    )


def _read_bounded(path: str | Path, max_bytes: int) -> str:
    try:
        with open(path, "rb") as fh:
            data = fh.read(max_bytes)
        return data.decode("utf-8", "replace")
    except OSError:
        return ""


def classify_test_outcome(outcome: RunOutcome) -> MutantStatus:
    """Map a test binary's RunOutcome into a MutantStatus."""
    if outcome.timed_out:
        return MutantStatus.KILLED_TIMEOUT

    rc = outcome.returncode
    if rc is None:
        return MutantStatus.INFRA_ERROR

    if rc == 0:
        if "[modernwm-test] PASS:" in outcome.stdout_snippet:
            return MutantStatus.SURVIVED
        return MutantStatus.KILLED_ASSERT

    if rc == ASAN_EXIT_CODE:
        return MutantStatus.KILLED_ASAN
    if rc == UBSAN_EXIT_CODE:
        return MutantStatus.KILLED_UBSAN

    if rc < 0:
        sig = -rc
        if sig == signal.SIGALRM:
            return MutantStatus.KILLED_TIMEOUT
        return MutantStatus.KILLED_SIGNAL

    if rc == 128 + signal.SIGALRM:
        return MutantStatus.KILLED_TIMEOUT

    return MutantStatus.KILLED_ASSERT
