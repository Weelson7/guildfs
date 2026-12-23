"""the Transfers screen: the puts and gets this TUI started, live; it asks the backend nothing, the
app samples each transfer's byte counter every TICK_S seconds (link.Transfer) and the rate is over
the last WINDOW_S seconds (window.py); on e, the backend's last events, other clients' transfers too"""

from __future__ import annotations

import time
from typing import Any

from rich.text import Text
from textual.app import ComposeResult
from textual.binding import Binding
from textual.widgets import DataTable, Footer, Header, Static

from guildfs.local import event_line
from guildfs.tui.base import Base
from guildfs.tui.link import Transfer
from guildfs.tui.window import duration, human, time_left, window_rate

WINDOW_S = 5.0
COLUMNS = ("Kind", "Path", "Done", "Size", "Rate", "Left", "State")
STATES = {"done": "green", "cancelled": "dim", "waiting": "yellow"}
BAR = 10
EVENTS_SHOWN = 8


def bar(t: Transfer) -> str:
    if not t.size:
        return "-" * BAR if t.state != "done" else "#" * BAR
    full = min(BAR, BAR * t.done // t.size)
    return "#" * full + "-" * (BAR - full)


def row(t: Transfer, now: float) -> list[str | Text]:
    rate = window_rate(t.samples, now, WINDOW_S)
    moving = t.state == "moving"
    size = human(t.size) if t.size is not None else "unknown"
    style = "red" if t.state.startswith("failed") else STATES.get(t.state, "")
    return [
        t.kind,
        t.path,
        f"{bar(t)} {human(t.done)}",
        size,
        f"{human(rate)}/s" if moving else "",
        duration(time_left(t.size, t.done, rate)) if moving else "",
        Text(t.state, style=style),
    ]


class TransfersScreen(Base):
    BINDINGS = [
        Binding("c", "cancel", "Cancel"),
        Binding("x", "clear", "Clear finished"),
        Binding("e", "events", "Backend events"),
    ]

    def compose(self) -> ComposeResult:
        yield Header()
        yield Static(
            "Puts and gets started from Files (p, d). Transfers take turns at the backend, so "
            "one may wait for another.",
            id="intro",
        )
        yield DataTable(id="transfers", cursor_type="row", zebra_stripes=True)
        yield Static(id="events", markup=False)
        yield Footer()

    def on_mount(self) -> None:
        super().on_mount()
        self.query_one(DataTable).add_columns(*COLUMNS)

    def action_reload(self) -> None:
        t = self.query_one(DataTable)
        if not t.columns:
            return  # a tick before the screen was mounted
        at = t.cursor_row
        t.clear()
        now = time.monotonic()
        for i, transfer in enumerate(self.guild.transfers):
            t.add_row(*row(transfer, now), key=str(i))
        t.move_cursor(row=at)

    def chosen(self) -> Transfer | None:
        t = self.query_one(DataTable)
        if not t.row_count:
            return None
        return self.guild.transfers[int(str(t.coordinate_to_cell_key(t.cursor_coordinate).row_key.value))]

    def action_cancel(self) -> None:
        transfer = self.chosen()
        if transfer is not None:
            transfer.cancel()

    def action_clear(self) -> None:
        self.guild.transfers[:] = [t for t in self.guild.transfers if t.state in ("waiting", "moving")]
        self.action_reload()

    def action_events(self) -> None:
        link = self.guild.link
        self.background(lambda: link.call("events").items, self.show_events, "events")

    def show_events(self, events: list[dict[str, Any]]) -> None:
        lines = [event_line(e) for e in events[-EVENTS_SHOWN:]]
        self.query_one("#events", Static).update("\n".join(lines) or "no events yet")
