"""resilience: a cold archive that loses most of its servers, a guild whose members come and go
while it is used, and disks that fill up (Architecture §11.2, §17)"""

from __future__ import annotations

import unittest

from tests.sim.harness import Guild, MiB, Peer, Shape, built, payload

ROUNDS = 5


class ColdArchive(unittest.TestCase):
    def setUp(self) -> None:
        if not built():
            self.skipTest("the gcc preset has not been built")

    def test_every_archived_file_reads_with_two_of_five_servers_gone(self) -> None:
        g = Guild(
            self,
            Shape(
                peers=[Peer(f"vault{i}") for i in range(1, 6)],
                # three data and two parity units, one on each of the five: any three rebuild a file
                setup={"redundancy": {"erasure_data": 3, "erasure_parity": 2}},
            ),
        )
        files = {f"archive/{y}.tar": payload(200_000, seed=y) for y in range(2019, 2025)}
        for path, data in files.items():
            g.put(data, path)
        g.stop("vault2")
        g.stop("vault4")
        for path, data in files.items():
            self.assertEqual(g.get(path, state="auditor"), data, path)
        self.assertTrue(set(g.health("archive/").values()) <= {"protected", "at risk"})


class Churn(unittest.TestCase):
    def setUp(self) -> None:
        if not built():
            self.skipTest("the gcc preset has not been built")

    def test_files_stay_readable_while_members_leave_and_come_back(self) -> None:
        settings = {"repair": {"scan_seconds": 1, "archive_delay_seconds": 1}}
        g = Guild(self, Shape(peers=[Peer(f"m{i}") for i in range(1, 6)], setup=settings))
        written: dict[str, bytes] = {}
        for r in range(ROUNDS):
            leaving = f"m{r % 5 + 1}"
            g.stop(leaving)
            path = f"churn/round-{r}"
            written[path] = payload(100_000, seed=500 + r)
            g.put(written[path], path, state=f"device-{r % 2}")
            for p, data in written.items():
                self.assertEqual(g.get(p, state="reader"), data, p)
            g.restart(leaving)
        g.wait_until(
            lambda: set(g.health("churn/").values()) == {"protected"},
            "every file to have all its holders again",
            timeout_s=120,
        )


class FullDisks(unittest.TestCase):
    def setUp(self) -> None:
        if not built():
            self.skipTest("the gcc preset has not been built")

    def test_a_full_guild_refuses_a_write_clearly_and_keeps_what_it_has(self) -> None:
        g = Guild(
            self,
            Shape(
                peers=[Peer(f"small{i}", capacity=4 * MiB) for i in range(1, 4)],
            ),
        )
        # two data units and one parity unit: each peer takes half of a file
        kept = payload(5 * MiB, seed=7)
        g.put(kept, "media/first.mkv")
        message = g.error(
            "put",
            str(g.local("second", payload(5 * MiB, seed=8))),
            "media/second.mkv",
            "--class",
            "archive",
        )
        self.assertIn("put media/second.mkv", message)
        self.assertEqual([e["path"] for e in g.cli("ls", "media/")], ["media/first.mkv"])
        self.assertEqual(g.get("media/first.mkv"), kept)


if __name__ == "__main__":
    unittest.main()
