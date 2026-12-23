"""personal backup and sync (Dropbox-like): a folder of many small files backed up from one
device and restored on another, changes seen across devices, and a deletion undone"""

from __future__ import annotations

import unittest
from pathlib import Path
from typing import Any

from tests.sim.harness import Guild, Peer, Shape, built, payload

FOLDER = {
    **{f"photos/2026/trip/img-{i:03d}.jpg": payload(30_000 + i * 997, seed=100 + i) for i in range(10)},
    **{f"documents/taxes/{y}.pdf": payload(12_000, seed=y) for y in range(2020, 2026)},
    "documents/notes.md": b"# notes\n",
    "empty.txt": b"",
}


class PersonalBackup(unittest.TestCase):
    def setUp(self) -> None:
        if not built():
            self.skipTest("the gcc preset has not been built")
        self.g = Guild(self, Shape(peers=[Peer(f"p{i}") for i in range(1, 4)]))

    def test_a_folder_is_backed_up_listed_by_prefix_and_restored_elsewhere(self) -> None:
        g = self.g
        for path, data in FOLDER.items():
            g.put(data, path, state="laptop")
        self.assertEqual(len(g.cli("ls", "photos/2026/", state="phone")), 10)
        self.assertEqual(len(g.cli("ls", "documents/", state="phone")), 7)
        for path, data in FOLDER.items():
            self.assertEqual(g.get(path, state="new-laptop"), data, path)
        # backing the folder up again, under a dated prefix, stores no new units
        stored = g.stored_bytes()
        for path, data in FOLDER.items():
            g.put(data, "backups/2026-10-28/" + path, state="laptop")
        self.assertEqual(g.stored_bytes(), stored)
        self.assertEqual(len(g.cli("ls", "backups/", state="phone")), len(FOLDER))

    def test_devices_see_each_others_changes_and_a_deletion_is_undone(self) -> None:
        g = self.g
        g.put(b"v1 from the laptop", "notes/todo.txt", state="laptop")
        self.assertEqual(g.get("notes/todo.txt", state="phone"), b"v1 from the laptop")
        self.assertEqual(g.put(b"v2 from the phone", "notes/todo.txt", state="phone")["version"], 2)
        self.assertEqual(g.get("notes/todo.txt", state="laptop"), b"v2 from the phone")
        self.assertTrue(g.cli("rm", "notes/todo.txt", state="laptop")["deleted"])
        self.assertEqual(g.cli("ls", "notes/", state="phone"), [])
        self.assertEqual(g.cli("restore", "notes/todo.txt", state="phone")["version"], 4)
        self.assertEqual(g.get("notes/todo.txt", state="laptop"), b"v2 from the phone")
        self.assertEqual(len(g.cli("history", "notes/todo.txt", state="laptop")), 4)

    def test_two_devices_keep_a_folder_in_step_through_sync(self) -> None:
        g = self.g
        laptop, desktop = g.dir / "laptop-docs", g.dir / "desktop-docs"
        files = {k: v for k, v in FOLDER.items() if k.startswith("documents/")}
        for path, data in files.items():
            (laptop / path).parent.mkdir(parents=True, exist_ok=True)
            (laptop / path).write_bytes(data)
        desktop.mkdir()

        def sync(folder: Path, state: str) -> dict[str, int]:
            done: dict[str, Any] = g.cli("sync", str(folder), "synced/", state=state)
            self.assertEqual(done.pop("skipped"), [])  # no link out of the folder, nothing unreadable
            return done

        def tree(folder: Path) -> dict[str, bytes]:
            return {
                p.relative_to(folder).as_posix(): p.read_bytes() for p in folder.rglob("*") if p.is_file()
            }

        self.assertEqual(sync(laptop, "laptop"), {"put": len(files), "got": 0, "deleted": 0})
        self.assertEqual(sync(desktop, "desktop"), {"put": 0, "got": len(files), "deleted": 0})
        self.assertEqual(tree(desktop), files)
        # nothing changed: a second pass moves nothing
        self.assertEqual(sync(laptop, "laptop"), {"put": 0, "got": 0, "deleted": 0})
        # an edit and a new file on the desktop, a deletion on the laptop
        (desktop / "documents/notes.md").write_bytes(b"# notes\nmore\n")
        (desktop / "documents/new.txt").write_bytes(b"new")
        (laptop / "documents/taxes/2020.pdf").unlink()
        self.assertEqual(sync(desktop, "desktop")["put"], 2)
        changed = sync(laptop, "laptop")
        self.assertEqual((changed["got"], changed["deleted"]), (2, 1))
        self.assertEqual(sync(desktop, "desktop")["deleted"], 1)
        self.assertEqual(tree(laptop), tree(desktop))
        self.assertNotIn("documents/taxes/2020.pdf", tree(desktop))
        self.assertEqual(tree(laptop)["documents/notes.md"], b"# notes\nmore\n")
        # the deletion is a deletion in the guild too, and can be undone there
        self.assertNotIn("synced/documents/taxes/2020.pdf", [e["path"] for e in g.cli("ls", "synced/")])
        g.cli("restore", "synced/documents/taxes/2020.pdf")
        self.assertEqual(sync(desktop, "desktop")["got"], 1)


if __name__ == "__main__":
    unittest.main()
