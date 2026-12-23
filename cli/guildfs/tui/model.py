"""what this machine knows of the guild, from the backend's graph operation (docs/LocalInterface.md):
its vertices and edges, the course's methods over them (methods.py), and their report
one member's view, with what it measured of each peer; what it does not know is absent
a member learnt from its record has its short key as id, which a `holds` edge names in full: an edge
end that is no vertex is matched to the vertex its id starts with, else kept as a peer marked unknown
"""

from __future__ import annotations

from collections.abc import Iterable
from dataclasses import dataclass, field
from typing import Any

from guildfs.tui.methods import (
    Csr,
    csr,
    cut_off,
    cut_pairs,
    degrees,
    hash_cut,
    pagerank,
    spread,
)

UNKNOWN = -1
KINDS = ("root", "peer", "user", "file")
EDGE_KEYS = ("item", "from", "to", "kind")


@dataclass
class GuildGraph:
    vertices: dict[str, dict[str, Any]] = field(default_factory=dict)  # by id, in order
    edges: list[tuple[str, str, str]] = field(default_factory=list)  # from, to, kind
    edge_fields: list[dict[str, Any]] = field(default_factory=list)  # each edge's other fields

    @classmethod
    def of(cls, items: Iterable[dict[str, Any]]) -> GuildGraph:
        g = cls()
        listed = list(items)
        for v in listed:
            if v.get("item", "vertex") == "vertex" and "from" not in v:
                g.vertices[v["id"]] = {k: x for k, x in v.items() if k != "item"}
        for e in listed:
            if "from" in e:
                g.edges.append((g.resolve(e["from"]), g.resolve(e["to"]), e["kind"]))
                g.edge_fields.append({k: x for k, x in e.items() if k not in EDGE_KEYS})
        g.add_held()
        return g

    def add_held(self) -> None:
        """each peer's bytes of the files listed, from the holds edges; none if none were"""
        if not self.of_kind("file"):
            return
        for v in self.of_kind("peer"):
            v["holds_bytes"] = 0
        for (_, peer, kind), f in zip(self.edges, self.edge_fields, strict=True):
            if kind == "holds":
                self.vertices[peer]["holds_bytes"] += f.get("held_bytes", 0)

    def resolve(self, vid: str) -> str:
        if vid in self.vertices:
            return vid
        for known, v in self.vertices.items():
            if v.get("learnt") and vid.startswith(known):
                return known
        self.vertices[vid] = {"id": vid, "kind": "peer", "name": "", "unknown": True}
        return vid

    def of_kind(self, kind: str) -> list[dict[str, Any]]:
        return [v for v in self.vertices.values() if v["kind"] == kind]

    def label(self, vid: str) -> str:
        v = self.vertices.get(vid, {})
        if v.get("kind") == "file":
            return vid.removeprefix("file:")
        return str(v.get("name") or vid[:8])

    def json(self) -> dict[str, list[dict[str, Any]]]:
        """as `guildfs graph --json` prints it"""
        edges = [
            {"from": a, "to": b, "kind": k, **f}
            for (a, b, k), f in zip(self.edges, self.edge_fields, strict=True)
        ]
        return {"vertices": list(self.vertices.values()), "edges": edges}


def measured(v: dict[str, Any]) -> list[str]:
    """what this machine measured of a peer, as short phrases"""
    out = [v["path"] + (f" via {v['via']}" if "via" in v else "")] if "path" in v else []
    out += [f"{v['bytes_per_s'] / 1e6:.1f} MB/s"] if "bytes_per_s" in v else []
    out += [f"{v['delay_us'] / 1e3:.1f} ms"] if "delay_us" in v else []
    out += [v["liveness"]] if "liveness" in v else []
    return out + ([f"holds {v['holds_bytes']} B"] if "holds_bytes" in v else [])


def _index(ids: list[str]) -> dict[str, int]:
    return {v: i for i, v in enumerate(ids)}


# the placement graph: the peers, then file -> holders and peer -> files held as CSRs
def placement(g: GuildGraph) -> tuple[list[str], Csr, Csr]:
    peers = [v["id"] for v in g.of_kind("peer")]
    files = _index([v["id"] for v in g.of_kind("file")])
    at = _index(peers)
    holds = [(files[a], at[b]) for a, b, k in g.edges if k == "holds" and b in at]
    return peers, csr(len(files), holds), csr(len(peers), [(p, f) for f, p in holds])


# the path graph between peers, both ways: peers reached directly reach each other, and a peer
# behind a relay reaches only its relay; with the peers reached directly
def path_graph(g: GuildGraph) -> tuple[list[str], Csr, list[int]]:
    peers = [v["id"] for v in g.of_kind("peer")]
    at = _index(peers)
    behind = {at[a]: at[b] for a, b, k in g.edges if k == "relayed_by" and a in at and b in at}
    direct = [i for i in range(len(peers)) if i not in behind]
    edges = [(a, b) for a in direct for b in direct if a != b]
    edges += [e for a, b in behind.items() for e in ((a, b), (b, a))]
    return peers, csr(len(peers), edges), direct


def _groups(g: GuildGraph, peers: list[str], key: str) -> list[int]:
    return [int(g.vertices[p].get(key, UNKNOWN)) for p in peers]


def _cut_line(g: GuildGraph, peers: list[str], holders: Csr, key: str) -> list[str]:
    group = _groups(g, peers, key)
    crossing, total = cut_pairs(holders, group)
    parts = len({x for x in group if x != UNKNOWN})
    share = f"{crossing / total:.0%}" if total else "no replica pairs"
    return [
        f"Cut across {key}s (hw7)",
        f"  {crossing} of {total} pairs cross: {share}",
        f"  a hash over {parts} {key}s cuts {hash_cut(parts):.0%}",
    ]


def _placement_lines(g: GuildGraph) -> list[str]:
    peers, holders, held = placement(g)
    if not holders.n:
        return ["Placement: no files known"]
    load = degrees(held)
    s = spread(load)
    per_peer = "  ".join(f"{g.label(p)} {n}" for p, n in zip(peers, load, strict=True))
    lines = [f"Files per peer (hw4), {holders.n} files", f"  {per_peer}"]
    lines.append(f"  mean {s.mean:.1f}, min {s.low}, max {s.high}")
    lines.append(f"  stdev {s.stdev:.1f}, fullest/mean {s.imbalance:.2f}")
    return lines + _cut_line(g, peers, holders, "owner") + _cut_line(g, peers, holders, "region")


def _path_lines(g: GuildGraph) -> list[str]:
    peers, paths, direct = path_graph(g)
    if not peers:
        return ["Paths: no peers known"]
    rank = pagerank(paths)
    order = sorted(range(len(peers)), key=lambda i: -rank[i])
    lines = ["PageRank, path graph (hw8)"]
    lines += [f"  {g.label(peers[i])} {rank[i]:.3f}" for i in order[:5]]
    lost = cut_off(paths, direct)
    lines.append("Cut off if one member goes")
    lines += [f"  {g.label(peers[v])}: {', '.join(g.label(peers[w]) for w in ws)}" for v, ws in lost.items()]
    return lines if lost else [*lines, "  nobody: each has another path"]


# the side panel: each method's result as short lines
def report(g: GuildGraph) -> list[str]:
    return [*_placement_lines(g), "", *_path_lines(g)]
