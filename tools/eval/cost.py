"""COST (McSherry, L8: efficiency before scalability): single-thread references on the bytes of the
strong scaling runs, a copy in tmpfs, BLAKE2b alone (b2sum) and one client writing to the guild,
then the fewest clients at which the guild's strong scaling (eval/results.json, "scaling") reaches
each; times of cp and b2sum include starting them, about a millisecond"""

from __future__ import annotations

import contextlib
import json
import os
import subprocess
import tempfile
import time
from collections.abc import Callable, Iterator
from pathlib import Path

from tools.eval import scaling
from tools.eval.models import crossing
from tools.eval.stats import Row, summarise
from tools.gates.common import ROOT

SAVED = ROOT / "eval" / "results.json"
CHUNK = 1 << 20


def _bytes() -> int:
    return scaling.STRONG_FILES * scaling.file_mib() * scaling.MiB


@contextlib.contextmanager
def _scratch() -> Iterator[Path]:
    """a file of _bytes() random bytes on /dev/shm, removed afterwards"""
    with tempfile.TemporaryDirectory(dir="/dev/shm", prefix="gfs-cost-") as d:
        src = Path(d) / "in"
        with src.open("wb") as f:
            for _ in range(_bytes() // CHUNK):
                f.write(os.urandom(CHUNK))
        yield src


def _timed(cmd: list[str]) -> float:
    start = time.monotonic()
    subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
    return time.monotonic() - start


def _guild_write() -> float:
    rows = scaling.bench_rows(1, scaling.STRONG_FILES, "plain, replication")
    return float(rows[0]["MBps"])


def _references(src: Path) -> dict[str, Callable[[], float]]:
    """each reference's rate in MB/s, measured once per call"""
    mb = _bytes() / 1e6
    return {
        "copy in tmpfs (cp)": lambda: mb / _timed(["cp", str(src), f"{src}.copy"]),
        "BLAKE2b (b2sum)": lambda: mb / _timed(["b2sum", str(src)]),
        "one client writing (plain, replication)": _guild_write,
    }


def _strong_rates() -> dict[str, list[tuple[int, float]]]:
    """the median MB/s per client count of each strong scaling row, by "variant phase" """
    saved = json.loads(SAVED.read_text("utf-8")) if SAVED.exists() else {}
    out: dict[str, list[tuple[int, float]]] = {}
    for r in saved.get("scaling", []):
        if r["scaling"] == "strong" and r["measure"] == "MB/s":
            cells = [(int(k[2:]), v["median"]) for k, v in r.items() if k.startswith("p=")]
            out[f"{r['variant']} {r['phase']}"] = cells
    return out


def _crossings(row: Row, rates: dict[str, list[tuple[int, float]]]) -> Row:
    top = max(scaling.CLIENTS)
    for name, cells in rates.items():
        p = crossing(cells, row["MBps"]["median"])
        row[name] = f"never (to {top})" if p is None else f"p={p}"
    return row


def cost(runs: int) -> list[Row]:
    """the references, interleaved within each run, then where the guild passes them"""
    samples: list[Row] = []
    with _scratch() as src:
        refs = _references(src)
        for _ in range(runs):
            for name, measure in refs.items():
                samples.append({"reference": name, "MB": round(_bytes() / 1e6, 1), "MBps": measure()})
                Path(f"{src}.copy").unlink(missing_ok=True)
    rates = _strong_rates()
    return [_crossings(r, rates) for r in summarise(samples, ("reference", "MB"))]
