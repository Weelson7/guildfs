"""the placement, routing and identity ablations: the bench programs of the gcc preset, run RUNS
times each; placement and routing are simulated with fixed seeds, so only the timed measures vary"""

from __future__ import annotations

from tools.eval.stats import Row, summarise
from tools.gates.common import ROOT, json_rows, run

BENCH_DIR = ROOT / "build" / "gcc" / "bench"
BENCHES = ("bench_placement", "bench_routing", "bench_identity")
KEYS = ("bench", "placement", "router")


def _once(name: str) -> list[Row]:
    ok, log = run([str(BENCH_DIR / name)])
    if not ok:
        raise RuntimeError(f"{name} failed:\n{log}")
    return json_rows(log)


def benches(runs: int) -> list[Row]:
    samples: list[Row] = []
    for name in BENCHES:
        for _ in range(runs):
            samples += _once(name)
    return summarise(samples, KEYS)
