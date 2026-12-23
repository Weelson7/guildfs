"""the keys of [tuning] that bear on throughput, swept one at a time around their defaults with
bench_guild (six peers in one process on loopback, aegis, three replicas) to choose guildfs.ini's
defaults: a value stays the default unless another gains for one shape of load and loses for none,
beyond the spread of the runs"""

from __future__ import annotations

from tools.eval.stats import Row, sized, summarise
from tools.gates.common import ROOT, json_rows, run

BENCH = ROOT / "build" / "gcc" / "bench" / "bench_guild"
PEERS = 6
# key: (the values tried, the default among them)
SWEEPS: dict[str, tuple[tuple[int, ...], int]] = {
    "piece_threads": ((2, 4, 8, 16), 8),
    "sessions_per_peer": ((1, 2, 4, 8), 4),
    "parallel_calls": ((8, 32, 128), 32),
    "write_spares": ((0, 2), 2),
    "hedge_floor_ms": ((10, 50, 200), 50),
}
# clients: files each
SHAPES = {1: 8, 4: 8}
KEYS = ("key", "value", "clients", "phase")


def _once(key: str, value: int, clients: int) -> list[Row]:
    files = sized(SHAPES[clients], 1)
    args = [str(PEERS), str(clients), str(sized(32, 1)), str(files)]
    args += ["aegis", "replication", "0", "dynamic", f"{key} = {value}"]
    ok, log = run([str(BENCH), *args], timeout_s=600)
    rows = json_rows(log)
    if not ok or len(rows) != 2 or not all(r["ok"] for r in rows):
        raise RuntimeError(f"bench_guild {' '.join(args)} failed:\n{log}")
    return [
        {"key": key, "value": value, "clients": clients, "phase": r["phase"], "MBps": r["MBps"]} for r in rows
    ]


def _pivot(rows: list[Row]) -> list[Row]:
    """one row per key and value, one column per phase and number of clients"""
    table: dict[tuple[str, int], Row] = {}
    for r in rows:
        is_default = "yes" if r["value"] == SWEEPS[r["key"]][1] else ""
        row = table.setdefault(
            (r["key"], r["value"]),
            {"key": r["key"], "value": r["value"], "default": is_default},
        )
        row[f"{r['phase']} MB/s, {r['clients']} clients"] = r["MBps"]
    return list(table.values())


def tuning(runs: int) -> list[Row]:
    """every value of every key on every shape, interleaved within each run"""
    samples: list[Row] = []
    for _ in range(runs):
        for clients in SHAPES:
            for key, (values, _) in SWEEPS.items():
                for value in values:
                    samples += _once(key, value, clients)
    return _pivot(summarise(samples, KEYS))
