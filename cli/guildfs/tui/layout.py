"""the guild drawn in characters, for the Graph screen: the root on top, a trunk down the left, the
members in rows hanging from it by buses (the delegation tree), relays as lanes under the row of the
peers they join (or a line below across rows); files, which can be many, form the bipartite placement
graph's adjacency matrix, a row per file and a column per peer
styles are named terminal colours, which read on light and dark backgrounds alike
"""

from __future__ import annotations

from typing import Any

from rich.text import Text

from guildfs.tui.model import GuildGraph

GAP = 2
MARGIN = 3  # boxes start right of the trunk
TREE = "dim"
RELAY = "magenta"
DOWN = "red"
NAME_WIDTH = 22
AT_RISK = ("at risk", "unavailable")
LEGEND = (
    "─ delegates  ┄ relayed by\n● holds  ○ holds, unreachable now\n"
    "K keeper  R relay  ! unreachable now\n? learnt or unknown"
)


def _flags(v: dict[str, Any]) -> str:
    out = "K" if v.get("keeper") else ""
    out += "R" if v.get("relays") else ""
    out += "!" if v["kind"] == "peer" and not v.get("reachable") else ""
    return out + ("?" if v.get("learnt") or v.get("unknown") else "")


# a member's box: [3 p1 K] for the third peer, (alice) for a user
def box(g: GuildGraph, v: dict[str, Any], number: int) -> Text:
    if v["kind"] == "user":
        return Text(f"({g.label(v['id'])})", style="italic")
    flags = _flags(v)
    style = DOWN if "!" in flags else ("bold" if v.get("keeper") else "")
    return Text(f"[{number} {g.label(v['id'])}{' ' + flags if flags else ''}]", style=style)


# packs the boxes into rows of `width`: each row a list of (x, box)
def rows(boxes: list[Text], width: int) -> list[list[tuple[int, Text]]]:
    out: list[list[tuple[int, Text]]] = []
    x = width
    for b in boxes:
        if x + b.cell_len > width and (not out or out[-1]):
            out.append([])
            x = MARGIN
        out[-1].append((x, b))
        x += b.cell_len + GAP
    return out


def _center(x: int, b: Text) -> int:
    return x + b.cell_len // 2


def _bus(row: list[tuple[int, Text]], last: bool) -> Text:
    ends = [_center(x, b) for x, b in row]
    line = [" "] * (ends[-1] + 1)
    line[1] = "└" if last else "├"
    for i in range(2, ends[-1]):
        line[i] = "─"
    for c in ends:
        line[c] = "┬"
    line[ends[-1]] = "┐"
    return Text("".join(line), style=TREE)


def _boxes(row: list[tuple[int, Text]], last: bool) -> Text:
    out = Text(" " if last else " │", style=TREE)
    for x, b in row:
        out.append(" " * (x - out.cell_len))
        out.append_text(b)
    return out


def _lane(a: int, b: int, last: bool, note: str) -> Text:
    lo, hi = min(a, b), max(a, b)
    out = Text(" " if last else " │", style=TREE)
    out.append(" " * (lo - out.cell_len))
    out.append("╰" + "┄" * (hi - lo - 1) + "╯ " + note, style=RELAY)
    return out


# the members as a tree under the root, with relay lanes; peers numbered for the matrix
def members(g: GuildGraph, width: int) -> list[Text]:
    peers = g.of_kind("peer")
    order = peers + g.of_kind("user")
    boxes = [box(g, v, i + 1) for i, v in enumerate(order)]
    roots = g.of_kind("root")
    lines = [Text(f"root {roots[0]['id'][:8] if roots else 'unknown'}", style="bold")]
    lines.append(Text(" │" if boxes else "", style=TREE))
    placed = rows(boxes, width)
    flat = [(r, _center(x, b)) for r, row in enumerate(placed) for x, b in row]
    where = {v["id"]: at for v, at in zip(order, flat, strict=True)}
    relays = [(a, b) for a, b, k in g.edges if k == "relayed_by" and a in where and b in where]
    far = []
    for r, row in enumerate(placed):
        last = r == len(placed) - 1
        lines += [_bus(row, last), _boxes(row, last)]
        for a, b in relays:
            if where[a][0] == where[b][0] == r:
                lines.append(_lane(where[a][1], where[b][1], last, f"{g.label(a)} via {g.label(b)}"))
            elif where[a][0] == r:
                far.append(Text(f"   ┄ {g.label(a)} via {g.label(b)}", style=RELAY))
    return lines + far


def _mark(g: GuildGraph, peer: dict[str, Any], held: bool) -> Text:
    if not held:
        return Text(" ·", style=TREE)
    return Text(" ●") if peer.get("reachable") else Text(" ○", style=DOWN)


# the placement graph as its adjacency matrix: a row per file, a column per numbered peer
def matrix(g: GuildGraph, width: int) -> list[Text]:
    files = g.of_kind("file")
    if not files:
        return []
    peers = g.of_kind("peer")
    fit = max((width - NAME_WIDTH) // 3, 1)
    head = Text(" " * NAME_WIDTH)
    for i in range(min(len(peers), fit)):
        head.append(f"{i + 1:>3}")
    lines = [Text("holds (files x peers)", style="bold"), head]
    held = {(a, b) for a, b, k in g.edges if k == "holds"}
    for f in files:
        name = g.label(f["id"])
        name = name if len(name) < NAME_WIDTH else name[: NAME_WIDTH - 2] + "…"
        health = f.get("health", "")
        line = Text(f"{name:<{NAME_WIDTH}}", style=DOWN if health in AT_RISK else "")
        for p in peers[:fit]:
            line.append_text(Text(" ") + _mark(g, p, (f["id"], p["id"]) in held))
        lines.append(line)
    return lines


def draw(g: GuildGraph, width: int) -> Text:
    lines = [Text(LEGEND, style=TREE), Text(""), *members(g, width), Text(""), *matrix(g, width)]
    out = Text("\n").join(lines)
    out.no_wrap = True
    return out
