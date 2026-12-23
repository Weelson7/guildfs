"""guildfs sync (cli/guildfs/sync.py) against a client double that keeps files in a dict."""

from __future__ import annotations

import os
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "cli"))
from guildfs.sync import Pair, sync


class FakeClient:
    """put, get, ls and rm as guildfs.local.Backend has them, over {path: (version, bytes)}."""

    def __init__(self) -> None:
        self.files: dict[str, tuple[int, bytes]] = {}

    def put(self, local: Path, path: str, storage_class: str) -> int:
        version = self.files.get(path, (0, b""))[0] + 1
        self.files[path] = (version, local.read_bytes())
        return version

    def get(self, path: str, local: Path) -> None:
        local.write_bytes(self.files[path][1])

    def ls(self, prefix: str) -> list[dict[str, Any]]:
        listed = sorted(self.files.items())
        return [{"path": p, "version": v, "kind": "file"} for p, (v, _) in listed if p.startswith(prefix)]

    def rm(self, path: str) -> None:
        del self.files[path]


class SharedClient(FakeClient):
    """one more connection to a FakeClient: the same files, and a count of how many were opened"""

    def __init__(self, first: FakeClient, opened: list[int]) -> None:
        super().__init__()
        self.files = first.files
        self.closed = False
        self.broken = False
        opened.append(1)

    def put(self, local: Path, path: str, storage_class: str) -> int:
        if self.broken:
            raise RuntimeError("the backend closed the connection")
        return super().put(local, path, storage_class)

    def close(self) -> None:
        self.closed = True


