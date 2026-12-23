"""the edges of the everyday uses: odd names and sizes, every keeper restarted in turn and all at
once, and what the command says when a local file or a path is not what it expects"""

from __future__ import annotations

import unittest

from tests.sim.harness import Guild, Peer, Shape, built, payload

MAX_PATH = 4096  # MAX_PATH_BYTES in core/common/config.hpp
SETTINGS = {
    "redundancy": {"archive_replicas": 3},
    "repair": {"scan_seconds": 1, "archive_delay_seconds": 3600},
}


class EdgeCases(unittest.TestCase):
    def setUp(self) -> None:
        if not built():
            self.skipTest("the gcc preset has not been built")
        self.g = Guild(self, Shape(peers=[Peer(f"k{i}") for i in range(1, 5)], setup=SETTINGS))

    def test_names_and_sizes_at_the_edges(self) -> None:
        g = self.g
        longest = "deep/" + "x" * (MAX_PATH - len("deep/"))
        files = {
            "empty": b"",
            "one byte": b"!",
            "with spaces/and accents/été à Liège.txt": payload(5_000, seed=1),
            "同学/作业.md": payload(3_000, seed=2),
            "trailing.dot./..hidden": payload(100, seed=3),
            longest: payload(2_000, seed=4),
        }
        for path, data in files.items():
            g.put(data, path, state="writer")
        for path, data in files.items():
            self.assertEqual(g.get(path, state="reader"), data, path[:60])
        self.assertEqual({e["path"] for e in g.cli("ls", "", state="reader")}, set(files))
        self.assertEqual([e["size"] for e in g.cli("ls", "empty", state="reader")], [0])
        self.assertEqual(len(g.cli("ls", "同学/", state="reader")), 1)
        self.assertEqual(g.cli("ls", "nothing/here/", state="reader"), [])
        # one byte past the longest path: refused before anything is stored
        stored = g.stored_bytes()
        too_long = g.error("put", str(g.local("in-0")), longest + "y", state="writer")
        self.assertIn(f"path longer than {MAX_PATH} bytes", too_long)
        self.assertEqual(g.stored_bytes(), stored)
        refused = g.error("get", longest + "y", str(g.local("none")), state="reader")
        self.assertTrue(refused.endswith(f"path longer than {MAX_PATH} bytes"), refused[-60:])
        self.assertIn("no such file", g.error("get", "deep/x", str(g.local("none")), state="reader"))
        # a range past the end reads what there is, one that starts at the end nothing, and one
        # that starts past it is an error
        tail = g.get_range("with spaces/and accents/été à Liège.txt", 4_990, 100, state="reader")
        self.assertEqual(tail, files["with spaces/and accents/été à Liège.txt"][4_990:])
        self.assertEqual(g.get_range("one byte", 1, 10, state="reader"), b"")
        past = g.error("get", "one byte", str(g.local("none")), "--offset", "5", state="reader")
        self.assertIn("offset 5 is past its end (1 bytes)", past)
        self.assertEqual(g.get_range("empty", 0, 10, state="reader"), b"")

    def test_every_keeper_restarts_in_turn_then_all_at_once(self) -> None:
        g = self.g
        files = {f"docs/{i}.bin": payload(150_000 + i, seed=40 + i) for i in range(5)}
        for path, data in files.items():
            g.put(data, path, state="writer")
        names = [p.name for p in g.shape.peers]
        # one at a time, with a write and every read while it is down
        for i, name in enumerate(names):
            g.stop(name)
            files[f"docs/during-{name}.bin"] = payload(80_000, seed=60 + i)
            g.put(files[f"docs/during-{name}.bin"], f"docs/during-{name}.bin", state="writer")
            for path, data in files.items():
                self.assertEqual(g.get(path, state="reader"), data, path)
            g.restart(name)
        # all at once, as after a power cut: nothing is in memory only
        for name in names:
            g.stop(name)
        self.assertNotEqual(g.run("ls", "docs/", state="reader").returncode, 0)
        for name in names:
            g.start(name)
        g.wait_until(g.all_reachable, "every keeper to answer again")
        for path, data in files.items():
            self.assertEqual(g.get(path, state="late-reader"), data, path)
        self.assertEqual(len(g.cli("history", "docs/0.bin", state="late-reader")), 1)
        g.wait_until(
            lambda: set(g.health("docs/", state="late-reader").values()) == {"protected"},
            "every file to have all its holders again",
            timeout_s=120,
        )

    def test_the_command_says_what_is_wrong_with_a_local_file_or_a_class(self) -> None:
        g = self.g
        g.put(b"kept", "kept.txt", state="writer")
        missing = g.error("put", str(g.dir / "local" / "not-there"), "x", state="writer")
        self.assertIn("not-there", missing)
        folder = g.dir / "local" / "a-folder"
        folder.mkdir(parents=True)
        self.assertNotEqual(g.run("put", str(folder), "x", state="writer").returncode, 0)
        # a download that cannot be written leaves no half file behind
        blocked = folder / "missing-parent" / "out.bin"
        self.assertNotEqual(g.run("get", "kept.txt", str(blocked), state="writer").returncode, 0)
        self.assertEqual(list(folder.iterdir()), [])
        wrong = g.run("put", str(g.local("in-0")), "x", "--class", "eternal", state="writer")
        self.assertEqual(wrong.returncode, 2)
        self.assertEqual(g.cli("ls", "x", state="writer"), [])
        # the same bytes under the same path again is a new version of the same units
        stored = g.stored_bytes()
        g.put(b"kept", "kept.txt", state="writer")
        self.assertEqual(len(g.cli("history", "kept.txt", state="writer")), 2)
        self.assertEqual(g.stored_bytes(), stored)


if __name__ == "__main__":
    unittest.main()
