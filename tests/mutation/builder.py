"""Incremental object-file builder with #ifdef line discovery and TCE equivalence check."""

from __future__ import annotations

import hashlib
import os
import re
import shutil
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path

from .config import REPO_ROOT, TARGET_MODULES, TEST_DRIVER, ToolchainInfo
from .operators import Mutant
from .runner import ProcessTracker, build_clean_test_env, run_command_isolated

_LINE_MARKER_RE = re.compile(r'^#\s+(\d+)\s+"([^"]+)"')


@dataclass(frozen=True)
class BaselineBuild:
    driver_obj: Path
    module_objs: dict[str, Path]
    module_obj_hashes: dict[str, str]
    binary_path: Path
    elapsed_sec: float
    assertions_line: str


@dataclass(frozen=True)
class MutantBuildResult:
    binary_path: Path | None
    equivalent: bool = False
    error: str = ""


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def get_active_lines(
    toolchain: ToolchainInfo,
    rel_path: str,
    tmp_dir: Path,
    *,
    tracker: ProcessTracker | None = None,
) -> set[int] | None:
    """Return source line numbers that survive C preprocessing (`gcc -E`), or None on error."""
    src = (REPO_ROOT / rel_path).resolve()
    pre_flags = [f for f in toolchain.compile_flags if f.startswith(("-D", "-U", "-I", "-std="))]
    out_file = tmp_dir / (rel_path.replace("/", "__") + ".i")
    err_file = tmp_dir / (rel_path.replace("/", "__") + ".i.err")
    cmd = [toolchain.cc, "-E", *pre_flags, f"-I{src.parent}", str(src)]
    res = run_command_isolated(
        cmd,
        timeout=15.0,
        cwd=REPO_ROOT,
        stdout_path=out_file,
        stderr_path=err_file,
        tracker=tracker,
        max_read_bytes=0,
    )
    if res.timed_out or res.returncode != 0 or not out_file.exists():
        return None

    active: set[int] = set()
    cur_file: str | None = None
    cur_line = 0
    target_names = {str(src), rel_path, src.name}

    with open(out_file, "r", encoding="utf-8", errors="replace") as fh:
        for raw_ln in fh:
            m = _LINE_MARKER_RE.match(raw_ln)
            if m:
                cur_line = int(m.group(1))
                cur_file = m.group(2)
                continue
            if cur_file and (cur_file in target_names or (cur_file.endswith(src.name) and Path(cur_file).resolve() == src)):
                if raw_ln.strip():
                    active.add(cur_line)
            cur_line += 1
    return active


def compile_object_local(
    toolchain: ToolchainInfo,
    work_dir: Path,
    src_filename: str,
    obj_filename: str,
    *,
    extra_include_dir: Path,
    extra_flags: tuple[str, ...] = (),
    stderr_path: Path,
    timeout: float = 20.0,
    tracker: ProcessTracker | None = None,
) -> tuple[bool, str]:
    """Compile a local source filename inside `work_dir` so ELF FILE symbols match for TCE."""
    cmd: list[str] = [
        toolchain.cc,
        *toolchain.compile_flags,
        *extra_flags,
        f"-I{extra_include_dir}",
        "-c",
        src_filename,
        "-o",
        obj_filename,
    ]
    res = run_command_isolated(
        cmd,
        timeout=timeout,
        cwd=work_dir,
        stdout_path=None,
        stderr_path=stderr_path,
        tracker=tracker,
    )
    obj_path = work_dir / obj_filename
    if res.timed_out:
        return False, f"compiler timed out after {timeout:.1f}s"
    if res.returncode != 0 or not obj_path.exists():
        return False, res.stderr_snippet.strip()
    return True, ""


def link_binary(
    toolchain: ToolchainInfo,
    obj_paths: list[Path],
    out_bin: Path,
    *,
    stderr_path: Path,
    timeout: float = 20.0,
    tracker: ProcessTracker | None = None,
) -> tuple[bool, str]:
    cmd: list[str] = [
        toolchain.cc,
        *toolchain.link_flags,
        *(str(p) for p in obj_paths),
        *toolchain.libs,
        "-o",
        str(out_bin),
    ]
    res = run_command_isolated(
        cmd,
        timeout=timeout,
        cwd=REPO_ROOT,
        stdout_path=None,
        stderr_path=stderr_path,
        tracker=tracker,
    )
    if res.timed_out:
        return False, f"linker timed out after {timeout:.1f}s"
    if res.returncode != 0 or not out_bin.exists():
        return False, res.stderr_snippet.strip()
    return True, ""


