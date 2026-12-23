"""the Guild screen: the members as this machine sees them, its own role, and its setup, read once
it polls the backend's graph without files every POLL_S seconds while shown, which pings each peer
as `guildfs status` does and waits for no transfer
"""

from __future__ import annotations

import time
from typing import Any

from rich.text import Text
from textual.app import ComposeResult
from textual.binding import Binding
from textual.widgets import DataTable, Footer, Header, Static, TabbedContent, TabPane

from guildfs.local import Answer
from guildfs.tui import commands
from guildfs.tui.base import Base
from guildfs.tui.model import GuildGraph
from guildfs.tui.window import human

UNKNOWN = Text("unknown", style="dim")
PEER_COLUMNS = ("Peer", "Seen", "Role", "Address", "Region", "Owner", "Capacity", "Used", "Key")
SETTINGS = {
    "swarm_replicas": "swarm replicas",
    "archive_replicas": "archive replicas",
    "critical_replicas": "critical replicas",
    "erasure_data": "erasure data units",
    "erasure_parity": "erasure parity units",
    "critical_approvals": "critical deletion approvals",
    "repair_scan": "repair scan (s)",
    "archive_delay": "archive repair delay (s)",
    "critical_delay": "critical repair delay (s)",
    "scrub": "scrub interval (s)",
}


def role(v: dict[str, Any], me: str) -> str:
    parts = ["keeper" if v.get("keeper") else "peer"]
    parts += ["relay"] if v.get("relays") else []
    parts += ["learnt"] if v.get("learnt") else []
    parts += ["revoked"] if v.get("revoked") else []
    parts += ["this machine"] if me and v.get("name") == me else []
    return ", ".join(parts)


def _number(v: dict[str, Any], key: str) -> Text | str:
    return str(v[key]) if key in v else UNKNOWN


class GuildScreen(Base):
    POLL_S = 5.0
    BINDINGS = [
        Binding("p", "tab('peers')", "Peers"),
        Binding("u", "tab('users')", "Users"),
        Binding("m", "tab('setup')", "Setup"),
        Binding("i", "command('invite')", "Invite"),
        Binding("v", "command('revoke')", "Revoke"),
        Binding("e", "command('seal')", "Seal"),
    ]

    def __init__(self) -> None:
        super().__init__()
        self.seen: dict[str, float] = {}  # when this TUI last saw each peer answer
        self.setup: Answer | None = None

    def compose(self) -> ComposeResult:
        yield Header()
        yield Static("Asking the backend...", id="machine", markup=False)
        with TabbedContent(initial="peers"):
            with TabPane("Peers", id="peers"):
                yield DataTable(id="peer-table", cursor_type="row", zebra_stripes=True)
            with TabPane("Users", id="users"):
                yield DataTable(id="user-table", cursor_type="row")
            with TabPane("Setup", id="setup"):
                yield DataTable(id="setup-table", cursor_type="row")
        yield Footer()

    def on_mount(self) -> None:
        super().on_mount()
        self.query_one("#peer-table", DataTable).add_columns(*PEER_COLUMNS)
        self.query_one("#user-table", DataTable).add_columns("User", "Approver", "Key")
        self.query_one("#setup-table", DataTable).add_columns("Setting", "Value")

    def action_tab(self, tab: str) -> None:
        self.query_one(TabbedContent).active = tab
        self.query_one(f"#{tab}-table").focus()

    def action_command(self, name: str) -> None:
        commands.ask(self, name)

    def action_reload(self) -> None:
        link = self.guild.link

        def job() -> tuple[GuildGraph, Answer]:
            setup = self.setup or link.call("setup")
            return GuildGraph.of(link.call("graph").items), setup

        self.background(job, self.show)

    def show(self, got: tuple[GuildGraph, Answer]) -> None:
        g, self.setup = got
        about = self.guild.link.about
        me = str(about.get("peer", ""))
        mine = next((v for v in g.of_kind("peer") if me and v.get("name") == me), None)
        line = f"This machine: peer {me} ({role(mine, '')})" if mine else "This machine: no peer"
        line += f", client as {about.get('user') or about.get('identity') or 'the guild'}"
        if not about.get("client"):
            line += " (no client: it cannot read or write files)"
        self.query_one("#machine", Static).update(f"{line}\nState directory {about.get('state')}")
        self._peers(g, me)
        self._users(g, str(about.get("user", "")))
        self._setup(self.setup)

    def _seen(self, v: dict[str, Any]) -> Text:
        if v.get("reachable"):
            self.seen[v["id"]] = time.time()
            return Text("now", style="green")
        when = self.seen.get(v["id"])
        last = time.strftime("%H:%M:%S", time.localtime(when)) if when else "not yet"
        return Text(f"no, last {last}", style="red")

    def _peers(self, g: GuildGraph, me: str) -> None:
        t = self.query_one("#peer-table", DataTable)
        at = t.cursor_row
        t.clear()
        for v in g.of_kind("peer"):
            capacity = human(v["capacity"]) if "capacity" in v else UNKNOWN
            row = [g.label(v["id"]), self._seen(v), role(v, me), v.get("address") or UNKNOWN]
            row += [_number(v, "region"), _number(v, "owner"), capacity, UNKNOWN, v["id"][:8]]
            t.add_row(*row, key=v["id"])
        t.move_cursor(row=at)

    def _users(self, g: GuildGraph, me: str) -> None:
        t = self.query_one("#user-table", DataTable)
        t.clear()
        for v in g.of_kind("user"):
            name = f"{v['name']} (this machine)" if v["name"] == me else v["name"]
            approver = "yes" if v.get("approver") else "no"
            t.add_row(name, approver + (", revoked" if v.get("revoked") else ""), v["id"][:8])

    def _setup(self, setup: Answer) -> None:
        t = self.query_one("#setup-table", DataTable)
        t.clear()
        for m in setup.items:
            t.add_row(f"module {m['name']}", m["implementation"])
        for key, label in SETTINGS.items():
            t.add_row(label, str(setup.last.get(key, "unknown")))
        t.add_row("peer data", str(setup.last.get("data") or "none"))
        for key in ("guild", "identity"):
            t.add_row(key, str(self.guild.link.about.get(key) or "none"))
