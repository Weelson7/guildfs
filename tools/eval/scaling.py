"""scaling in the data center (L1) and COST (L8) with bench_guild: six peers in one process on
loopback, scratch data on /dev/shm; strong scaling splits a fixed set of files among the clients,
read with Amdahl's law; weak scaling (bench_guild's default) gives every client the same files, so
the bytes grow with the clients, read with Gustafson's law; COST times single-thread references on
the bytes of the strong runs and finds the number of clients at which the guild passes each"""

from __future__ import annotations

from tools.eval.models import amdahl_fraction, gustafson_fraction
from tools.eval.stats import Row, sized, summarise
from tools.gates.common import ROOT, json_rows, run

BENCH = ROOT / "build" / "gcc" / "bench" / "bench_guild"
PEERS = 6
CLIENTS = (1, 2, 4, 8, 16)
STRONG_FILES = 16  # in all, split among the clients
VARIANTS = {
    "plain, replication": ("plain", "replication"),
    "aegis, replication": ("aegis", "replication"),
    "plain, erasure": ("plain", "erasure"),
    "aegis, erasure": ("aegis", "erasure"),
}
KEYS = ("variant", "scaling", "phase", "clients")
MiB = 1 << 20


def file_mib() -> int:
    return sized(8, 1)


def bench_rows(clients: int, files: int, variant: str) -> list[Row]:
    cipher, redundancy = VARIANTS[variant]
    args = [str(PEERS), str(clients), str(file_mib()), str(files), cipher, redundancy]
    ok, log = run([str(BENCH), *args], timeout_s=600)
    rows = json_rows(log)
    if not ok or len(rows) != 2 or not all(r["ok"] for r in rows):
        raise RuntimeError(f"bench_guild {' '.join(args)} failed:\n{log}")
    return rows


def _once(variant: str, scaling: str, clients: int) -> list[Row]:
    files = STRONG_FILES // clients if scaling == "strong" else sized(2, 1)
    rows = bench_rows(clients, files, variant)
    return [
        {"variant": variant, "scaling": scaling, "phase": r["phase"], "clients": clients}
        | {"MBps": r["MBps"], "file_p99_s": r["file_p99_s"]}
        for r in rows
    ]


def _g(x: float) -> float:
    return float(f"{x:.3g}")


def _pivot(rows: list[Row]) -> list[Row]:
    """one row per measure, one column per client count: MB/s, speedup over one client (from
    the medians), and the serial fraction the scaling's law implies"""
    groups: dict[tuple[str, str, str], dict[int, dict[str, float]]] = {}
    for r in rows:
        groups.setdefault((r["variant"], r["scaling"], r["phase"]), {})[r["clients"]] = r["MBps"]
    out: list[Row] = []
    for (variant, scaling, phase), by_p in groups.items():
        key: Row = {"variant": variant, "scaling": scaling, "phase": phase}
        speedup = {p: s["median"] / by_p[1]["median"] for p, s in by_p.items()}
        law, name = (amdahl_fraction, "Amdahl") if scaling == "strong" else (gustafson_fraction, "Gustafson")
        out.append(key | {"measure": "MB/s"} | {f"p={p}": s for p, s in by_p.items()})
        out.append(key | {"measure": "speedup"} | {f"p={p}": _g(x) for p, x in speedup.items()})
        fractions = {f"p={p}": _g(law(x, p)) for p, x in speedup.items() if p > 1}
        out.append(key | {"measure": f"serial fraction ({name})"} | fractions)
    return out


def scaling(runs: int) -> list[Row]:
    """every variant, scaling and client count, interleaved within each run"""
    samples: list[Row] = []
    for _ in range(runs):
        for clients in CLIENTS:
            for variant in VARIANTS:
                for mode in ("strong", "weak"):
                    samples += _once(variant, mode, clients)
    return _pivot(summarise(samples, KEYS))
