"""experiments on a guild of `guildfs serve` processes on loopback (the sim harness, scratch data on
/dev/shm): throughput and storage overhead per redundancy scheme and cipher, and the time a lost
holder's files take to be protected again per repair delay; times include starting the guildfs
command (about 0.3 s), which the sizes below keep small"""

from __future__ import annotations

import contextlib
import time
import unittest
from collections.abc import Callable, Iterator

from tests.sim.harness import Guild, MiB, Peer, Shape, payload
from tools.eval.stats import Row, summarise

FILE_BYTES = 48 * MiB
VARIANTS = {
    "replication x3, plain": {"redundancy": "replication"},
    "replication x3, xchacha": {"cipher": "xchacha", "redundancy": "replication"},
    "replication x3, aegis": {"cipher": "aegis", "redundancy": "replication"},
    "erasure 4+2, xchacha": {"cipher": "xchacha", "redundancy": "erasure"},
}
# the default code, which the scenarios' guilds are too small for
CODE = {"erasure_data": 4, "erasure_parity": 2}
DELAYS_S = (2, 5, 10)
REPAIR_FILES = 8
REPAIR_FILE_BYTES = 2 * MiB
REPAIR_TIMEOUT_S = 180


class _Holder(unittest.TestCase):
    """a test case only for the harness's assertions and cleanups"""

    def runTest(self) -> None:  # noqa: N802 (unittest's name)
        """never run"""


@contextlib.contextmanager
def guild(shape: Shape) -> Iterator[Guild]:
    holder = _Holder()
    try:
        yield Guild(holder, shape)
    finally:
        holder.doCleanups()


def _timed(f: Callable[[], object]) -> float:
    start = time.monotonic()
    f()
    return time.monotonic() - start


def _throughput_once(variant: str, run: int) -> Row:
    peers = [Peer(f"p{i}", region=i) for i in range(6)]
    with guild(Shape(peers=peers, setup={"modules": VARIANTS[variant], "redundancy": CODE})) as g:
        data = payload(FILE_BYTES, seed=run)
        put_s = _timed(lambda: g.put(data, "eval/file"))
        stored = g.stored_bytes()
        got: list[bytes] = []
        get_s = _timed(lambda: got.append(g.get("eval/file", state="reader")))
        if got[0] != data:
            raise RuntimeError(f"{variant}: the file read back differs")
    return {
        "variant": variant,
        "put_MBps": FILE_BYTES / put_s / 1e6,
        "get_MBps": FILE_BYTES / get_s / 1e6,
        "stored_per_byte": stored / FILE_BYTES,
    }


def throughput(runs: int) -> list[Row]:
    samples: list[Row] = []
    for r in range(runs):
        samples += [_throughput_once(variant, r) for variant in VARIANTS]
    return summarise(samples, ("variant",))


def _all_protected(g: Guild) -> bool:
    return set(g.health("eval/").values()) == {"protected"}


def _repair_once(delay_s: int, run: int) -> Row:
    settings: dict[str, dict[str, object]] = {
        "modules": {"redundancy": "replication"},
        "redundancy": {"archive_replicas": 3},
        "repair": {"scan_seconds": 1, "archive_delay_seconds": delay_s},
    }
    with guild(Shape(peers=[Peer(f"k{i}") for i in range(5)], setup=settings)) as g:
        for i in range(REPAIR_FILES):
            g.put(payload(REPAIR_FILE_BYTES, seed=100 * run + i), f"eval/{i}")
        g.wait_until(lambda: _all_protected(g), "the files to be written")
        killed = time.monotonic()
        g.stop("k0")
        detected = g.wait_until(lambda: not _all_protected(g), "the loss to be seen")
        g.wait_until(lambda: _all_protected(g), "the repair", timeout_s=REPAIR_TIMEOUT_S)
        return {
            "delay_s": delay_s,
            "detected_s": detected,
            "protected_again_s": time.monotonic() - killed,
            "after_delay_s": time.monotonic() - killed - delay_s,
        }


def repair_delays(runs: int) -> list[Row]:
    samples: list[Row] = []
    for r in range(runs):
        samples += [_repair_once(delay, r) for delay in DELAYS_S]
    return summarise(samples, ("delay_s",))
