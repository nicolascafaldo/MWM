"""Configuration and toolchain discovery for the ModernWM mutation test suite."""

from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Sequence

REPO_ROOT: Path = Path(__file__).resolve().parents[2]

TEST_DRIVER: str = "tests/test_modernwm.c"

TARGET_MODULES: tuple[str, ...] = (
    "src/common/modernwm-common.c",
    "src/common/modernwm-img.c",
    "src/common/mwm_layout.c",
    "src/common/mwm_keybind.c",
    "src/common/mwm_ipc_proto.c",
    "src/common/mwm_backlight.c",
    "src/common/mwm_mpris.c",
    "src/common/mwm_sandbox_policy.c",
    "src/mbar/mbar_launcher.c",
    "src/waykey/waykey_common.c",
    "src/waykey/waykey_policy.c",
    "src/waykey/waykey_vault.c",
)

INCLUDE_DIRS: tuple[str, ...] = (
    "src/common",
    "src/compositor",
    "src/mbar",
    "src/waykey",
)

ALL_OPERATORS: tuple[str, ...] = (
    "ROR",
    "LCR",
    "AOR",
    "BOR",
    "BOOL",
    "NEG",
    "RET",
)

# Distinct non-overlapping exit codes for sanitizer kills so reports can classify kills cleanly.
ASAN_EXIT_CODE: int = 77
UBSAN_EXIT_CODE: int = 78

# Env vars cleared before running baseline or mutant test binaries so host state cannot leak in.
SANITIZED_ENV_KEYS: tuple[str, ...] = (
    "MODERNWM_IPC_SOCK",
    "MODERNWM_SANDBOX",
    "WAYKEY_CONTROL_SOCK",
    "WAYKEY_VAULT_DIR",
    "WAYKEY_POLICY_PATH",
    "WAYKEY_DEBUG",
)


@dataclass(frozen=True)
class ToolchainInfo:
    cc: str
    compile_flags: tuple[str, ...]
    baseline_extra_flags: tuple[str, ...]
    link_flags: tuple[str, ...]
    libs: tuple[str, ...]
    sanitizers_enabled: bool
    lsan_enabled: bool
    crypto_mode: str


def get_short_temp_base() -> str:
    """Prefer /tmp when writable so UNIX socket paths stay well below 108-byte sun_path limit."""
    if os.path.isdir("/tmp") and os.access("/tmp", os.W_OK | os.X_OK):
        return "/tmp"
    return tempfile.gettempdir()


def _run_probe(
    cmd: Sequence[str],
    *,
    input_bytes: bytes | None = None,
    env: dict[str, str] | None = None,
    timeout: float = 10.0,
) -> subprocess.CompletedProcess[bytes]:
    return subprocess.run(
        list(cmd),
        input=input_bytes,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=timeout,
        start_new_session=True,
        check=False,
    )


def _probe_sanitizers(cc: str) -> tuple[bool, bool]:
    """Return (asan_ubsan_supported, lsan_supported) by compiling and running a minimal probe."""
    with tempfile.TemporaryDirectory(prefix="mmp", dir=get_short_temp_base()) as tmp:
        out_bin = os.path.join(tmp, "probe")
        res = _run_probe(
            [cc, "-x", "c", "-fsanitize=address,undefined", "-o", out_bin, "-"],
            input_bytes=b"int main(void){return 0;}\n",
        )
        if res.returncode != 0 or not os.path.exists(out_bin):
            return False, False

        # Verify ASan runtime actually executes cleanly, and separately test LSan (ptrace) support.
        env_lsan = dict(os.environ)
        env_lsan["ASAN_OPTIONS"] = "detect_leaks=1:halt_on_error=1:abort_on_error=0:symbolize=0"
        run_lsan = _run_probe([out_bin], env=env_lsan, timeout=5.0)
        if run_lsan.returncode == 0:
            return True, True

        env_nolsan = dict(os.environ)
        env_nolsan["ASAN_OPTIONS"] = "detect_leaks=0:halt_on_error=1:abort_on_error=0:symbolize=0"
        run_nolsan = _run_probe([out_bin], env=env_nolsan, timeout=5.0)
        return (run_nolsan.returncode == 0), False


def _probe_libcrypto() -> tuple[list[str], list[str], str]:
    pkg_cfg = shutil.which(os.environ.get("PKG_CONFIG") or "pkg-config")
    if pkg_cfg:
        exists = _run_probe([pkg_cfg, "--exists", "libcrypto"])
        if exists.returncode == 0:
            cflags_res = _run_probe([pkg_cfg, "--cflags", "libcrypto"])
            libs_res = _run_probe([pkg_cfg, "--libs", "libcrypto"])
            if cflags_res.returncode == 0 and libs_res.returncode == 0:
                cflags = ["-DWAYKEY_USE_OPENSSL=1"] + cflags_res.stdout.decode("utf-8", "replace").split()
                libs = libs_res.stdout.decode("utf-8", "replace").split()
                return cflags, libs, "openssl"
    return ["-DWAYKEY_ALLOW_TEST_CRYPTO=1"], [], "test-crypto"


def detect_toolchain(*, cc: str | None = None, use_sanitizers: bool | None = None) -> ToolchainInfo:
    cc_name = cc or os.environ.get("CC") or "gcc"
    cc_path = shutil.which(cc_name)
    if not cc_path:
        raise RuntimeError(f"C compiler not found in PATH: {cc_name!r}")

    if use_sanitizers is False:
        san_supported, lsan_supported = False, False
    else:
        san_supported, lsan_supported = _probe_sanitizers(cc_path)

    if use_sanitizers is True and not san_supported:
        raise RuntimeError(f"{cc_path} does not support -fsanitize=address,undefined on this host")
    san_on = san_supported if use_sanitizers is None else (use_sanitizers and san_supported)
    lsan_on = san_on and lsan_supported

    crypto_cflags, crypto_libs, crypto_mode = _probe_libcrypto()

    compile_flags: list[str] = [
        "-std=c11",
        "-O1",
        "-frandom-seed=modernwm",
        "-Wall",
        "-Wextra",
        "-Wno-unused-parameter",
    ]
    link_flags: list[str] = []

    if san_on:
        compile_flags.extend(["-fsanitize=address,undefined", "-fno-omit-frame-pointer"])
        link_flags.append("-fsanitize=address,undefined")

    compile_flags.extend(crypto_cflags)
    for inc in INCLUDE_DIRS:
        compile_flags.append(f"-I{REPO_ROOT / inc}")

    libs = [*crypto_libs, "-lm"]

    return ToolchainInfo(
        cc=cc_path,
        compile_flags=tuple(compile_flags),
        baseline_extra_flags=("-Werror",),
        link_flags=tuple(link_flags),
        libs=tuple(libs),
        sanitizers_enabled=san_on,
        lsan_enabled=lsan_on,
        crypto_mode=crypto_mode,
    )
