"""helpers shared by the phase gate scripts, ported from Scavenger"""

from __future__ import annotations

import contextlib
import json
import os
import platform
import re
import shutil
import signal
import subprocess
import sys
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
TIMEOUT_S = 3600
GIT_TIMEOUT_S = 60
LOG_TAIL = 4000

Gate = dict[str, object]
DOCTEST_SUMMARY = re.compile(r"test cases:\s*(\d+)\s*\|\s*(\d+) passed")
# presets whose binaries carry a sanitizer runtime (CMakeLists.txt: GFS_TEST_LAUNCHER)
SANITIZED = frozenset({"asan", "tsan", "fuzz"})


def run(cmd: list[str], cwd: Path = ROOT, timeout_s: int = TIMEOUT_S) -> tuple[bool, str]:
    """runs cmd in a process group of its own; returns success and the tail of its output

    the whole group is killed afterwards, so nothing cmd started (a test's peer processes, a
    build's compilers) outlives it, whether it finished, timed out or the gate was interrupted"""
    try:
        p = subprocess.Popen(
            cmd,
            cwd=cwd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            start_new_session=True,
        )
    except OSError as e:
        return False, f"{' '.join(cmd)}: {e}"
    try:
        out, _ = p.communicate(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        _kill_group(p.pid)
        out, _ = p.communicate()
        return False, f"{' '.join(cmd)}: timed out after {timeout_s} s\n{out[-LOG_TAIL:]}"
    except BaseException:
        _kill_group(p.pid)
        raise
    _kill_group(p.pid)
    return p.returncode == 0, out[-LOG_TAIL:]


def run_whole(cmd: list[str], env: dict[str, str], timeout_s: int) -> tuple[bool, str]:
    """as run, under `env` from ROOT, with the whole output, which the matrix keeps in its logs"""
    p = subprocess.Popen(
        cmd,
        cwd=ROOT,
        env=env,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        start_new_session=True,
    )
    try:
        out, _ = p.communicate(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        _kill_group(p.pid)
        p.communicate()
        return False, f"timed out after {timeout_s} s"
    finally:
        _kill_group(p.pid)
    return p.returncode == 0, out


def json_rows(log: str) -> list[dict[str, Any]]:
    """the JSON objects among a command's output lines; any other line is skipped"""
    rows: list[dict[str, Any]] = []
    for line in log.splitlines():
        try:
            row = json.loads(line)
        except ValueError:
            continue
        if isinstance(row, dict):
            rows.append(row)
    return rows


def _kill_group(pid: int) -> None:
    """kills a command with everything it started: its group on Linux, its tree on Windows"""
    if sys.platform == "win32":
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(pid)], capture_output=True, check=False)
    else:
        with contextlib.suppress(ProcessLookupError, PermissionError):
            os.killpg(pid, signal.SIGKILL)


def scratch_root() -> Path:
    """where tests keep scratch data, as tests/support/scratch_dir.hpp: never the system disk"""
    chosen = os.environ.get("GFS_SCRATCH")
    if chosen:
        return Path(chosen)
    shm = Path("/dev/shm")
    return shm if shm.is_dir() else Path("/tmp")


def sweep_scratch() -> list[str]:
    """removes guildfs-test-<pid>-* and guildfs-cli-<pid>-* directories whose process is gone"""
    removed: list[str] = []
    if not Path("/proc").is_dir():
        return removed  # no way to tell a live process from a gone one
    for d in scratch_root().glob("guildfs-*-*-*"):
        pid = d.name.split("-")[2]
        if not pid.isdigit() or Path(f"/proc/{pid}").exists():
            continue
        shutil.rmtree(d, ignore_errors=True)
        removed.append(d.name)
    return removed


def no_aslr(cmd: list[str]) -> list[str]:
    """as GFS_TEST_LAUNCHER: sanitizer runtimes before LLVM 18 need ASLR off"""
    return ["setarch", platform.machine(), "-R", *cmd]


def cases(pattern: str, preset: str = "gcc") -> tuple[bool, dict[str, object]]:
    """runs one preset's test cases matching a doctest filter; all must pass and one must run"""
    cmd = [str(ROOT / "build" / preset / "tests" / "gfs_tests"), f"--test-case={pattern}"]
    ok, log = run(no_aslr(cmd) if preset in SANITIZED else cmd)
    summary = DOCTEST_SUMMARY.search(log)
    ran = int(summary[1]) if summary else 0
    passed = ok and ran > 0 and summary is not None and summary[2] == summary[1]
    detail: dict[str, object] = {"cases": ran}
    if not passed:
        detail["log_tail"] = log
    return passed, detail


def case_gate(name: str, patterns: list[str]) -> Gate:
    """a gate that passes when the gcc build's test cases matching every pattern pass"""
    detail: dict[str, object] = {}
    for pattern in patterns:
        passed, found = cases(pattern)
        detail[pattern] = {"passed": passed, **found}
    passed = all(isinstance(d, dict) and d["passed"] for d in detail.values())
    return {"name": name, "passed": passed, "detail": detail}


def presets(name: str, names: list[str]) -> Gate:
    """configures, builds and tests each CMake workflow preset from scratch"""
    detail: dict[str, object] = {}
    for preset in names:
        ok, log = run(["cmake", "--workflow", "--preset", preset, "--fresh"])
        result: dict[str, object] = {"passed": ok}
        if not ok:
            result["log_tail"] = log
        detail[preset] = result
    passed = all(isinstance(d, dict) and d["passed"] for d in detail.values())
    return {"name": name, "passed": passed, "detail": detail}


def _git(*args: str) -> str:
    return subprocess.run(
        ["git", "-C", str(ROOT), *args],
        capture_output=True,
        text=True,
        timeout=GIT_TIMEOUT_S,
        check=False,
    ).stdout.strip()


def _revision() -> tuple[str, bool]:
    """HEAD and whether the tree is dirty, or a placeholder outside a repository of our own"""
    top = _git("rev-parse", "--show-toplevel")
    if not top or Path(top).resolve() != ROOT:
        return "(not a git repository)", True
    commit = _git("rev-parse", "HEAD") or "(no commits)"
    return commit, bool(_git("status", "--porcelain", "--", ".", ":!gates"))


def finish(phase: str, gates: list[Gate]) -> None:
    """writes gates/<phase>.json, prints a summary and exits 0 only if every gate passed"""
    passed = all(g["passed"] for g in gates)
    commit, dirty = _revision()
    swept = sweep_scratch()
    result = {"phase": phase, "commit": commit, "dirty": dirty, "passed": passed, "gates": gates}
    if swept:
        result["swept_scratch"] = swept
    out = ROOT / "gates" / f"{phase}.json"
    out.parent.mkdir(exist_ok=True)
    out.write_text(json.dumps(result, indent=2) + "\n", "utf-8")
    for g in gates:
        print(f"{'PASS' if g['passed'] else 'FAIL'}  {g['name']}")
    sys.exit(0 if passed else 1)
