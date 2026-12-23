"""P0 exit gates (Roadmap.md). Writes gates/P0.json; exits 0 only if every gate passes.

Usage: python -m tools.gates.p0
"""

from __future__ import annotations

import shutil
import tempfile
from pathlib import Path

from tools.gates.common import ROOT, Gate, cases, finish, presets, scratch_root
from tools.lint_includes import PLUGGABLE, violations

SMALLEST_GUILD = "smallest guild*"
PLANTED = "engine/planted.cpp"
PLANTED_INCLUDE = '#include "placement/round_robin/round_robin.hpp"\n'


def _interfaces() -> Gate:
    """every interface of Architecture §3 has an api.hpp and a compiled conformance suite"""
    listed = (ROOT / "tests" / "CMakeLists.txt").read_text("utf-8")
    detail: dict[str, object] = {}
    for module in sorted(PLUGGABLE):
        suite = f"conformance/test_{module}.cpp"
        detail[module] = {
            "passed": (ROOT / "core" / module / "api.hpp").is_file()
            and (ROOT / "tests" / suite).is_file()
            and suite in listed
        }
    passed = all(isinstance(d, dict) and d["passed"] for d in detail.values())
    name = "every interface has an api.hpp and a conformance suite"
    return {"name": name, "passed": passed, "detail": detail}


def _smallest_guild() -> Gate:
    """runs the smallest-guild cases in the gcc build that the first gate produced"""
    name = "smallest guild starts, stores one unit and reads it back"
    passed, detail = cases(SMALLEST_GUILD)
    return {"name": name, "passed": passed, "detail": detail}


def _linter() -> Gate:
    """the linter passes on core/, fails on a planted violation, and passes once it is removed"""
    name = "include linter catches a planted violation"
    with tempfile.TemporaryDirectory(prefix="guildfs-lint-", dir=scratch_root()) as tmp:
        copy = Path(tmp)
        shutil.copytree(ROOT / "core", copy / "core")
        clean_before = violations(copy)
        (copy / "core" / PLANTED).write_text(PLANTED_INCLUDE, "utf-8")
        planted = violations(copy)
        (copy / "core" / PLANTED).unlink()
        clean_after = violations(copy)
    caught = len(planted) == 1 and PLANTED in planted[0]
    passed = not clean_before and caught and not clean_after
    detail = {"before": clean_before, "planted": planted, "after": clean_after}
    return {"name": name, "passed": passed, "detail": detail}


def main() -> None:
    finish(
        "P0",
        [
            presets("warnings as errors on every compiler", ["gcc", "clang"]),
            presets("sanitizers pass", ["asan", "tsan", "fuzz"]),
            _interfaces(),
            _smallest_guild(),
            _linter(),
        ],
    )


if __name__ == "__main__":
    main()