class Sync(unittest.TestCase):
    def setUp(self) -> None:
        self.dir = tempfile.TemporaryDirectory()
        root = Path(self.dir.name)
        self.folder, self.state = root / "folder", root / "state"
        self.folder.mkdir()
        self.client = FakeClient()

    def tearDown(self) -> None:
        self.dir.cleanup()

    def run_pass(self) -> tuple[int, int, int]:
        c = sync(self.client, Pair(self.folder, "docs", self.state))  # type: ignore[arg-type]
        return c.put, c.got, c.deleted

    def test_many_files_go_several_at_a_time_each_worker_on_its_own_connection(self) -> None:
        for i in range(40):
            (self.folder / f"f{i}.txt").write_text(str(i))
        opened: list[int] = []
        clients: list[SharedClient] = []
        broken = False

        def connect() -> SharedClient:
            clients.append(SharedClient(self.client, opened))
            clients[-1].broken = broken
            return clients[-1]

        pair = Pair(self.folder, "docs", self.state, connect=connect)  # type: ignore[arg-type]
        self.assertEqual(sync(self.client, pair).put, 40)  # type: ignore[arg-type]
        self.assertEqual(self.client.files["docs/f17.txt"][1], b"17")
        self.assertGreaterEqual(len(opened), 1)
        self.assertLessEqual(len(opened), 8)
        self.assertTrue(all(c.closed for c in clients))
        self.assertEqual(sync(self.client, pair).put, 0)  # type: ignore[arg-type]
        # a failure in one file ends the pass with its error, and the connections are closed
        (self.folder / "f3.txt").write_text("changed")
        (self.folder / "f4.txt").write_text("changed")
        broken = True
        with self.assertRaisesRegex(RuntimeError, "closed the connection"):
            sync(self.client, pair)  # type: ignore[arg-type]
        self.assertTrue(all(c.closed for c in clients))
        broken = False
        self.assertEqual(sync(self.client, pair).put, 2)  # type: ignore[arg-type]

    def test_both_ways_and_deletions(self) -> None:
        (self.folder / "a.txt").write_text("a")
        (self.folder / "sub").mkdir()
        (self.folder / "sub" / "b.txt").write_text("b")
        self.assertEqual(self.run_pass(), (2, 0, 0))
        self.assertEqual(self.client.files["docs/sub/b.txt"][1], b"b")
        self.assertEqual(self.run_pass(), (0, 0, 0))  # nothing changed
        self.client.files["docs/c.txt"] = (1, b"c")
        self.client.files["docs/a.txt"] = (2, b"a2")
        self.assertEqual(self.run_pass(), (0, 2, 0))
        self.assertEqual((self.folder / "a.txt").read_text(), "a2")
        (self.folder / "c.txt").unlink()
        del self.client.files["docs/sub/b.txt"]
        self.assertEqual(self.run_pass(), (0, 0, 2))
        self.assertNotIn("docs/c.txt", self.client.files)
        self.assertFalse((self.folder / "sub" / "b.txt").exists())

    @unittest.skipIf(sys.platform == "win32", "links and modes as POSIX has them")
    def test_a_link_out_of_the_folder_and_an_unreadable_file_are_skipped_and_named(self) -> None:
        outside = Path(self.dir.name) / "secret"
        outside.write_text("not chosen")
        (self.folder / "a.txt").write_text("a")
        (self.folder / "inside").symlink_to(self.folder / "a.txt")
        (self.folder / "link-out").symlink_to(outside)
        (self.folder / "locked").write_text("x")
        (self.folder / "locked").chmod(0)
        c = sync(self.client, Pair(self.folder, "docs", self.state))  # type: ignore[arg-type]
        named = ["link-out"] + ([] if os.geteuid() == 0 else ["locked"])  # root reads any mode
        self.assertEqual(c.skipped, named)
        self.assertEqual(c.put, 4 - len(named))
        self.assertNotIn("docs/link-out", self.client.files)
        self.assertEqual(self.client.files["docs/inside"][1], b"a")

    def test_a_missing_or_emptied_folder_deletes_nothing(self) -> None:
        for name in ("a.txt", "b.txt"):
            (self.folder / name).write_text(name)
        self.assertEqual(self.run_pass(), (2, 0, 0))
        # the folder renamed away, as a disk that is not mounted: an error, and the guild keeps all
        away = self.folder.rename(self.folder.with_name("away"))
        with self.assertRaisesRegex(RuntimeError, "is no folder"):
            self.run_pass()
        # an empty folder in its place looks the same as every file deleted
        self.folder.mkdir()
        with self.assertRaisesRegex(RuntimeError, "is empty and 2 files were synced from it before"):
            self.run_pass()
        self.assertEqual(sorted(self.client.files), ["docs/a.txt", "docs/b.txt"])
        # said to be emptied on purpose, the files go from the guild
        pair = Pair(self.folder, "docs", self.state, emptied=True)
        done = sync(self.client, pair)  # type: ignore[arg-type]
        self.assertEqual((done.put, done.got, done.deleted), (0, 0, 2))
        self.assertEqual(self.client.files, {})
        self.assertTrue((away / "a.txt").exists())

    def test_a_change_on_both_sides_is_put_from_the_folder(self) -> None:
        (self.folder / "a.txt").write_text("a")
        self.run_pass()
        self.client.files["docs/a.txt"] = (2, b"theirs")
        (self.folder / "a.txt").write_text("mine, longer")
        self.assertEqual(self.run_pass(), (1, 0, 0))
        self.assertEqual(self.client.files["docs/a.txt"], (3, b"mine, longer"))

    def test_guild_paths_outside_the_folder_are_left_alone(self) -> None:
        for path in ("docs/../evil.txt", "docs//x", "docs/notes.part", "docsx/a.txt"):
            self.client.files[path] = (1, b"x")
        self.client.files["docs/ok.txt"] = (1, b"ok")
        self.assertEqual(self.run_pass(), (0, 1, 0))
        self.assertEqual(sorted(p.name for p in self.folder.rglob("*")), ["ok.txt"])
        self.assertFalse((self.folder.parent / "evil.txt").exists())
        self.assertEqual(self.run_pass(), (0, 0, 0))  # and never deleted from the guild
        self.assertIn("docs/notes.part", self.client.files)

    def test_a_damaged_index_counts_as_none(self) -> None:
        (self.folder / "a.txt").write_text("a")
        self.run_pass()
        for index in self.state.glob("sync-*.json"):
            index.write_text("{not json")
        self.assertEqual(self.run_pass(), (1, 0, 0))
        self.assertEqual(self.run_pass(), (0, 0, 0))


if __name__ == "__main__":
    unittest.main()
