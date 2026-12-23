"""what the Python tests and the scenarios need from the OS, as tests/support/os.hpp is for C++:
one small helper per need, so a test has one code path on Linux and Windows
"""

from __future__ import annotations

import contextlib
import os
import signal
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
PYTHONPATH = ROOT / "cli"
# the guildfsd the tests run: $GUILDFSD (the submission's, tools/submission.py), else the gcc
# preset's on Linux, the mingw preset's on Windows
PRESET = "mingw" if sys.platform == "win32" else "gcc"
EXE = "guildfsd.exe" if sys.platform == "win32" else "guildfsd"
GUILDFSD = Path(os.environ.get("GUILDFSD") or ROOT / "build" / PRESET / "deploy" / "native" / EXE)
STOP_TIMEOUT_S = 10.0


def scratch_root() -> str:
    """as tests/support/scratch_dir.hpp: $GFS_SCRATCH, else the RAM-backed /dev/shm, else the
    system's temporary directory (%TEMP% on Windows)"""
    chosen = os.environ.get("GFS_SCRATCH")
    if chosen:
        return chosen
    return "/dev/shm" if Path("/dev/shm").is_dir() else tempfile.gettempdir()


def scratch(prefix: str) -> Path:
    """a fresh directory named after this process, so a later run can sweep it if this one is
    killed (tools/gates, tests/sim/harness.py)"""
    return Path(tempfile.mkdtemp(prefix=f"{prefix}{os.getpid()}-", dir=scratch_root()))


def alive(pid: int) -> bool:
    """whether a process with this id runs"""
    if sys.platform == "win32":
        # os.kill would end the process there, whatever the signal: tasklist only looks
        found = subprocess.run(
            ["tasklist", "/FI", f"PID eq {pid}", "/FO", "CSV", "/NH"],
            capture_output=True,
            text=True,
            check=False,
        )
        return f'"{pid}"' in found.stdout
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    return True


def peak_memory(pid: int) -> int | None:
    """the most memory a running process has held, in bytes: VmHWM on Linux, the peak working set
    on Windows, None where neither is known"""
    status = Path(f"/proc/{pid}/status")
    if status.is_file():
        peak = next(ln for ln in status.read_text().splitlines() if ln.startswith("VmHWM"))
        return int(peak.split()[1]) * 1024
    if sys.platform != "win32":
        return None
    import ctypes  # noqa: PLC0415 (Windows only)
    from ctypes import wintypes  # noqa: PLC0415

    class Counters(ctypes.Structure):  # PROCESS_MEMORY_COUNTERS
        sizes = ("peak", "now", "peak_paged", "paged", "peak_pool", "pool", "file", "peak_file")
        _fields_ = [("cb", wintypes.DWORD), ("faults", wintypes.DWORD)]
        _fields_ += [(n, ctypes.c_size_t) for n in sizes]

    kernel = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel.OpenProcess.restype = wintypes.HANDLE
    handle = kernel.OpenProcess(0x1000 | 0x0010, False, pid)  # query limited info, vm read
    if not handle:
        return None
    counters = Counters(cb=ctypes.sizeof(Counters))
    try:
        got = ctypes.WinDLL("psapi").GetProcessMemoryInfo(
            wintypes.HANDLE(handle), ctypes.byref(counters), counters.cb
        )
    finally:
        kernel.CloseHandle(wintypes.HANDLE(handle))
    return int(counters.peak) if got else None


def new_group() -> dict[str, Any]:
    """Popen options that start a process in its own group, which kill_tree ends whole"""
    if sys.platform == "win32":
        return {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP}
    return {"start_new_session": True}


def kill_tree(pid: int) -> None:
    """kills a process and its children: its group on Linux (started with new_group, or by
    `guildfs start`), its tree on Windows, where `guildfs serve` is a parent of guildfsd"""
    if sys.platform == "win32":
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(pid)], capture_output=True, check=False)
    else:
        with contextlib.suppress(ProcessLookupError, PermissionError):
            os.killpg(pid, signal.SIGKILL)


def ask_to_stop(process: subprocess.Popen[bytes], state: Path, env: dict[str, str]) -> None:
    """asks a `guildfs serve` or guildfsd process to stop as an operator would: SIGTERM on Linux,
    on Windows (no signal a process without a console can handle) the backend's stop over the
    local interface of its state directory"""
    if sys.platform == "win32":
        cmd = [sys.executable, "-m", "guildfs", "--state", str(state), "stop", "--json"]
        subprocess.run(cmd, env=env, capture_output=True, timeout=60, check=False)
    else:
        process.terminate()


def stop(process: subprocess.Popen[bytes], state: Path, env: dict[str, str]) -> None:
    """stops it and waits, kills it with its children if it does not stop in STOP_TIMEOUT_S"""
    if process.poll() is None:
        ask_to_stop(process, state, env)
    try:
        process.wait(timeout=STOP_TIMEOUT_S)
    except subprocess.TimeoutExpired:
        kill_tree(process.pid)
        process.wait()
