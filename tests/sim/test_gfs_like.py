"""GFS-like storage: large files cut into segments on replicated chunk servers, a log that grows
through many versions, writers working in parallel, and a chunk server lost and replaced by repair
(Architecture §10, §13.5)"""

from __future__ import annotations

import unittest
from concurrent.futures import ThreadPoolExecutor

from tests.sim.harness import SEGMENT, Guild, MiB, Peer, Shape, built, payload

FAST_REPAIR = {
    "redundancy": {"archive_replicas": 3},
    "repair": {"scan_seconds": 1, "archive_delay_seconds": 2},
}


class GfsLike(unittest.TestCase):
    def setUp(self) -> None:
        if not built():
            self.skipTest("the gcc preset has not been built")
        self.g = Guild(self, Shape(peers=[Peer(f"cs{i}") for i in range(1, 6)], setup=FAST_REPAIR))

    def test_a_file_larger_than_a_segment_survives_losing_chunk_servers(self) -> None:
        g = self.g
        data = payload(SEGMENT + 3 * MiB, seed=3)
        g.put(data, "datasets/crawl.bin")
        self.assertEqual(g.cli("ls", "datasets/")[0]["size"], len(data))
        # a job reads its split without fetching the rest of the dataset
        split = g.get_range("datasets/crawl.bin", SEGMENT - 100, 3 * MiB, state="mapper")
        self.assertEqual(split, data[SEGMENT - 100 : SEGMENT - 100 + 3 * MiB])
        # three of five servers hold each unit; with two down, every segment keeps a holder
        g.stop("cs1")
        g.stop("cs2")
        self.assertEqual(g.get("datasets/crawl.bin"), data)
        # the live servers' repair brings every segment back to three live holders
        g.wait_until(
            lambda: g.health("datasets/") == {"datasets/crawl.bin": "protected"},
            "repair to restore three live holders",
            timeout_s=120,
        )
        self.assertEqual(g.get("datasets/crawl.bin", state="reader"), data)

    def test_an_append_only_log_keeps_every_version(self) -> None:
        g = self.g
        log = b""
        for i in range(1, 11):
            log += f"{i:04d} request served\n".encode() * 50
            self.assertEqual(g.put(log, "logs/frontend.log")["version"], i)
        history = g.cli("history", "logs/frontend.log")
        self.assertEqual([v["version"] for v in history], list(range(1, 11)))
        self.assertEqual([v["size"] for v in history][-1], len(log))
        self.assertEqual(g.get("logs/frontend.log", state="another-reader"), log)

    def test_writers_in_parallel_each_keep_their_file(self) -> None:
        g = self.g
        files = {f"jobs/part-{i:02d}": payload(512 * 1024, seed=10 + i) for i in range(8)}
        with ThreadPoolExecutor(len(files)) as pool:
            done = list(
                pool.map(
                    lambda item: g.put(item[1], item[0], state=f"worker-{item[0][-2:]}"),
                    files.items(),
                )
            )
        self.assertTrue(all(d["version"] == 1 for d in done))
        self.assertEqual(sorted(e["path"] for e in g.cli("ls", "jobs/")), sorted(files))
        for path, data in files.items():
            self.assertEqual(g.get(path, state="checker"), data)


if __name__ == "__main__":
    unittest.main()
