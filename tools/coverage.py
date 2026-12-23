"""Test coverage of core/ and app/ (Instructions.md §6), from gcov alone: no extra tool.

Rebuilds the `coverage` preset from scratch, runs the test suite, and reads gcov's JSON for
every object file. A line, branch or function counts as covered when any translation unit
executed it. Left out, as gcovr does: lines holding only a closing brace (their counts come
from compiler cleanup blocks), branches that exist only for exception unwinding (core/ is
built without exceptions), the failing side of GFS_ASSERT (it aborts; tests/unit/common/
test_assert_posix.cpp checks that it does), and the functions in NEVER_RETURNS. A line holding a
GFS_TRY is covered only once both its sides ran, since the early return it stands for was a line of
its own. A function must run
only if it is compiled into a production object file (under core/ or app/): template
instantiations that only tests create are test code. A .cpp file under core/ or app/ that no test
run measured at all (no object of it was linked into a test) fails the check, but for the
Windows implementations of OS modules, which a Linux build never compiles; thresholds are
compared on exact counts, not rounded percentages. Fails unless every threshold holds.

Usage: python -m tools.coverage [--json] [--no-build]
"""

from __future__ import annotations

import json
import os
import re
import shutil
import signal
import subprocess
import sys
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "coverage"
MEASURED = ("core", "app")
OTHER_OS = "windows"  # core/<OS module>/windows/: not compiled where coverage runs
MIN_LINE_PERCENT = 100.0
MIN_BRANCH_PERCENT = 98.0
# functions no test can return from: covering them would end the test process
NEVER_RETURNS = frozenset({"gfs::assert_fail(char const*, char const*, char const*, unsigned int)"})
CLOSING_BRACE = re.compile(r"^\s*}\s*;?\s*(//.*)?$")
ASSERTION = re.compile(r"\bGFS_ASSERT\(")
EARLY_RETURN = re.compile(r"\bGFS_TRY\(")
TIMEOUT_S = 1800

Json = dict[str, Any]


@dataclass
class FileCoverage:
    lines: dict[int, bool] = field(default_factory=dict)
    branches: dict[tuple[int, int], bool] = field(default_factory=dict)
    functions: dict[str, bool] = field(default_factory=dict)
    required: set[str] = field(default_factory=set)
    excluded: set[int] = field(default_factory=set)


def _build() -> None:
    """builds and tests in a process group of its own, killed whole if it runs out of time"""
    shutil.rmtree(BUILD, ignore_errors=True)
    cmd = ["cmake", "--workflow", "--preset", "coverage", "--fresh"]
    with subprocess.Popen(cmd, cwd=ROOT, start_new_session=True) as build:
        try:
            code = build.wait(timeout=TIMEOUT_S)
        except BaseException:  # timed out or interrupted: nothing it started may outlive it
            os.killpg(build.pid, signal.SIGKILL)
            build.wait()
            raise
    if code != 0:
        raise subprocess.CalledProcessError(code, cmd)


def _gcov(gcda: Path) -> list[Json]:
    cmd = ["gcov", "--json-format", "--stdout", "--branch-probabilities"]
    cmd += ["--object-directory", str(gcda.parent), str(gcda)]
    out = subprocess.run(
        cmd, cwd=gcda.parent, capture_output=True, text=True, check=True, timeout=TIMEOUT_S
    ).stdout
    return [json.loads(doc) for doc in out.splitlines() if doc.strip()]


def _source(path: str) -> str | None:
    """the measured source a gcov path names, relative to ROOT, or None"""
    resolved = Path(path).resolve()
    if ROOT not in resolved.parents:
        return None
    rel = resolved.relative_to(ROOT)
    return rel.as_posix() if rel.parts[0] in MEASURED else None


def merge(report: dict[str, FileCoverage], entry: Json, production: bool = True) -> None:
    source = _source(entry["file"])
    if source is None:
        return
    cov = report[source]
    for fn in entry["functions"]:
        if fn["demangled_name"] in NEVER_RETURNS:
            cov.excluded.update(range(fn["start_line"], fn["end_line"] + 1))
        else:
            name = fn["demangled_name"]
            cov.functions[name] = cov.functions.get(name, False) or fn["execution_count"] > 0
            if production:
                cov.required.add(name)
    for line in entry["lines"]:
        n = line["line_number"]
        cov.lines[n] = cov.lines.get(n, False) or line["count"] > 0
        for i, branch in enumerate(b for b in line["branches"] if not b["throw"]):
            cov.branches[(n, i)] = cov.branches.get((n, i), False) or branch["count"] > 0


