"""P4 exit gates (Roadmap.md). Writes gates/P4.json; exits 0 only if every gate passes.

Builds every preset from scratch first. The cluster gate reads the report of a run on the course
cluster (deploy/slurm/launch_guild.sh, then that job's report.json), kept as gates/P4-cluster.json:
the cluster is reached over SSH with the student's own credentials, so the run is made by hand and
its report is the evidence; every other gate runs here. Its "job", "cluster", "nodes_used" and
"launched_with" fields are copied by hand from the job's log; smoke.sh prints the rest. The
certificate, manifest and record decoders are fuzzed for LONG_FUZZ_SECONDS each, side by side
(Roadmap P1: an hour before the P4 gate); --fuzz-seconds shortens that for a dry run, which then
fails.

Usage: python -m tools.gates.p4 [--fuzz-seconds N]
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from concurrent.futures import ThreadPoolExecutor

from tools.gates.common import ROOT, Gate, case_gate, cases, finish, presets, run
from tools.gates.p1 import fuzz

TESTS = ROOT / "build" / "gcc" / "tests" / "gfs_tests"
CLUSTER_REPORT = ROOT / "gates" / "P4-cluster.json"
REPAIR = re.compile(r"Critical repair took (\d+) ms after the kill, delay (\d+) s")
MIN_PEERS = 4
MIN_NODES = 3
LONG_FUZZ_SECONDS = 3600
FUZZ_TARGETS = ("fuzz_certificate_chain", "fuzz_manifest", "fuzz_records")
CONTROL_IMPLEMENTATIONS = ("local_store", "quorum_store")


def _conformance() -> Gate:
    suite = (ROOT / "tests" / "conformance" / "test_control.cpp").read_text("utf-8")
    listed = all(f'"{n}"' in suite for n in CONTROL_IMPLEMENTATIONS)
    passed, detail = cases("control conformance*")
    detail["implementations"] = list(CONTROL_IMPLEMENTATIONS)
    name = "the control-plane conformance suite passes for QuorumStore and LocalStore"
    return {"name": name, "passed": passed and listed, "detail": detail}


def _long_fuzz(seconds: int) -> Gate:
    with ThreadPoolExecutor(max_workers=len(FUZZ_TARGETS)) as pool:
        runs = pool.map(lambda t: fuzz(t, seconds), FUZZ_TARGETS)
        results = dict(zip(FUZZ_TARGETS, runs, strict=True))
    passed = seconds >= LONG_FUZZ_SECONDS and all(r["passed"] for r in results.values())
    minutes = seconds // 60
    name = f"the certificate, manifest and record decoders survive {minutes} minutes of fuzzing"
    return {"name": name, "passed": passed, "detail": dict(results)}


def _repair_timing() -> Gate:
    """nothing repaired before the (scaled) delay, then the file restored; the time reported"""
    ok, log = run([str(TESTS), "--test-case=local guild: a dead keeper*", "-s"])
    took = REPAIR.search(log)
    passed = ok and took is not None and int(took[1]) >= int(took[2]) * 1000
    detail: dict[str, object] = {"repair_ms": int(took[1]), "delay_s": int(took[2])} if took else {}
    gate: Gate = {
        "name": "a killed keeper's Critical units: none before the delay, then restored, timed",
        "passed": passed,
        "detail": detail,
    }
    if not passed:
        gate["log_tail"] = log
    return gate


def _cluster() -> Gate:
    """at least 4 peers over at least 3 Slurm nodes, one without KEEPER, all reachable, a file
    round-tripped"""
    name = (
        f"a guild of at least {MIN_PEERS} peers across at least {MIN_NODES} Slurm nodes, "
        "with a peer that is not a keeper"
    )
    try:
        report = json.loads(CLUSTER_REPORT.read_text("utf-8"))
    except (OSError, ValueError) as e:
        return {"name": name, "passed": False, "detail": {"error": str(e)}}
    passed = (
        bool(report.get("passed"))
        and report.get("peers", 0) >= MIN_PEERS
        and report.get("nodes", 0) >= MIN_NODES
        and report.get("non_keepers", 0) >= 1
        and report.get("reachable") == report.get("peers")
        and bool(report.get("identical"))
    )
    return {"name": name, "passed": passed, "detail": report}


def _deploy_on_loopback() -> Gate:
    cmd = [sys.executable, "-m", "unittest", "tests.python.test_deploy", "-v"]
    ok, log = run(cmd)
    ran = re.search(r"Ran (\d+) tests?", log)
    passed = ok and ran is not None and int(ran[1]) > 0 and "skipped" not in log
    gate: Gate = {
        "name": "the Slurm scripts' check passes on loopback, with the CLI and with guildfsd",
        "passed": passed,
        "detail": {"tests": int(ran[1]) if ran else 0},
    }
    if not passed:
        gate["log_tail"] = log
    return gate


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--fuzz-seconds", type=int, default=LONG_FUZZ_SECONDS)
    args = parser.parse_args()
    built = presets("every preset builds and passes", ["gcc", "clang", "asan", "tsan", "fuzz"])
    finish(
        "P4",
        [
            built,
            _conformance(),
            case_gate(
                "concurrent writers, under every delivery the harness generates, keep both",
                ["quorum store: concurrent*"],
            ),
            case_gate(
                "a partition without a quorum fails writes, and reads repair every replica",
                ["quorum store: a partition*", "quorum store: a keeper that missed*"],
            ),
            _repair_timing(),
            _cluster(),
            case_gate(
                "a deleted file is unreadable at once, restorable, and freed after retention",
                [
                    "files: a deletion is restorable*",
                    "purge: units*",
                    "local guild: with quorum_store*",
                ],
            ),
            _deploy_on_loopback(),
            _long_fuzz(args.fuzz_seconds),
        ],
    )


if __name__ == "__main__":
    main()
