"""Spark on GuildFS, the local half of the comparison with HDFS: WordCount and PageRank (spark/jobs)
on inputs of two sizes, each read from and written to local files, to gfs:// through the connector
(spark/) and to file:// through guildfs_mount, RUNS runs of each, the ways interleaved in a run.
A measure is the wall time of spark-submit, Spark's start included.

What it measures: one machine; a guild of five keepers and its client on loopback; every byte on
tmpfs (/dev/shm), the guild's units as the local files; Spark in local mode (local[2], driver 1g).
So it shows what each way of reaching GuildFS adds on top of Spark here, not what a cluster would
see: no network, no disk, no locality to gain. Each way's output is checked against the local
one's: WordCount equal, PageRank within 1e-9.

Usage: python -m tools.eval.spark [--runs N] [--small]
"""

from __future__ import annotations

import argparse
import contextlib
import os
import random
import unittest
from collections.abc import Callable, Iterator
from pathlib import Path

from tests.sim.harness import Guild, MiB, Peer, Shape
from tools.eval.stats import Row, sized, summarise
from tools.matrix.suite import PAGERANK, WORDCOUNT, mounted, no_spark, parts, spark_submit, words

RUNS = 3
RANK_TOLERANCE = 1e-9


class _Holder(unittest.TestCase):
    """a test case only for the harness's assertions and cleanups"""

    def runTest(self) -> None:  # noqa: N802 (unittest's name)
        """never run"""


def links(size: int, seed: int) -> bytes:
    """about `size` bytes of links `page target` among size // 60 pages, targets drawn by a Zipf
    law as the web's in-degrees are"""
    source = random.Random(seed)
    pages = max(size // 60, 2)
    weights = [1 / rank for rank in range(1, pages + 1)]
    targets = source.choices(range(pages), weights, k=size // 12)
    return "".join(f"{source.randrange(pages)} {t}\n" for t in targets).encode()


# each job's script, input and sizes in MiB: (full, under --small) for the small and the large input
JOBS: dict[str, tuple[Path, Callable[[int, int], bytes], tuple[tuple[int, int], ...]]] = {
    "wordcount": (WORDCOUNT, words, ((4, 1), (16, 2))),
    "pagerank": (PAGERANK, links, ((1, 1), (4, 2))),
}


def same(job: str, got: list[str], want: list[str]) -> bool:
    """whether two outputs agree: equal lines, or ranks within RANK_TOLERANCE"""
    if job == "wordcount":
        return got == want
    a, b = (dict(line.split("\t") for line in lines) for lines in (got, want))
    return a.keys() == b.keys() and all(abs(float(a[k]) - float(b[k])) <= RANK_TOLERANCE for k in a)


@contextlib.contextmanager
def guild() -> Iterator[tuple[Guild, Path | None]]:
    """a guild of five keepers with its default client started, and its mount if FUSE is there"""
    holder = _Holder()
    try:
        g = Guild(holder, Shape(peers=[Peer(f"k{i}") for i in range(1, 6)]))
        g.cli("ls")
        yield g, mounted(g, holder, "eval")
    finally:
        holder.doCleanups()


def output(g: Guild, uri: str) -> list[str]:
    """the sorted lines a job saved at `uri`"""
    if not uri.startswith("gfs:"):
        return parts(Path(uri.removeprefix("file://")))
    saved = [e["path"] for e in g.cli("ls", uri.removeprefix("gfs:///") + "/", state="reader")]
    got = "".join(g.get(p, state="reader").decode() for p in saved if "/part-" in p)
    return sorted(got.splitlines())


def spark(runs: int) -> list[Row]:
    missing = no_spark()
    if missing:
        raise RuntimeError(f"Spark cannot run here: {missing}")
    samples: list[Row] = []
    with guild() as (g, mount):
        roots = {"local": (g.dir / "local").as_uri(), "connector": "gfs:///eval"}
        roots |= {"mount": (mount / "eval").as_uri()} if mount else {}
        for job, (script, make, sizes) in JOBS.items():
            for size in (sized(*s) for s in sizes):
                name = f"{job}-{size}MB"
                data = make(size * MiB, size)
                g.local(name, data)
                g.put(data, f"eval/{name}")
                for run in range(runs):
                    want: list[str] = []
                    for way, root in roots.items():
                        out = f"{root}/out-{name}-{way}-{run}"
                        seconds = spark_submit(g, str(script), f"{root}/{name}", out)
                        got = output(g, out)
                        want = want or got
                        if not same(job, got, want):
                            raise RuntimeError(f"{name} {way}: the output differs from the local one's")
                        samples.append({"job": job, "MB": size, "way": way, "seconds": seconds})
    return summarise(samples, ("job", "MB", "way"))


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--runs", type=int, default=RUNS)
    p.add_argument("--small", action="store_true")
    args = p.parse_args()
    os.environ["GFS_EVAL_SMALL"] = "1" if args.small else "0"
    print(__doc__.split("Usage:")[0].strip() + "\n", flush=True)
    rows = spark(args.runs)
    print("| job | MB | way | seconds, median (min to max) |\n|---|---|---|---|")
    for r in rows:
        s = r["seconds"]
        spread = f"{s['median']:.2f} ({s['min']:.2f} to {s['max']:.2f})"
        print(f"| {r['job']} | {r['MB']} | {r['way']} | {spread} |")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
