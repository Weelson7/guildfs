"""guildfs tui: a full-screen client of this machine's backend, on Textual
five screens, each a key away: the guild's members, the files, the transfers this TUI started, the
guild as a graph, and the keys; the backend is reached as the guildfs command reaches it
(guildfs.local), and when none answers the header says so and S starts one
"""

from __future__ import annotations

import contextlib
import time
from functools import partial
from pathlib import Path

from textual.app import App, ComposeResult
from textual.binding import Binding
from textual.widgets import DataTable, Footer, Header

from guildfs.local import BackendError, NoBackendError
from guildfs.tui.base import Base
from guildfs.tui.dialogs import Confirm
from guildfs.tui.files import FilesScreen
from guildfs.tui.graph_view import GraphScreen
from guildfs.tui.guild import GuildScreen
from guildfs.tui.link import ERRORS, Link, Transfer
from guildfs.tui.transfers import TransfersScreen

TICK_S = 0.5
KEYS = (
    ("1 2 3 4", "everywhere", "Guild, Files, Transfers, Graph"),
    ("?", "everywhere", "these keys"),
    ("r", "every screen", "ask the backend again"),
    ("S", "everywhere", "start the backend (guildfs start)"),
    ("q", "everywhere", "quit, cancelling transfers in flight"),
    ("tab", "everywhere", "the next part of a screen; escape leaves a field"),
    ("arrows, pages", "tables, drawing", "move, scroll"),
    ("p u m", "Guild", "peers, users, this machine's setup"),
    ("enter, i", "Files", "a file's history and holders"),
    ("p d", "Files", "put a local file, get a file to a local path"),
    ("x u", "Files", "delete a file (asks first), restore one"),
    ("/", "Files", "list under a prefix"),
    ("s c y", "Files", "snapshot (take, restore, drop), cache a file on a peer, sync a folder once"),
    ("i v e", "Guild", "invite a member, revoke one (--at forms), seal the guild file"),
    ("c x", "Transfers", "cancel the chosen one, clear the finished"),
    ("g o l e u d", "Graph", "drawing, guild, a file's segments, a peer, a member, design"),
    ("n N", "Graph", "the next or previous file, peer or member"),
    ("f v m", "Graph", "files on or off, drawing or list, methods panel"),
    ("escape", "dialogs", "cancel"),
)


class HelpScreen(Base):
    def compose(self) -> ComposeResult:
        yield Header()
        yield DataTable(id="keys", cursor_type="row", zebra_stripes=True)
        yield Footer()

    def on_mount(self) -> None:
        super().on_mount()
        keys = self.query_one(DataTable)
        keys.add_columns("Key", "Where", "Does")
        keys.add_rows(KEYS)


class GuildApp(App[None]):
    CSS_PATH = "app.tcss"
    TITLE = "GuildFS"
    MODES = {
        "guild": GuildScreen,
        "files": FilesScreen,
        "transfers": TransfersScreen,
        "graph": GraphScreen,
        "help": HelpScreen,
    }
    BINDINGS = [
        Binding("1", "switch_mode('guild')", "Guild"),
        Binding("2", "switch_mode('files')", "Files"),
        Binding("3", "switch_mode('transfers')", "Transfers"),
        Binding("4", "switch_mode('graph')", "Graph"),
        Binding("question_mark", "switch_mode('help')", "Keys"),
        Binding("S", "start", "Start backend", show=False),
        Binding("q", "leave", "Quit"),
    ]

    def __init__(self, link: Link) -> None:
        super().__init__()
        self.link = link
        self.transfers: list[Transfer] = []
        self.connected: bool | None = None  # unknown until the first answer

    def on_mount(self) -> None:
        self.sub_title = f"backend of {self.link.state}"
        self.set_interval(TICK_S, self.tick)
        self.switch_mode("guild")

    def found(self) -> None:
        if not self.connected:
            peer = self.link.about.get("peer") or "no peer"
            self.sub_title = f"backend of {self.link.state}, {peer}"
        self.connected = True

    def failed(self, e: Exception) -> None:
        """a request that failed: the backend gone, or an operation it refused"""
        gone = isinstance(e, (NoBackendError, OSError)) or (
            isinstance(e, BackendError) and e.code == "closed"
        )
        if not gone:
            self.notify(str(e), title="failed", severity="error", timeout=10)
        elif self.connected is not False:
            self.connected = False
            self.sub_title = "no backend: press S to start it"
            self.notify(f"{e}. Press S to start one here.", title="no backend", severity="error")

    def action_start(self) -> None:
        def job() -> None:
            try:
                pid = self.link.start()
            except ERRORS as e:
                self.call_from_thread(self.failed_start, str(e))
                return
            self.call_from_thread(self.started, pid)

        self.notify("starting the backend...")
        self.run_worker(job, thread=True, group="start", exit_on_error=False)

    def failed_start(self, why: str) -> None:
        self.notify(why, title="could not start the backend", severity="error", timeout=10)

    def started(self, pid: int) -> None:
        self.notify(f"backend of {self.link.state} running, process {pid}")
        self.reload(Base)

    def transfer(self, t: Transfer) -> None:
        self.transfers.append(t)
        self.notify(f"{t.kind} {t.path}: in Transfers (3)")
        self.run_worker(partial(self._move, t), thread=True, group="transfers", exit_on_error=False)

    def _move(self, t: Transfer) -> None:
        t.run(self.link)
        with contextlib.suppress(RuntimeError):  # the app closed meanwhile
            self.call_from_thread(self.moved, t)

    def moved(self, t: Transfer) -> None:
        bad = t.state.startswith("failed")
        self.notify(f"{t.kind} {t.path}: {t.state}", severity="error" if bad else "information")
        self.reload(FilesScreen)

    def tick(self) -> None:
        now = time.monotonic()
        for t in self.transfers:
            t.sample(now)
        self.reload(TransfersScreen)

    def reload(self, kind: type[Base]) -> None:
        """reloads the screen shown if it is of this kind; none is shown while the app closes"""
        shown = self.screen_stack[-1] if self.screen_stack else None
        if isinstance(shown, kind):
            shown.reload_drawn()

    def action_leave(self) -> None:
        moving = [t for t in self.transfers if t.state in ("waiting", "moving")]
        if not moving:
            self.exit()
            return
        question = f"{len(moving)} transfers are in flight. Quit and cancel them?"
        self.push_screen(Confirm(question), lambda yes: self.exit() if yes else None)

    def on_unmount(self) -> None:
        """ends the transfers and requests still in flight, so no thread outlives the app"""
        for t in self.transfers:
            t.cancel()
        self.link.close_all()


def run(state: Path, setup: Path) -> int:
    GuildApp(Link(state, setup)).run()
    return 0
