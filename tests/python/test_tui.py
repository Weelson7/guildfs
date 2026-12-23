"""the TUI driven by Textual's test harness (App.run_test and its Pilot) against a real guild:
three `guildfs serve` peers and the client backend `guildfs start` runs, on loopback, scratch data
on /dev/shm (tests/os_support.py); each screen is checked through its widgets and an SVG
screenshot's text, saved to $GFS_TUI_SHOTS if set (docs/tui/)
needs Textual and guildfsd from the gcc preset (mingw on Windows), skipped without either"""

from __future__ import annotations

import asyncio
import importlib.util
import json
import os
import shutil
import socket
import subprocess
import sys
import time
import unittest
from collections.abc import Callable
from pathlib import Path
from typing import Any

from tests import os_support
from tests.os_support import GUILDFSD, PYTHONPATH

TEXTUAL = importlib.util.find_spec("textual") is not None
PEERS = 3
TIMEOUT_S = 30.0
MiB = 1 << 20
SETUP = """[modules]
control = local_store
discovery = static_address_book
[redundancy]
erasure_data = 2
erasure_parity = 1
"""

sys.path.insert(0, str(PYTHONPATH))
if TEXTUAL:
    from textual.pilot import Pilot
    from textual.widgets import DataTable, Input, Static

    from guildfs.tui.app import GuildApp, HelpScreen
    from guildfs.tui.dialogs import Confirm, Form
    from guildfs.tui.files import FilesScreen
    from guildfs.tui.graph_view import GraphScreen
    from guildfs.tui.link import Link
    from guildfs.tui.transfers import TransfersScreen


def _guild_toml(ports: list[int]) -> str:
    text = ""
    for i, port in enumerate(ports):
        text += f'[[peer]]\nname = "p{i + 1}"\nhost = "127.0.0.1"\nport = {port}\n'
        text += f"owner = {i}\nregion = {i}\ncapacity = 268435456\nkeeper = true\n"
    return text


def _free_ports(count: int) -> list[int]:
    held = [socket.socket() for _ in range(count)]
    for s in held:
        s.bind(("127.0.0.1", 0))
    ports = [int(s.getsockname()[1]) for s in held]
    for s in held:
        s.close()
    return ports