def build_and_verify_baseline(
    toolchain: ToolchainInfo,
    workspace_root: Path,
    *,
    jobs: int,
    tracker: ProcessTracker | None = None,
) -> BaselineBuild:
    """Compile baseline objects deterministically, hash them for TCE, and verify baseline passes."""
    base_dir = workspace_root / "b"
    base_dir.mkdir(parents=True, exist_ok=True)
    tmp_dir = workspace_root / "bt"
    tmp_dir.mkdir(parents=True, exist_ok=True)

    all_srcs = [TEST_DRIVER, *TARGET_MODULES]
    objs: dict[str, Path] = {}
    hashes: dict[str, str] = {}

    def _compile_one(idx: int, rel: str) -> tuple[str, Path, str, bool, str]:
        orig = (REPO_ROOT / rel).resolve()
        sub = base_dir / f"u{idx}"
        sub.mkdir(parents=True, exist_ok=True)
        local_src = sub / orig.name
        shutil.copyfile(orig, local_src)
        err = sub / "compile.err"
        ok, msg = compile_object_local(
            toolchain,
            sub,
            orig.name,
            "m.o",
            extra_include_dir=orig.parent,
            extra_flags=toolchain.baseline_extra_flags,
            stderr_path=err,
            timeout=30.0,
            tracker=tracker,
        )
        obj_path = sub / "m.o"
        obj_hash = _sha256_file(obj_path) if ok else ""
        return rel, obj_path, obj_hash, ok, msg

    with ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        futs = [pool.submit(_compile_one, i, rel) for i, rel in enumerate(all_srcs)]
        for fut in as_completed(futs):
            rel, obj, obj_hash, ok, msg = fut.result()
            if not ok:
                raise RuntimeError(f"Baseline compilation failed for {rel}:\n{msg}")
            objs[rel] = obj
            hashes[rel] = obj_hash

    driver_obj = objs[TEST_DRIVER]
    module_objs = {rel: objs[rel] for rel in TARGET_MODULES}
    module_hashes = {rel: hashes[rel] for rel in TARGET_MODULES}
    base_bin = base_dir / "base_test"
    link_err = base_dir / "link.err"

    ok, msg = link_binary(
        toolchain,
        [driver_obj, *(module_objs[r] for r in TARGET_MODULES)],
        base_bin,
        stderr_path=link_err,
        timeout=30.0,
        tracker=tracker,
    )
    if not ok:
        raise RuntimeError(f"Baseline link failed:\n{msg}")

    out_log = base_dir / "base.out"
    err_log = base_dir / "base.err"
    env = build_clean_test_env(
        private_tmpdir=tmp_dir,
        c_timeout_sec=15,
        lsan_enabled=toolchain.lsan_enabled,
    )
    run_res = run_command_isolated(
        [str(base_bin)],
        timeout=20.0,
        cwd=REPO_ROOT,
        env=env,
        stdout_path=out_log,
        stderr_path=err_log,
        tracker=tracker,
    )
    if run_res.timed_out:
        raise RuntimeError("Baseline test binary timed out after 20s!")
    if run_res.returncode != 0 or "[modernwm-test] PASS:" not in run_res.stdout_snippet:
        raise RuntimeError(
            f"Baseline test binary failed (rc={run_res.returncode}):\n"
            f"stdout: {run_res.stdout_snippet.strip()}\n"
            f"stderr: {run_res.stderr_snippet.strip()}"
        )

    assertions_line = run_res.stdout_snippet.strip().splitlines()[-1]
    return BaselineBuild(
        driver_obj=driver_obj,
        module_objs=module_objs,
        module_obj_hashes=module_hashes,
        binary_path=base_bin,
        elapsed_sec=run_res.elapsed_sec,
        assertions_line=assertions_line,
    )


def build_mutant_binary(
    toolchain: ToolchainInfo,
    baseline: BaselineBuild,
    mutant: Mutant,
    original_source: str,
    worker_build_dir: Path,
    *,
    compile_timeout: float = 15.0,
    link_timeout: float = 15.0,
    tracker: ProcessTracker | None = None,
) -> MutantBuildResult:
    """Compile one mutated translation unit, check TCE equivalence, and link if non-equivalent."""
    mutated_src = mutant.apply(original_source)
    orig_path = (REPO_ROOT / mutant.rel_path).resolve()
    src_file = worker_build_dir / orig_path.name
    obj_file = worker_build_dir / "m.o"
    bin_file = worker_build_dir / "m_test"
    err_file = worker_build_dir / "build.err"

    with open(src_file, "w", encoding="utf-8", newline="") as fh:
        fh.write(mutated_src)

    ok, msg = compile_object_local(
        toolchain,
        worker_build_dir,
        orig_path.name,
        "m.o",
        extra_include_dir=orig_path.parent,
        extra_flags=(),
        stderr_path=err_file,
        timeout=compile_timeout,
        tracker=tracker,
    )
    if not ok:
        return MutantBuildResult(binary_path=None, error=f"compile: {msg}")

    # Trivial Compiler Equivalence (TCE): identical compiled object code => provably equivalent mutant.
    if _sha256_file(obj_file) == baseline.module_obj_hashes.get(mutant.rel_path):
        return MutantBuildResult(binary_path=None, equivalent=True)

    objs_to_link = [baseline.driver_obj]
    for rel in TARGET_MODULES:
        objs_to_link.append(obj_file if rel == mutant.rel_path else baseline.module_objs[rel])

    ok, msg = link_binary(
        toolchain,
        objs_to_link,
        bin_file,
        stderr_path=err_file,
        timeout=link_timeout,
        tracker=tracker,
    )
    if not ok:
        return MutantBuildResult(binary_path=None, error=f"link: {msg}")

    if not os.access(bin_file, os.X_OK):
        return MutantBuildResult(binary_path=None, error="link: output binary is not executable")
    return MutantBuildResult(binary_path=bin_file)
