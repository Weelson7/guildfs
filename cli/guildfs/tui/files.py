"""the Files screen: the files under a prefix with their health, one file's history and holders,
and the actions on them; it lists when shown, on r, and after each action or finished transfer,
and never polls, since a listing reads the path records from a quorum of keepers
"""

from __future__ import annotations

from functools import partial
from pathlib import Path
from typing import Any

from rich.text import Text
from textual.app import ComposeResult
from textual.binding import Binding
from textual.widgets import DataTable, Footer, Header, Input, Static

from guildfs.local import Answer
from guildfs.tui import commands
from guildfs.tui.base import Base
from guildfs.tui.dialogs import Answers, Confirm, Form
from guildfs.tui.link import Transfer
from guildfs.tui.model import GuildGraph
from guildfs.tui.window import human

CLASSES = ("swarm", "archive", "critical")
HEALTH = {"protected": "green", "at risk": "red", "unavailable": "bold red"}


# the holders a class aims for: its replicas, or every erasure unit under erasure
def target(setup: Answer, storage_class: str) -> int:
    erasure = {"name": "redundancy", "implementation": "erasure"} in setup.items
    if erasure and storage_class != "swarm":
        return int(setup.last["erasure_data"]) + int(setup.last["erasure_parity"])
    return int(setup.last.get(f"{storage_class}_replicas", 0))


def health(e: dict[str, Any], setup: Answer) -> Text:
    holders = f"{e.get('holders', '?')}/{target(setup, e['storage_class'])}"
    conflict = f", {e['versions']} versions" if e.get("versions", 1) > 1 else ""
    stale = "" if e.get("complete", True) else ", maybe stale"
    style = HEALTH.get(e["health"], "")
    return Text(f"{e['health']} {holders}{conflict}{stale}", style=style)


class FilesScreen(Base):
    AUTO_FOCUS = "DataTable"
    BINDINGS = [
        Binding("escape", "leave_prefix", "Table", show=False),
        Binding("i", "details", "Details"),
        Binding("p", "put", "Put"),
        Binding("d", "get", "Get"),
        Binding("x", "rm", "Delete"),
        Binding("u", "restore", "Restore"),
        Binding("slash", "prefix", "Prefix"),
        Binding("s", "command('snapshot')", "Snapshot"),
        Binding("c", "command('cache')", "Cache"),
        Binding("y", "command('sync')", "Sync"),
    ]

    def __init__(self) -> None:
        super().__init__()
        self.setup: Answer | None = None

    def compose(self) -> ComposeResult:
        yield Header()
        yield Input(placeholder="prefix, empty for every file; enter lists", id="prefix")
        yield DataTable(id="files", cursor_type="row", zebra_stripes=True)
        yield Static("Enter or i on a file shows its history and holders.", id="details", markup=False)
        yield Footer()

    def on_mount(self) -> None:
        super().on_mount()
        self.query_one(DataTable).add_columns("Path", "Version", "Class", "Size", "Health")

    def selected(self) -> str:
        t = self.query_one(DataTable)
        if not t.row_count:
            return ""
        return str(t.coordinate_to_cell_key(t.cursor_coordinate).row_key.value)

    def action_command(self, name: str) -> None:
        commands.ask(self, name, self.selected())

    def action_reload(self) -> None:
        link, prefix = self.guild.link, self.query_one(Input).value.strip()

        def job() -> tuple[list[dict[str, Any]], Answer]:
            return link.call("ls", prefix=prefix).items, self.setup or link.call("setup")

        self.background(job, self.show)

    def show(self, got: tuple[list[dict[str, Any]], Answer]) -> None:
        entries, self.setup = got
        t = self.query_one(DataTable)
        at = t.cursor_row
        t.clear()
        for e in entries:
            row = (e["path"], f"v{e['version']}", e["storage_class"], human(e["size"]))
            t.add_row(*row, health(e, self.setup), key=e["path"])
        t.move_cursor(row=at)
        if not entries:
            self.query_one("#details", Static).update("No files under this prefix.")

    def on_input_submitted(self) -> None:
        self.query_one(DataTable).focus()
        self.action_reload()

    def action_prefix(self) -> None:
        self.query_one(Input).focus()

    def action_leave_prefix(self) -> None:
        self.query_one(DataTable).focus()

    def on_data_table_row_selected(self) -> None:
        self.action_details()

    def action_details(self) -> None:
        path, link = self.selected(), self.guild.link
        if not path:
            return

        def job() -> tuple[list[dict[str, Any]], GuildGraph]:
            history = link.call("history", path=path).items
            return history, GuildGraph.of(link.call("graph", prefix=path).items)

        self.background(job, partial(self.show_details, path), group="details")

    def show_details(self, path: str, got: tuple[list[dict[str, Any]], GuildGraph]) -> None:
        history, g = got
        holders = sorted(g.label(b) for a, b, k in g.edges if k == "holds" and a == f"file:{path}")
        versions = ", ".join(f"v{e['version']} {e['kind']} {human(e['size'])}" for e in history[-6:])
        text = f"{path}\nHeld by: {', '.join(holders) or 'no peer known'}\nHistory: {versions}"
        self.query_one("#details", Static).update(text)

    def action_put(self) -> None:
        fields = [("local", "Local file", ""), ("path", "Guild path", self.selected())]
        fields.append(("class", f"Storage class ({', '.join(CLASSES)})", "swarm"))
        self.app.push_screen(Form("Put a file into the guild", fields), self._put)

    def _put(self, got: Answers | None) -> None:
        if not got:
            return
        local = Path(got["local"]).expanduser()
        if got["class"] not in CLASSES or not local.is_file() or not got["path"]:
            why = f"{local} is no file" if not local.is_file() else "a path and a class are needed"
            self.notify(f"put: {why}", severity="error")
            return
        self.guild.transfer(Transfer("put", got["path"], local, got["class"]))

    def action_get(self) -> None:
        path = self.selected()
        local = str(Path.cwd() / Path(path).name) if path else ""
        fields = [("path", "Guild path", path), ("local", "Local file", local)]
        self.app.push_screen(Form("Get a file from the guild", fields), self._get)

    def _get(self, got: Answers | None) -> None:
        if got and got["path"] and got["local"]:
            self.guild.transfer(Transfer("get", got["path"], Path(got["local"]).expanduser()))

    def action_rm(self) -> None:
        path = self.selected()
        question = f"Delete {path}? It can be restored while its retention lasts."
        if path:
            self.app.push_screen(Confirm(question), partial(self._rm, path))

    def _rm(self, path: str, yes: bool | None) -> None:
        if yes:
            self.act(path, "rm")

    def action_restore(self) -> None:
        fields = [("path", "Guild path of a deleted file", self.selected())]
        self.app.push_screen(Form("Restore a deleted file", fields), self._restore)

    def _restore(self, got: Answers | None) -> None:
        if got and got["path"]:
            self.act(got["path"], "restore")

    def act(self, path: str, op: str) -> None:
        """rm or restore, then says how it went and lists again"""
        link = self.guild.link

        def job() -> str:
            d = link.call(op, path=path).last
            if op == "restore":
                return f"{path} restored as v{d['version']}"
            if d["deleted"]:
                return f"{path} deleted in v{d['version']}"
            return f"{path}: approval {d['approvals']} of {d['required']} recorded"

        self.background(job, self.acted, group="action")

    def acted(self, message: str) -> None:
        self.notify(message, timeout=8)
        self.action_reload()