def collect() -> dict[str, FileCoverage]:
    report: dict[str, FileCoverage] = defaultdict(FileCoverage)
    for gcda in sorted(BUILD.rglob("*.gcda")):
        production = gcda.relative_to(BUILD).parts[0] in MEASURED
        for doc in _gcov(gcda):
            for entry in doc["files"]:
                merge(report, entry, production)
    for name, cov in report.items():
        exclude(cov, (ROOT / name).read_text("utf-8").splitlines())
    return dict(sorted(report.items()))


def exclude(cov: FileCoverage, text: list[str]) -> None:
    """drops what is not counted (module docstring) from one file's coverage"""
    cov.excluded.update(n for n in cov.lines if CLOSING_BRACE.match(text[n - 1]))
    asserting = {n for n in cov.lines if ASSERTION.search(text[n - 1])}
    cov.lines = {n: hit for n, hit in cov.lines.items() if n not in cov.excluded}
    for (n, _), hit in cov.branches.items():
        if not hit and n in cov.lines and EARLY_RETURN.search(text[n - 1]):
            cov.lines[n] = False
    cov.branches = {
        k: hit for k, hit in cov.branches.items() if k[0] not in cov.excluded and k[0] not in asserting
    }


def unmeasured(report: dict[str, FileCoverage]) -> list[str]:
    """sources under core/ and app/ that no test run measured, but for the other OS's"""
    sources = (p.relative_to(ROOT).as_posix() for d in MEASURED for p in (ROOT / d).rglob("*.cpp"))
    return sorted(s for s in sources if s not in report and f"/{OTHER_OS}/" not in s)


def _percent(covered: int, total: int) -> float:
    return 100.0 * covered / total if total else 100.0


def summarize(report: dict[str, FileCoverage], missing: list[str] | None = None) -> Json:
    files: dict[str, Json] = {
        name: {
            "lines": [sum(cov.lines.values()), len(cov.lines)],
            "branches": [sum(cov.branches.values()), len(cov.branches)],
            "uncovered_lines": sorted(n for n, hit in cov.lines.items() if not hit),
            "uncovered_branches": sorted({n for (n, _), hit in cov.branches.items() if not hit}),
            "unrun_functions": sorted(f for f, hit in cov.functions.items() if not hit and f in cov.required),
        }
        for name, cov in report.items()
    }
    lines = [sum(f["lines"][i] for f in files.values()) for i in (0, 1)]
    branches = [sum(f["branches"][i] for f in files.values()) for i in (0, 1)]
    return {
        "lines": lines,
        "branches": branches,
        "line_percent": round(_percent(*lines), 2),
        "branch_percent": round(_percent(*branches), 2),
        "unmeasured": missing or [],
        "unrun_functions": [f"{n}: {fn}" for n, f in files.items() for fn in f["unrun_functions"]],
        "files": files,
    }


def passed(summary: Json) -> bool:
    (lh, lt), (bh, bt) = summary["lines"], summary["branches"]
    return (
        100 * lh >= MIN_LINE_PERCENT * lt
        and 100 * bh >= MIN_BRANCH_PERCENT * bt
        and not summary["unrun_functions"]
        and not summary["unmeasured"]
    )


def _print(summary: Json) -> None:
    for name, f in summary["files"].items():
        (lh, lt), (bh, bt) = f["lines"], f["branches"]
        gaps = f"lines {f['uncovered_lines']} " if f["uncovered_lines"] else ""
        gaps += f"branches on {f['uncovered_branches']}" if f["uncovered_branches"] else ""
        print(f"{name:<48} {_percent(lh, lt):6.1f}% lines {_percent(bh, bt):6.1f}% br  {gaps}")
    print(
        f"total: {summary['line_percent']}% lines (min {MIN_LINE_PERCENT}), "
        f"{summary['branch_percent']}% branches (min {MIN_BRANCH_PERCENT})"
    )
    for fn in summary["unrun_functions"]:
        print(f"never run: {fn}")
    for source in summary["unmeasured"]:
        print(f"never measured: {source}")


def main() -> None:
    if "--no-build" not in sys.argv[1:]:
        _build()
    report = collect()
    summary = summarize(report, unmeasured(report))
    if "--json" in sys.argv[1:]:
        print(json.dumps(summary, indent=2))
    else:
        _print(summary)
    sys.exit(0 if passed(summary) else 1)


if __name__ == "__main__":
    main()