@unittest.skipUnless(TEXTUAL and GUILDFSD.is_file(), "needs Textual and a built guildfsd")
class Tui(unittest.IsolatedAsyncioTestCase):
    """one guild for every test, each test runs the app on its own"""

    dir: Path
    env: dict[str, str]

    @classmethod
    def setUpClass(cls) -> None:
        cls.dir = os_support.scratch("guildfs-tui-")
        cls.addClassCleanup(shutil.rmtree, cls.dir, True)
        cls.env = {**os.environ, "PYTHONPATH": str(PYTHONPATH), "GUILDFSD": str(GUILDFSD)}
        (cls.dir / "guildfs.ini").write_text(SETUP)
        (cls.dir / "guild.toml").write_text(_guild_toml(_free_ports(PEERS)))
        for i in range(PEERS):
            name = f"p{i + 1}"
            args = ["--data", str(cls.dir / name), "--state", str(cls.dir / f"{name}-state")]
            peer = subprocess.Popen(
                [sys.executable, "-m", "guildfs", *args, "serve", name],
                env=cls.env,
                cwd=cls.dir,
                stdout=subprocess.DEVNULL,
                **os_support.new_group(),
            )
            cls.addClassCleanup(os_support.stop, peer, cls.dir / f"{name}-state", cls.env)
        cls.start_backend(cls.dir / ".guildfs")

    @classmethod
    def start_backend(cls, state: Path) -> None:
        """guildfs start for `state`, stopped when the tests end, killed if it does not stop"""
        done = cls.cli("--state", str(state), "start", "--json")
        pid = int(json_of(done)["pid"])
        cls.addClassCleanup(os_support.kill_tree, pid)
        cls.addClassCleanup(cls.cli, "--state", str(state), "stop")

    @classmethod
    def cli(cls, *args: str) -> subprocess.CompletedProcess[str]:
        cmd = [sys.executable, "-m", "guildfs", *args]
        return subprocess.run(
            cmd, env=cls.env, cwd=cls.dir, capture_output=True, text=True, timeout=90, check=False
        )

    def app(self, state: str = ".guildfs") -> GuildApp:
        return GuildApp(Link(self.dir / state, self.dir / "guildfs.ini"))

    async def asyncSetUp(self) -> None:
        asyncio.get_running_loop().slow_callback_duration = 1.0  # quiet in debug mode

    async def until(self, pilot: Pilot[None], ok: Callable[[], bool], what: str) -> None:
        deadline = time.monotonic() + TIMEOUT_S
        while not ok():
            if time.monotonic() > deadline:
                self.fail(f"timed out waiting for {what}")
            await pilot.pause(0.1)

    async def shot(self, pilot: Pilot[None], name: str) -> str:
        """the screen as SVG text once its tables are measured, saved to $GFS_TUI_SHOTS if set"""
        await pilot.pause(0.3)
        svg = pilot.app.export_screenshot(title=f"guildfs tui: {name}")
        if os.environ.get("GFS_TUI_SHOTS"):
            Path(os.environ["GFS_TUI_SHOTS"], f"{name}.svg").write_text(svg, encoding="utf-8")
        return svg.replace("&#160;", " ")

    def table(self, app: GuildApp, selector: str) -> list[list[str]]:
        t = app.screen.query_one(selector, DataTable)
        return [[str(c) for c in t.get_row_at(i)] for i in range(t.row_count)]

    async def shown(self, pilot: Pilot[None], kind: type[Any], *keys: str) -> None:
        """presses the keys, then waits until a screen of this kind is on top"""
        await pilot.press(*keys)
        await self.until(pilot, lambda: isinstance(pilot.app.screen, kind), kind.__name__)
        await pilot.pause(0.2)

    async def form(self, pilot: Pilot[None], opener: str, values: dict[str, str]) -> None:
        """opens a dialog with a key, fills it and sends it with enter in its last field"""
        await self.shown(pilot, Form, opener)
        for key, value in values.items():
            pilot.app.screen.query_one(f"#{key}", Input).value = value
        pilot.app.screen.query(Input).last().focus()
        await pilot.press("enter")
        await self.until(pilot, lambda: not isinstance(pilot.app.screen, Form), "the dialog")

    async def test_guild_screen_lists_peers_users_and_setup(self) -> None:
        app = self.app()
        async with app.run_test(size=(80, 24)) as pilot:
            await self.until(pilot, lambda: len(self.table(app, "#peer-table")) == PEERS, "peers")
            await self.until(
                pilot, lambda: all(r[1] == "now" for r in self.table(app, "#peer-table")), "pings"
            )
            rows = self.table(app, "#peer-table")
            self.assertEqual([r[0] for r in rows], ["p1", "p2", "p3"])
            self.assertEqual(rows[2][4:8], ["2", "2", "256.0 MiB", "unknown"])
            self.assertIn("backend of", app.sub_title)
            for _ in range(10):  # the footer recomposes as the bindings change: a shot with it
                shown = await self.shot(pilot, "guild")
                if "Refresh" in shown:
                    break
            self.assertIn("256.0 MiB", shown)
            await pilot.press("m")
            await pilot.pause()
            setup = dict((r[0], r[1]) for r in self.table(app, "#setup-table"))
            self.assertEqual(setup["module control"], "local_store")
            self.assertEqual(setup["archive replicas"], "3")
            await self.shown(pilot, HelpScreen, "question_mark")
            self.assertIn("cancel the chosen one", await self.shot(pilot, "help"))
            await pilot.press("q")

    async def test_files_put_get_delete_and_restore(self) -> None:
        data = os.urandom(3 * MiB + 7)
        (self.dir / "in.bin").write_bytes(data)
        app = self.app()
        async with app.run_test(size=(80, 24)) as pilot:
            await self.shown(pilot, FilesScreen, "2")
            await self.form(
                pilot,
                "p",
                {"local": str(self.dir / "in.bin"), "path": "docs/in.bin", "class": "archive"},
            )
            await self.until(
                pilot, lambda: len(app.transfers) > 0 and app.transfers[0].state == "done", "the put"
            )
            await self.until(pilot, lambda: len(self.table(app, "#files")) == 1, "the listing")
            row = self.table(app, "#files")[0]
            self.assertEqual(row[:3], ["docs/in.bin", "v1", "archive"])
            self.assertEqual(row[4], "protected 3/3")
            await pilot.press("i")
            details = app.screen.query_one("#details", Static)
            await self.until(pilot, lambda: "p1, p2, p3" in str(details.content), "the holders")
            self.assertIn("protected 3/3", await self.shot(pilot, "files"))
            await self.form(pilot, "d", {"local": str(self.dir / "out.bin")})
            await self.until(
                pilot, lambda: len(app.transfers) > 1 and app.transfers[1].state == "done", "the get"
            )
            self.assertEqual((self.dir / "out.bin").read_bytes(), data)
            await self.shown(pilot, TransfersScreen, "3")
            await pilot.pause(0.6)
            shown = await self.shot(pilot, "transfers")
            self.assertIn("docs/in.bin", shown)
            self.assertIn("done", shown)
            await pilot.press("e")
            events = app.screen.query_one("#events", Static)
            # the panel shows the backend's last few events: on a busy machine peers that come and
            # go fill it, so what is checked there is that it shows events, and the get with the backend
            await self.until(
                pilot,
                lambda: "docs/in.bin" in str(events.content) or "reachable" in str(events.content),
                "events",
            )
            said = [e for e in app.link.call("events").items if e.get("kind") == "get"]
            self.assertEqual([e["path"] for e in said], ["docs/in.bin"])
            await self.shown(pilot, FilesScreen, "2")
            await self.shown(pilot, Confirm, "x")
            await pilot.press("y")
            await self.until(pilot, lambda: not self.table(app, "#files"), "the deletion")
            await self.form(pilot, "u", {"path": "docs/in.bin"})
            await self.until(pilot, lambda: len(self.table(app, "#files")) == 1, "the restore")

    async def test_transfers_run_together_and_errors_are_said(self) -> None:
        # names no other test's file lies under: a path is a file or a folder, never both
        for name in ("ta", "tb"):
            (self.dir / f"{name}.bin").write_bytes(os.urandom(16 * MiB))
        app = self.app()
        async with app.run_test(size=(80, 24)) as pilot:
            await self.shown(pilot, FilesScreen, "2")
            for name in ("ta", "tb", "missing"):
                await self.form(pilot, "p", {"local": str(self.dir / f"{name}.bin"), "path": name})
            await pilot.press("3")  # the screens answer while both move
            await pilot.press("1", "3")
            await self.until(pilot, lambda: len(app.transfers) == 2, "two transfers")
            await self.until(pilot, lambda: all(t.state == "done" for t in app.transfers), "both puts")
            self.assertTrue(all(len(t.samples) > 0 for t in app.transfers))
            await self.shown(pilot, FilesScreen, "2")
            await self.form(pilot, "d", {"path": "nothing", "local": str(self.dir / "nothing")})
            await self.until(
                pilot, lambda: bool(app.transfers) and app.transfers[-1].state.startswith("failed"), "error"
            )
            self.assertIn("no such file", app.transfers[-1].state)
            self.assertFalse((self.dir / "nothing").exists())

    async def test_a_tick_before_a_screen_is_drawn_changes_nothing(self) -> None:
        app = self.app()
        async with app.run_test(size=(80, 24)) as pilot:
            await self.shown(pilot, FilesScreen, "2")
            app.switch_mode("transfers")
            app.tick()  # before the screen's table is mounted
            await pilot.pause()
            await self.until(pilot, lambda: isinstance(app.screen, TransfersScreen), "the Transfers screen")

    async def test_graph_screen_draws_members_files_and_methods(self) -> None:
        (self.dir / "g.bin").write_bytes(b"graph" * 1000)
        self.cli("put", str(self.dir / "g.bin"), "g/one", "--class", "archive")
        app = self.app()
        async with app.run_test(size=(80, 24)) as pilot:
            await self.shown(pilot, GraphScreen, "4")
            canvas = app.screen.query_one("#canvas", Static)
            await self.until(pilot, lambda: "[1 p1 K]" in str(canvas.content), "the drawing")
            await pilot.press("f")
            await self.until(pilot, lambda: "holds (files" in str(canvas.content), "the files")
            methods = str(app.screen.query_one("#methods", Static).content)
            self.assertIn("Files per peer", methods)
            self.assertIn("a hash over 3 owners cuts 67%", methods)
            self.assertIn("holds (files x peers)", await self.shot(pilot, "graph"))
            await pilot.press("v")
            await pilot.pause()
            listed = self.table(app, "#list")
            self.assertEqual({r[0] for r in listed}, {"root", "peer", "file", "delegates", "holds"})
            # the command gives the same vertices and edges, as JSON and for Graphviz
            graph = json_of(self.cli("graph", "", "--json"))
            self.assertEqual(len(graph["vertices"]) + len(graph["edges"]), len(listed))
            dot = self.cli("graph", "", "--dot").stdout
            self.assertTrue(dot.startswith("digraph guild {"))
            self.assertEqual(dot.count("[style=dotted, label="), sum(r[0] == "holds" for r in listed))
            # what this machine measured: the path to each peer and the bytes each keeps
            peers = [v for v in graph["vertices"] if v["kind"] == "peer"]
            self.assertTrue(all(v["path"] == "direct" for v in peers))
            holds = [e for e in graph["edges"] if e["kind"] == "holds"]
            self.assertEqual(sum(v["holds_bytes"] for v in peers), sum(e["held_bytes"] for e in holds))
            one = [e["held_bytes"] for e in holds if e["from"] == "file:g/one"]
            self.assertEqual(one, [5000] * len(one))
            self.assertTrue(one)
            self.assertIn("held_bytes 5000", " ".join(r[3] for r in listed))
            await pilot.resize_terminal(120, 40)
            await pilot.press("v", "m")
            await pilot.pause()

    async def test_graph_views_show_the_guild_a_file_a_peer_a_member_and_the_design(self) -> None:
        (self.dir / "v.bin").write_bytes(b"view" * 1000)
        self.cli("put", str(self.dir / "v.bin"), "a/view", "--class", "archive")
        app = self.app()
        async with app.run_test(size=(80, 24)) as pilot:
            await self.shown(pilot, GraphScreen, "4")
            canvas = app.screen.query_one("#canvas", Static)

            async def view(key: str, text: str) -> None:
                await pilot.press(key)
                await self.until(pilot, lambda: text in str(canvas.content), text)

            await view("o", "keepers p1, p2, p3")
            await view("l", "File a/view")
            await self.until(pilot, lambda: "1 segments" in str(canvas.content), "the segments")
            self.assertIn("#0 at 0 B, 3.9 KiB: ", str(canvas.content))
            self.assertIn("archive: 3 replicas", str(canvas.content))
            await view("e", "Peer p1")
            await self.until(pilot, lambda: "a/view: 3.9 KiB" in str(canvas.content), "what p1 holds")
            await view("n", "Peer p2")
            await view("u", "Member p1")
            self.assertIn("keep path records", str(canvas.content))
            await view("d", "Design")
            self.assertIn("control     local_store", str(canvas.content))
            await self.shot(pilot, "graph-design")
            await view("g", "[1 p1 K]")
        # the command draws the same views for Graphviz
        dot = self.cli("graph", "--view", "file", "a/view", "--dot").stdout
        self.assertIn('"file:a/view" -> "segment:0" [style=bold]', dot)
        self.assertEqual(dot.count('"segment:0" -> '), 3)
        member = json_of(self.cli("graph", "--view", "member", "p2", "--json"))
        self.assertEqual([e["kind"] for e in member["edges"]], ["delegates"])
        peer = json_of(self.cli("graph", "--view", "peer", "p1", "--json"))
        self.assertIn("file:a/view", {v["id"] for v in peer["vertices"]})

    async def test_snapshot_cache_sync_invite_revoke_and_seal_from_their_forms(self) -> None:
        folder = self.dir / "synced"
        folder.mkdir()
        (folder / "one.txt").write_bytes(b"synced once")
        app = self.app()
        said: list[str] = []
        app.notify = lambda message, **_: said.append(str(message))  # type: ignore[method-assign]

        async def told(text: str) -> None:
            await self.until(pilot, lambda: any(text in m for m in said), text)

        async with app.run_test(size=(80, 24)) as pilot:
            await self.shown(pilot, FilesScreen, "2")
            await self.form(pilot, "y", {"folder": str(folder), "prefix": "cmd/"})
            await told("sync: 1 put, 0 got, 0 deleted")
            await self.form(pilot, "s", {"name": "s1", "prefix": "cmd/"})
            await told("snapshot s1: 1 files")
            await self.form(pilot, "s", {"name": "s1", "action": "restore"})
            await told("snapshot s1: 1 files")
            await self.form(pilot, "s", {"name": "s1", "action": "drop"})
            await told("snapshot s1: dropped")
            await self.form(pilot, "c", {"path": "cmd/one.txt", "peer": "p2"})
            await told("cmd/one.txt cached on p2:")
            await self.form(pilot, "s", {"name": "s2", "action": "keep"})
            await told("snapshot: a name, and an action of take, restore, drop")
            self.cli("init", str(self.dir / "root.id"))
            await pilot.press("1")
            await pilot.pause(0.3)
            await self.form(pilot, "i", {"file": str(self.dir / "m.id"), "by": str(self.dir / "root.id")})
            await told("invite: key ")
            self.assertTrue((self.dir / "m.id").is_file())

            def grew(n: int) -> Callable[[], bool]:
                return lambda: len(said) > n

            # local_store keeps no revocations, and no such guild file: each refusal said in one line
            for key, values, expected in (
                ("v", {"name": "nobody", "at": "+2h"}, "revoke: needs control quorum_store"),
                (
                    "e",
                    {"file": str(self.dir / "nothing.toml"), "by": str(self.dir / "root.id")},
                    "cannot read",
                ),
            ):
                n = len(said)
                await self.form(pilot, key, values)
                await self.until(pilot, grew(n), f"{key} said")
                self.assertIn(expected, said[-1])
                self.assertNotIn("\n", said[-1])

    async def test_a_backend_that_stops_or_never_ran_is_said_and_can_be_started(self) -> None:
        state = self.dir / "second"
        app = self.app("second")
        async with app.run_test(size=(80, 24)) as pilot:
            await self.until(pilot, lambda: "no backend" in app.sub_title, "no backend said")
            await pilot.press("S")
            await self.until(pilot, lambda: app.link.pid != 0, "the start")
            self.addCleanup(os_support.kill_tree, app.link.pid)  # unless it stopped
            self.addCleanup(self.cli, "--state", str(state), "stop")
            await pilot.press("r")
            await self.until(pilot, lambda: "no backend" not in app.sub_title, "connected")
            await pilot.press("2")
            self.cli("--state", str(state), "stop")
            await pilot.press("r")
            await self.until(pilot, lambda: "no backend" in app.sub_title, "the stop said")
            await pilot.press("4", "r", "1", "r")
            await pilot.pause()
            self.assertTrue(app.is_running)


def json_of(done: subprocess.CompletedProcess[str]) -> Any:
    return json.loads(done.stdout)


if __name__ == "__main__":
    unittest.main()
