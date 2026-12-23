"""Runs the certification suite on the configurations of the matrix, several at once.

Each configuration runs in a process of its own (python -m tools.matrix.record), with its guild on
loopback and its data in a scratch directory of its own; its output goes to
build/matrix/<name>.log, its outcomes to build/matrix/<name>.json. Prints one line per
configuration with its passed, skipped and failed properties, writes the table of configurations
by properties to build/matrix/report.md and report.json, and fails if any configuration failed:
a property failed, or none passed.

Usage: python -m tools.matrix [--sample N] [--jobs N] [--only F3,D1 | --quick] [--list]
  --sample N   only the first N configurations (the submitted one comes first)
  --only IDS   only the tests of these properties
  --quick      only the properties whose tests take under about 5 s (QUICK)
"""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
from pathlib import Path

from tools.gates.common import run_whole
from tools.matrix.configurations import Configuration, configurations
from tools.matrix.record import certified, kind

ROOT = Path(__file__).resolve().parents[2]
LOGS = ROOT / "build" / "matrix"
TIMEOUT_S = 1200
GROUPS = "DFVTNSP"  # the order of properties.md
# the properties whose tests took about 5 s or less on every configuration of the full run of
# 2026-11-25 (<name>.seconds.json), for every merge
QUICK = [
    "D1",
    "D4",
    "F4",
    "F8",
    "P3",
    "S1",
    "S2",
    "S3",
    "S5",
    "T1",
    "T2",
    "T3",
    "T5",
    "T7",
    "T8",
    "V1",
    "V2",
    "V4",
]


@dataclass
class Run:
    name: str
    passed: bool
    seconds: float
    outcomes: dict[str, str]


def certify(name: str, modules: Configuration, only: list[str]) -> Run:
    """runs the suite on one configuration"""
    start = time.monotonic()
    env = {**os.environ, "GFS_MATRIX": json.dumps(modules)}
    out = LOGS / f"{name}.json"
    out.unlink(missing_ok=True)
    command = [sys.executable, "-m", "tools.matrix.record", str(out)]
    command += [arg for p in only for arg in ("-k", f"_{p.lower()}_")]
    # in a session of its own, killed whole: the guild's peers and backends go with it
    passed, output = run_whole(command, env, TIMEOUT_S)
    (LOGS / f"{name}.log").write_text(json.dumps(modules, indent=1) + "\n" + output, "utf-8")
    outcomes: dict[str, str] = json.loads(out.read_text("utf-8")) if out.is_file() else {}
    # a configuration where every test skipped certifies nothing
    return Run(name, passed and certified(outcomes), time.monotonic() - start, outcomes)


def order(p: str) -> tuple[int, int]:
    """where a property comes in properties.md"""
    found = re.fullmatch(r"([A-Z])(\d+)", p)
    if not found or found[1] not in GROUPS:
        return len(GROUPS), 0
    return GROUPS.index(found[1]), int(found[2])


KINDS = (("pass", "passed"), ("skip", "skipped"), ("fail", "failed"), ("xfail", "known defects"))


def counts(run: Run) -> str:
    kinds = [kind(o) for o in run.outcomes.values()]
    return ", ".join(f"{kinds.count(k)} {w}" for k, w in KINDS)


def report(runs: list[Run]) -> None:
    """the table of configurations by properties, in report.md and report.json"""
    ids = sorted({p for r in runs for p in r.outcomes}, key=order)
    lines = ["| configuration | seconds | " + " | ".join(ids) + " |"]
    lines.append("|---" * (len(ids) + 2) + "|")
    for r in runs:
        cells = [r.outcomes.get(p, "") for p in ids]
        lines.append(f"| {r.name} | {r.seconds:.0f} | " + " | ".join(cells) + " |")
    modules = dict(configurations())
    table = {
        r.name: {
            "modules": modules.get(r.name, {}),
            "seconds": round(r.seconds),
            "properties": r.outcomes,
        }
        for r in runs
    }
    (LOGS / "report.md").write_text("# Matrix report\n\n" + "\n".join(lines) + "\n", "utf-8")
    (LOGS / "report.json").write_text(json.dumps(table, indent=1) + "\n", "utf-8")


def main() -> None:
    parser = argparse.ArgumentParser(prog="tools.matrix")
    parser.add_argument("--sample", type=int, default=0)
    parser.add_argument("--jobs", type=int, default=3)
    parser.add_argument("--only", default="", help="property ids, comma separated")
    parser.add_argument("--quick", action="store_true", help="only the quick properties")
    parser.add_argument("--list", action="store_true")
    args = parser.parse_args()
    chosen = configurations()
    chosen = chosen[: args.sample] if args.sample else chosen
    if args.list:
        for name, modules in chosen:
            print(name, json.dumps(modules, sort_keys=True))
        return
    only = QUICK if args.quick else [p.strip() for p in args.only.split(",") if p.strip()]
    LOGS.mkdir(parents=True, exist_ok=True)
    runs: list[Run] = []
    with ThreadPoolExecutor(args.jobs) as pool:
        for run in pool.map(lambda c: certify(c[0], c[1], only), chosen):
            runs.append(run)
            verdict = "PASS" if run.passed else "FAIL"
            print(f"{verdict} {run.name:<10} {run.seconds:5.0f}s  {counts(run)}", flush=True)
    report(runs)
    failed = sum(not r.passed for r in runs)
    print(f"{len(runs) - failed} of {len(runs)} configurations certified")
    print(f"report: {LOGS / 'report.md'}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
