"""the Graph screen: what this machine knows of the guild, as views a key away: the guild drawn
(layout.py) or listed, beside the course's graph methods over it (model.report), then pages
(views.py): the guild, where one file's segments live, one peer, one member, and the design; n and
N pick the file, peer or member shown; files are read for the views that need them, since listing
them reads the path records, and nothing is polled
"""

from __future__ import annotations

from typing import Any

from rich.text import Text
from textual.app import ComposeResult
from textual.binding import Binding
from textual.containers import Horizontal, VerticalScroll
from textual.widgets import ContentSwitcher, DataTable, Footer, Header, Static

from guildfs.local import Answer
from guildfs.tui import views
from guildfs.tui.base import Base
from guildfs.tui.layout import draw
from guildfs.tui.model import GuildGraph, measured, report

DETAILS = ("address", "region", "owner", "health", "storage_class", "size")
VIEWS = ("drawing", "guild", "file", "peer", "member", "design")
HINT = "g drawing  o guild  l file  e peer  u member  d design  n/N pick"


def details(v: dict[str, Any]) -> str:
    shown = [f"{k} {v[k]}" for k in DETAILS if k in v]
    shown += ["unreachable now"] if v["kind"] == "peer" and not v.get("reachable") else []
    shown += ["learnt"] if v.get("learnt") else []
    shown += ["revoked"] if v.get("revoked") else []
    shown += measured(v)
    return ", ".join(shown + (["unknown member"] if v.get("unknown") else []))


class GraphScreen(Base):
    AUTO_FOCUS = "#drawing"
    BINDINGS = [
        Binding("g", "show('drawing')", "Drawing"),
        Binding("o", "show('guild')", "Guild"),
        Binding("l", "show('file')", "File"),
        Binding("e", "show('peer')", "Peer"),
        Binding("u", "show('member')", "Member"),
        Binding("d", "show('design')", "Design"),
        Binding("n", "pick(1)", "Next"),
        Binding("N", "pick(-1)", "Previous", show=False),
        Binding("f", "files", "Files on/off", show=False),
        Binding("v", "view", "Drawing/list", show=False),
        Binding("m", "methods", "Methods", show=False),
    ]

    def __init__(self) -> None:
        super().__init__()
        self.graph = GuildGraph()
        self.with_files = False
        self.view = "drawing"
        self.picked = 0
        self.setup: Answer | None = None
        self.blocks: list[dict[str, Any]] = []

    def compose(self) -> ComposeResult:
        yield Header()
        with Horizontal():
            with ContentSwitcher(initial="drawing"):
                with VerticalScroll(id="drawing"):
                    yield Static("Asking the backend...", id="canvas")
                yield DataTable(id="list", cursor_type="row", zebra_stripes=True)
            with VerticalScroll(id="panel"):
                yield Static(id="methods", markup=False)
        yield Footer()

    def on_mount(self) -> None:
        super().on_mount()
        self.query_one(DataTable).add_columns("Kind", "From", "To", "Details")

    def choices(self, g: GuildGraph) -> list[str]:
        """what n and N pick from in this view"""
        kinds = {"file": ("file",), "peer": ("peer",), "member": ("peer", "user")}
        return [v["id"] for k in kinds.get(self.view, ()) for v in g.of_kind(k)]

    def chosen(self, g: GuildGraph) -> str:
        ids = self.choices(g)
        return ids[self.picked % len(ids)] if ids else ""

    def action_reload(self) -> None:
        link, view = self.guild.link, self.view
        files = self.with_files or view in ("file", "peer")
        fields = {"prefix": ""} if files else {}

        def job() -> tuple[GuildGraph, Answer, list[dict[str, Any]]]:
            g = GuildGraph.of(link.call("graph", **fields).items)
            setup = self.setup or link.call("setup")
            path = self.chosen(g).removeprefix("file:") if view == "file" else ""
            blocks = link.call("blocks", path=path).items if path else []
            return g, setup, blocks

        self.background(job, self.show)

    def show(self, got: tuple[GuildGraph, Answer, list[dict[str, Any]]]) -> None:
        g, self.setup, self.blocks = got
        self.graph = g
        self.redraw()
        t = self.query_one(DataTable)
        t.clear()
        for v in g.vertices.values():
            t.add_row(v["kind"], g.label(v["id"]), "", details(v))
        for (a, b, kind), f in zip(g.edges, g.edge_fields, strict=True):
            t.add_row(kind, g.label(a), g.label(b), ", ".join(f"{k} {x}" for k, x in f.items()))
        hint = "" if self.with_files else "\n\nf loads the files, for the placement methods."
        self.query_one("#methods", Static).update("\n".join(report(g)) + hint)

    def page(self) -> list[Text]:
        g, vid = self.graph, self.chosen(self.graph)
        if self.view == "guild":
            return views.guild_page(g)
        if self.view == "design":
            return views.design_page(self.setup)
        if not vid:
            return [Text(f"No {self.view} known yet.")]
        if self.view == "file":
            return views.file_page(g, vid.removeprefix("file:"), self.blocks, self.setup)
        return views.peer_page(g, vid) if self.view == "peer" else views.member_page(g, vid)

    def redraw(self) -> None:
        width = max(self.query_one("#drawing").size.width - 2, 30)
        lines = [Text(HINT, style="dim"), Text("")]
        if self.view == "drawing":
            shown = Text("\n").join([*lines, draw(self.graph, width)])
        else:
            shown = Text("\n").join(lines + self.page())
        shown.no_wrap = self.view == "drawing"
        self.query_one("#canvas", Static).update(shown)

    def on_resize(self) -> None:
        self.call_after_refresh(self.redraw)

    def action_show(self, view: str) -> None:
        self.view = view
        self.picked = 0
        switcher = self.query_one(ContentSwitcher)
        switcher.current = "drawing"
        self.query_one("#panel").display = view == "drawing"
        self.redraw()
        self.action_reload()

    def action_pick(self, step: int) -> None:
        self.picked += step
        self.redraw()
        if self.view == "file":
            self.action_reload()

    def action_files(self) -> None:
        self.with_files = not self.with_files
        self.notify("listing the files..." if self.with_files else "members only")
        self.action_reload()

    def action_view(self) -> None:
        switcher = self.query_one(ContentSwitcher)
        switcher.current = "list" if switcher.current == "drawing" else "drawing"
        self.query_one(f"#{switcher.current}").focus()

    def action_methods(self) -> None:
        panel = self.query_one("#panel")
        panel.display = not panel.display
        self.call_after_refresh(self.redraw)
