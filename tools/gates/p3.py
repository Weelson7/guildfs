"""P3 exit gates (Roadmap.md). Writes gates/P3.json; exits 0 only if every gate passes.

Builds every preset from scratch first, the gcc one's guildfsd included, since the multi-process
check drives the guildfs command. --tsan-runs shortens the race check for a dry run; that gate
then fails, since it requires TSAN_RUNS.

Usage: python -m tools.gates.p3 [--tsan-runs N]
"""

from __future__ import annotations

import argparse
import re
import sys

from tools.gates.common import Gate, case_gate, cases, finish, presets, run

TSAN_RUNS = 100
MATRIX = "local guild: the dataset matrix round-trips byte-identically"


def _tsan(runs: int) -> Gate:
    failures = 0
    last: dict[str, object] = {}
    for _ in range(runs):
        passed, detail = cases(MATRIX, "tsan")
        if not passed:
            failures += 1
            last = detail
    passed = failures == 0 and runs >= TSAN_RUNS
    detail_out: dict[str, object] = {"runs": runs, "failures": failures}
    if last:
        detail_out["last_failure"] = last
    name = f"TSan reports no data race across {TSAN_RUNS} runs of the dataset matrix"
    return {"name": name, "passed": passed, "detail": detail_out}


def _processes() -> Gate:
    cmd = [sys.executable, "-m", "unittest", "tests.python.test_cli", "-v"]
    ok, log = run(cmd)
    ran = re.search(r"Ran (\d+) tests?", log)
    skipped = "skipped" in log
    passed = ok and ran is not None and int(ran[1]) > 0 and not skipped
    gate: Gate = {
        "name": "several guildfs processes on one machine over loopback, through the CLI",
        "passed": passed,
        "detail": {"tests": int(ran[1]) if ran else 0},
    }
    if not passed:
        gate["log_tail"] = log
    return gate


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--tsan-runs", type=int, default=TSAN_RUNS)
    args = parser.parse_args()
    built = presets("every preset builds and passes", ["gcc", "clang", "asan", "tsan", "fuzz"])
    finish(
        "P3",
        [
            built,
            case_gate("the dataset matrix round-trips through LocalDisk and InMemory", [MATRIX]),
            case_gate(
                "units are checked on read and on scrub; a flipped byte is read around",
                ["local guild: a flipped byte*", "local_disk: a flipped byte*"],
            ),
            case_gate(
                "a Critical write needs R distinct regions, checked with R and R + 1",
                ["local guild: Critical*"],
            ),
            _tsan(args.tsan_runs),
            case_gate(
                "modularity: swapping placement and routing in guildfs.ini still round-trips",
                ["local guild: swapping*"],
            ),
            _processes(),
        ],
    )


if __name__ == "__main__":
    main()
