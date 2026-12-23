"""P2 exit gates (Roadmap.md). Writes gates/P2.json; exits 0 only if every gate passes.

Builds every preset from scratch first; the later gates run the gcc build's tests and
benchmarks (bench_placement, bench_routing), whose JSON lines carry the measured values.

Usage: python -m tools.gates.p2
"""

from __future__ import annotations

from tools.gates.common import ROOT, Gate, cases, finish, json_rows, presets, run

BUILD = ROOT / "build" / "gcc"
MAX_REMAP_FACTOR = 2.0
MAX_SPLIT_ERROR = 0.02
MAX_DECISION_NS = 5_000

Rows = list[dict[str, object]]


def _bench(name: str) -> Rows:
    ok, log = run([str(BUILD / "bench" / name)])
    return json_rows(log) if ok else []


def _row(rows: Rows, bench: str, key: str, value: str) -> dict[str, object]:
    return next((r for r in rows if r["bench"] == bench and r.get(key) == value), {})


def _conformance(module: str, names: tuple[str, ...]) -> Gate:
    suite = (ROOT / "tests" / "conformance" / f"test_{module}.cpp").read_text("utf-8")
    listed = all(f'"{n}"' in suite for n in names)
    passed, detail = cases(f"{module} conformance*")
    detail["implementations"] = list(names)
    name = f"{module} conformance passes for {' and '.join(names)}"
    return {"name": name, "passed": passed and listed, "detail": detail}


def _spread(placement: Rows) -> Gate:
    gcrush = _row(placement, "spread_5_of_6_regions", "placement", "gcrush")
    baseline = _row(placement, "spread_5_of_6_regions", "placement", "round_robin")
    passed = gcrush.get("rate") == 1
    name = "R = 5 over 6 regions: GCRUSH spans 5 regions in 100% of 10^5 placements"
    detail = {"gcrush": gcrush.get("rate"), "round_robin_baseline": baseline.get("rate")}
    return {"name": name, "passed": passed, "detail": detail}


def _number(row: dict[str, object], key: str) -> float | None:
    value = row.get(key)
    return float(value) if isinstance(value, (int, float)) else None


def _remap(placement: Rows) -> Gate:
    row = _row(placement, "remap_one_peer_added", "placement", "gcrush")
    fraction, ideal = _number(row, "fraction"), _number(row, "ideal")
    passed = fraction is not None and ideal is not None and fraction <= MAX_REMAP_FACTOR * ideal
    name = "adding one average peer remaps at most twice the ideal fraction (20 trials)"
    return {"name": name, "passed": passed, "detail": row}


def _split(routing: Rows) -> Gate:
    por = _row(routing, "split_100_50", "router", "por")
    share, fair = _number(por, "share_fast"), _number(por, "fair")
    fair_enough = share is not None and fair is not None and abs(share - fair) <= MAX_SPLIT_ERROR * fair
    greedy_s = _number(_row(routing, "burst_makespan", "router", "greedy_nearest"), "seconds")
    por_s = _number(_row(routing, "burst_makespan", "router", "por"), "seconds")
    worse = greedy_s is not None and por_s is not None and greedy_s > por_s
    detail = {
        "por_split": por,
        "greedy_split": _row(routing, "split_100_50", "router", "greedy_nearest"),
        "burst_makespan_s": {"por": por_s, "greedy_nearest": greedy_s},
    }
    name = "POR's split is within 2% of max-min fair; GreedyNearest is worse in the burst scenario"
    return {"name": name, "passed": fair_enough and worse, "detail": detail}


def _decision(routing: Rows) -> Gate:
    row = _row(routing, "decision_10_candidates", "router", "por")
    ns = _number(row, "median_ns")
    passed = ns is not None and ns <= MAX_DECISION_NS
    name = "a POR decision among 10 candidates costs at most 5 us (median)"
    return {"name": name, "passed": passed, "detail": row}


def _determinism() -> Gate:
    placement, p_detail = cases("placement conformance: deterministic*")
    routing, r_detail = cases("routing conformance: deterministic*")
    simulated, s_detail = cases("sim: the same scenario and router give the same log")
    detail = {"placement": p_detail, "routing": r_detail, "sim": s_detail}
    name = "placement and routing are deterministic for the same seed and layout"
    return {"name": name, "passed": placement and routing and simulated, "detail": detail}


def main() -> None:
    built = presets("every preset builds and passes", ["gcc", "clang", "asan", "tsan", "fuzz"])
    placement = _bench("bench_placement")
    routing = _bench("bench_routing")
    finish(
        "P2",
        [
            built,
            _conformance("placement", ("round_robin", "gcrush")),
            _spread(placement),
            _remap(placement),
            _conformance("routing", ("greedy_nearest", "por")),
            _split(routing),
            _decision(routing),
            _determinism(),
        ],
    )


if __name__ == "__main__":
    main()
