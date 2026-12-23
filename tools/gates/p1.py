"""P1 exit gates (Roadmap.md). Writes gates/P1.json; exits 0 only if every gate passes.

Builds every preset from scratch first: the later gates run the gcc build's tests and benchmark
and the fuzz build's targets. --fuzz-seconds shortens fuzzing for a dry run; the fuzzing gates
then fail, since they require FUZZ_SECONDS.

Usage: python -m tools.gates.p1 [--fuzz-seconds N]
"""

from __future__ import annotations

import argparse
import json
import re
import statistics
from typing import Any

from tools.gates.common import ROOT, Gate, cases, finish, no_aslr, presets, run

BUILD = ROOT / "build"
BENCH = BUILD / "gcc" / "bench" / "bench_identity"
FUZZ_DIR = BUILD / "fuzz" / "fuzz"
ARTIFACTS = BUILD / "fuzz" / "artifacts"  # crash inputs, kept out of the repository
FUZZ_SECONDS = 600
FUZZ_TIMEOUT_MARGIN_S = 300
FUZZ_RSS_LIMIT_MB = 1024  # per target, so several side by side stay within the machine
BENCH_RUNS = 5
MAX_VERIFY_NS = 10_000
IMPLEMENTATIONS = ('"flat_acl"', '"delegation_chain"')
REJECTIONS = (
    "certificates are valid only between not_before and not_after",
    "a revoked certificate*",
    "forged and tampered certificates are refused",
    "a cached chain does not outlive*",
)


def _conformance() -> Gate:
    suite = (ROOT / "tests" / "conformance" / "test_identity.cpp").read_text("utf-8")
    listed = all(name in suite for name in IMPLEMENTATIONS)
    passed, detail = cases("identity conformance*")
    detail["implementations"] = [n.strip('"') for n in IMPLEMENTATIONS if n in suite]
    name = "IIdentityBackend conformance passes for DelegationChain and FlatAcl"
    return {"name": name, "passed": passed and listed, "detail": detail}


def _property() -> Gate:
    source = (ROOT / "tests" / "unit" / "identity" / "test_delegation_property.cpp").read_text("utf-8")
    chains = re.search(r"CHAINS = ([\d']+);", source)
    count = int(chains[1].replace("'", "")) if chains else 0
    passed, detail = cases("random delegation chains never grant more*")
    detail["chains"] = count
    name = "10^4 random delegation chains never grant more than their issuers held"
    return {"name": name, "passed": passed and count >= 10_000, "detail": detail}


def fuzz(target: str, seconds: int) -> dict[str, object]:
    """runs one fuzz target for `seconds`; passes if nothing crashed and it ran FUZZ_SECONDS"""
    ARTIFACTS.mkdir(parents=True, exist_ok=True)
    cmd = no_aslr([str(FUZZ_DIR / target)])
    cmd += [f"-max_total_time={seconds}", "-max_len=65536", "-print_final_stats=1"]
    cmd += [f"-artifact_prefix={ARTIFACTS}/", f"-rss_limit_mb={FUZZ_RSS_LIMIT_MB}"]
    ok, log = run(cmd, timeout_s=seconds + FUZZ_TIMEOUT_MARGIN_S)
    runs = re.search(r"stat::number_of_executed_units:\s*(\d+)", log)
    result: dict[str, object] = {
        "passed": ok and seconds >= FUZZ_SECONDS,
        "seconds": seconds,
        "executions": int(runs[1]) if runs else 0,
    }
    if not ok:
        result["log_tail"] = log
    return result


def _rejections(chain_fuzz: dict[str, object]) -> Gate:
    detail: dict[str, object] = {}
    for pattern in REJECTIONS:
        passed, found = cases(pattern)
        detail[pattern] = {"passed": passed, **found}
    detail["fuzz_certificate_chain"] = chain_fuzz
    passed = all(isinstance(d, dict) and d["passed"] for d in detail.values())
    name = "expired, revoked and forged certificates are rejected, by test and by fuzzing"
    return {"name": name, "passed": passed, "detail": detail}


def _decoders(chain_fuzz: dict[str, object], manifest_fuzz: dict[str, object]) -> Gate:
    detail: dict[str, object] = {
        "fuzz_certificate_chain": chain_fuzz,
        "fuzz_manifest": manifest_fuzz,
    }
    passed = all(isinstance(d, dict) and d["passed"] for d in detail.values())
    name = f"certificate and manifest decoders survive {FUZZ_SECONDS // 60} minutes of fuzzing"
    return {"name": name, "passed": passed, "detail": detail}


def _json_row(line: str) -> dict[str, Any] | None:
    """a benchmark's JSON line, or None for any other line the run printed"""
    try:
        row = json.loads(line)
    except ValueError:
        return None
    return row if isinstance(row, dict) and "bench" in row and "median_ns" in row else None


def _benchmark() -> Gate:
    """median of BENCH_RUNS runs of bench_identity, each itself a median"""
    medians: dict[str, list[int]] = {}
    for _ in range(BENCH_RUNS):
        ok, log = run([str(BENCH)])
        if not ok:
            name = "chain verification at MAX_DELEGATION_DEPTH within 10 us"
            return {"name": name, "passed": False, "detail": {"log_tail": log}}
        for line in log.splitlines():
            row = _json_row(line)
            if row is not None:
                medians.setdefault(row["bench"], []).append(row["median_ns"])
    detail = {bench: int(statistics.median(ns)) for bench, ns in medians.items()}
    warm = next((ns for bench, ns in detail.items() if bench.endswith("_warm")), None)
    passed = warm is not None and warm <= MAX_VERIFY_NS
    name = "chain verification at MAX_DELEGATION_DEPTH within 10 us (median, repeated chain)"
    return {"name": name, "passed": passed, "detail": {"median_ns": detail}}


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--fuzz-seconds", type=int, default=FUZZ_SECONDS)
    args = parser.parse_args()
    built = presets("every preset builds and passes", ["gcc", "clang", "asan", "tsan", "fuzz"])
    chain_fuzz = fuzz("fuzz_certificate_chain", args.fuzz_seconds)
    manifest_fuzz = fuzz("fuzz_manifest", args.fuzz_seconds)
    finish(
        "P1",
        [
            built,
            _conformance(),
            _property(),
            _rejections(chain_fuzz),
            _decoders(chain_fuzz, manifest_fuzz),
            _benchmark(),
        ],
    )


if __name__ == "__main__":
    main()
