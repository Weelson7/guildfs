"""the TUI's pure parts, which need no Textual and no backend: the graph methods over a CSR, the
rate window, the graph model with its report, and the drawing"""

from __future__ import annotations

import contextlib
import importlib.util
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any

from rich.text import Text

from tests.os_support import PYTHONPATH

sys.path.insert(0, str(PYTHONPATH))
from guildfs.local import Answer
from guildfs.tui import views
from guildfs.tui.layout import draw, rows
from guildfs.tui.methods import (
    csr,
    cut_off,
    cut_pairs,
    degrees,
    hash_cut,
    pagerank,
    reach,
    spread,
)
from guildfs.tui.model import GuildGraph, measured, path_graph, placement, report
from guildfs.tui.window import duration, human, time_left, window_rate

ROOT = "r" * 64
P1, P2, P3 = ("1" * 64, "2" * 64, "3" * 64)
LEARNT = "4" * 8  # a member known from its record, by its short key


def _peer(vid: str, name: str, **more: Any) -> dict[str, Any]:
    fields = {"item": "vertex", "id": vid, "kind": "peer", "name": name, "reachable": True}
    return {**fields, "region": 0, "owner": 0, "capacity": 1 << 30, **more}


def _edge(a: str, b: str, kind: str) -> dict[str, Any]:
    return {"item": "edge", "from": a, "to": b, "kind": kind}


def guild() -> GuildGraph:
    """p1 and p2 (owner 0, region 0) and p3 (owner 1, region 1) behind relay p1, a learnt peer,
    a user; a file on p1, p2 and p3, and one on p2 and a peer nobody knows"""
    items = [
        {"item": "vertex", "id": ROOT, "kind": "root"},
        _peer(P1, "p1", keeper=True, relays=True),
        _peer(P2, "p2", keeper=True),
        _peer(P3, "p3", owner=1, region=1, reachable=False),
        {"item": "vertex", "id": LEARNT, "kind": "peer", "name": "", "learnt": True},
        {"item": "vertex", "id": "u" * 64, "kind": "user", "name": "alice"},
        _edge(P3, P1, "relayed_by"),
        {"item": "vertex", "id": "file:a", "kind": "file", "health": "at risk"},
        *(_edge("file:a", p, "holds") for p in (P1, P2, P3)),
        {"item": "vertex", "id": "file:b", "kind": "file", "health": "protected"},
        _edge("file:b", P2, "holds"),
        _edge("file:b", LEARNT + "f" * 56, "holds"),
        _edge("file:b", "9" * 64, "holds"),
    ]
    return GuildGraph.of(items)


class Methods(unittest.TestCase):
    def test_csr_is_a_counting_sort_by_source(self) -> None:
        g = csr(3, [(2, 0), (0, 1), (0, 2)])
        self.assertEqual((g.offsets, g.targets), ([0, 2, 2, 3], [1, 2, 0]))
        self.assertEqual(degrees(g), [2, 0, 1])
        self.assertEqual(g.out(1), [])

    def test_spread_of_the_files_each_peer_holds(self) -> None:
        s = spread([3, 2, 3])
        self.assertAlmostEqual(s.mean, 8 / 3)
        self.assertEqual((s.low, s.high), (2, 3))
        self.assertAlmostEqual(s.stdev, 0.4714, places=4)
        self.assertAlmostEqual(s.imbalance, 1.125)

    def test_cut_counts_replica_pairs_across_groups(self) -> None:
        # f0 on peers 0, 1, 2 and f1 on peers 0, 1; owners 0, 0, 1: pairs (0,1) and (0,2) of
        # f0 cross, (0,1) of f0 and of f1 do not: 2 of 4, as a hash over 2 owners
        holders = csr(2, [(0, 0), (0, 1), (0, 2), (1, 0), (1, 1)])
        self.assertEqual(cut_pairs(holders, [0, 0, 1]), (2, 4))
        self.assertEqual(hash_cut(2), 0.5)
        self.assertEqual(cut_pairs(holders, [0, -1, 1]), (1, 1))  # unknown groups take no part

    def test_pagerank_puts_the_hub_first_and_sums_to_one(self) -> None:
        star = csr(4, [(0, 1), (1, 0), (0, 2), (2, 0), (0, 3), (3, 0)])
        rank = pagerank(star)
        self.assertAlmostEqual(sum(rank), 1.0)
        self.assertEqual(max(range(4), key=lambda v: rank[v]), 0)
        self.assertAlmostEqual(rank[1], rank[3])
        lonely = pagerank(csr(2, []))  # no edges: every vertex dangles
        self.assertEqual(lonely, [0.5, 0.5])

    def test_cut_off_lists_who_depends_on_one_member(self) -> None:
        # 0 and 1 reached directly, 2 only through 1, 3 only through 2
        g = csr(4, [(0, 1), (1, 0), (1, 2), (2, 1), (2, 3), (3, 2)])
        self.assertEqual(reach(g, [0], removed=2), {0, 1})
        self.assertEqual(cut_off(g, [0, 1]), {1: [2, 3], 2: [3]})

    def test_empty_and_single_vertex_graphs(self) -> None:
        empty = csr(0, [])
        self.assertEqual((empty.offsets, degrees(empty), pagerank(empty)), ([0], [], []))
        self.assertEqual(cut_off(empty, []), {})
        self.assertEqual(spread([]).imbalance, 1.0)
        self.assertEqual(hash_cut(0), 0.0)
        one = csr(1, [])
        self.assertEqual((pagerank(one), cut_off(one, [0]), cut_pairs(one, [0])), ([1.0], {}, (0, 0)))


class Window(unittest.TestCase):
    def test_the_rate_is_what_moved_inside_the_window(self) -> None:
        samples = [(0.0, 0), (1.0, 100), (2.0, 300), (3.0, 300)]
        self.assertEqual(window_rate(samples, 3.0, 2.0), 100.0)
        self.assertEqual(window_rate(samples, 2.0, 2.0), 150.0)
        self.assertEqual(window_rate([*samples, (6.0, 300)], 6.0, 2.0), 0.0)  # stalled
        self.assertEqual(window_rate(samples[:1], 0.0, 2.0), 0.0)

    def test_time_left_and_how_it_reads(self) -> None:
        self.assertEqual(time_left(1000, 400, 100.0), 6.0)
        self.assertIsNone(time_left(None, 400, 100.0))
        self.assertIsNone(time_left(1000, 400, 0.0))
        self.assertEqual([duration(6.0), duration(185), duration(7800)], ["6 s", "3 min 5 s", "2 h 10 min"])
        self.assertEqual(duration(None), "unknown")
        self.assertEqual(
            [human(512), human(1536), human(3 << 30), human(5 << 40)],
            ["512 B", "1.5 KiB", "3.0 GiB", "5.0 TiB"],
        )


class Model(unittest.TestCase):
    def test_learnt_keys_resolve_and_unknown_holders_are_marked(self) -> None:
        g = guild()
        self.assertIn(("file:b", LEARNT, "holds"), g.edges)
        self.assertTrue(g.vertices["9" * 64]["unknown"])
        self.assertEqual([g.label(v) for v in (P1, LEARNT, "file:a")], ["p1", LEARNT, "a"])
        self.assertEqual(len(g.json()["edges"]), 7)

    def test_what_was_measured_is_kept_and_nothing_else(self) -> None:
        items: list[dict[str, Any]] = [
            {"item": "vertex", "id": "p", "kind": "peer", "name": "p", "path": "relayed"},
            {"item": "vertex", "id": "q", "kind": "peer", "name": "q", "delay_us": 1500},
            {"item": "vertex", "id": "file:f", "kind": "file"},
            {"item": "edge", "from": "file:f", "to": "p", "kind": "holds", "held_bytes": 7},
        ]
        g = GuildGraph.of(items)
        self.assertEqual(g.json()["edges"][0]["held_bytes"], 7)
        self.assertEqual([g.vertices[v]["holds_bytes"] for v in "pq"], [7, 0])
        self.assertEqual(measured(g.vertices["q"]), ["1.5 ms", "holds 0 B"])
        self.assertNotIn("holds_bytes", GuildGraph.of(items[:2]).vertices["p"])
        via = {"path": "relayed", "via": "ab12", "bytes_per_s": 2_000_000, "liveness": "alive"}
        self.assertEqual(measured(via), ["relayed via ab12", "2.0 MB/s", "alive"])

    def test_the_placement_and_path_graphs(self) -> None:
        peers, holders, held = placement(guild())
        self.assertEqual(len(peers), 5)  # p1, p2, p3, the learnt one, the unknown one
        self.assertEqual(degrees(holders), [3, 3])
        self.assertEqual(degrees(held), [1, 2, 1, 1, 1])
        peers, paths, direct = path_graph(guild())
        self.assertEqual(direct, [0, 1, 3, 4])  # p3 is behind p1
        self.assertEqual(paths.out(2), [0])

    def test_report_of_each_method(self) -> None:
        text = "\n".join(report(guild()))
        self.assertIn("p1 1  p2 2  p3 1", text)
        self.assertIn("2 of 3 pairs cross: 67%", text)  # owners of file a; b's unknown
        self.assertIn("a hash over 2 owners cuts 50%", text)
        self.assertIn("p1: p3", text)
        self.assertIn("no files known", "\n".join(report(GuildGraph())))
        self.assertIn("no peers known", "\n".join(report(GuildGraph())))


class Layout(unittest.TestCase):
    def test_members_hang_from_the_root_with_relay_lanes_and_a_holds_matrix(self) -> None:
        lines = draw(guild(), 80).plain.splitlines()
        self.assertTrue(any(line.startswith("root rrrrrrrr") for line in lines))
        boxes = next(line for line in lines if "[1 p1 KR]" in line)
        self.assertIn("[3 p3 !]", boxes)
        self.assertIn("(alice)", boxes)
        self.assertTrue(any("╰" in line and "p3 via p1" in line for line in lines))
        row_a = next(line for line in lines if line.startswith("a "))
        self.assertEqual(row_a.split()[1:], ["●", "●", "○", "·", "·"])

    def test_narrow_terminals_wrap_the_members_into_rows(self) -> None:
        boxes = [Text("[x]")] * 5
        self.assertEqual([len(r) for r in rows(boxes, 13)], [2, 2, 1])
        lines = draw(guild(), 24).plain.splitlines()
        self.assertGreater(sum(line.lstrip().startswith(("├", "└")) for line in lines), 2)
        self.assertTrue(any("┄ p3 via p1" in line for line in lines))  # in another row
        self.assertIn("root unknown", draw(GuildGraph(), 40).plain)


def _setup(redundancy: str) -> Answer:
    modules = [
        {"name": "redundancy", "implementation": redundancy},
        {"name": "chunking", "implementation": "gear"},
    ]
    last = {"swarm_replicas": 1, "archive_replicas": 3, "critical_replicas": 5, "erasure_data": 4}
    last |= {"erasure_parity": 2, "critical_approvals": 2, "archive_delay": 60, "critical_delay": 10}
    return Answer({**last, "scrub": 3600, "repair_scan": 30}, modules)


def _plain(lines: list[Text]) -> str:
    return "\n".join(line.plain for line in lines)


class Views(unittest.TestCase):
    def test_the_guild_page_names_roles_relays_and_paths(self) -> None:
        text = _plain(views.guild_page(guild()))
        self.assertIn("keepers p1, p2", text)
        self.assertIn("relay of p3", text)
        self.assertIn("unreachable now", text)
        self.assertIn("charter", text)

    def test_the_file_page_shows_each_segment_and_its_holders(self) -> None:
        mib = 1 << 20
        blocks = [
            {"offset": 0, "length": 40 * mib, "holders": f"{P1},{P2}"},
            {"offset": 40 * mib, "length": 30 * mib, "holders": f"{P2},{P3}"},
        ]
        text = _plain(views.file_page(guild(), "a", blocks, _setup("erasure")))
        self.assertIn("2 segments", text)
        self.assertIn("#0 at 0 B, 40.0 MiB: p1, p2", text)
        self.assertIn("#1 at 40.0 MiB, 30.0 MiB: p2, p3 (p3 unreachable)", text)
        self.assertIn("swarm: 1 replicas, no repair", text)
        self.assertIn("erasure k=4 m=2", views.class_line(_setup("erasure"), "archive"))

    def test_the_peer_member_and_design_pages(self) -> None:
        g = guild()
        self.assertIn("holds 2 files", _plain(views.peer_page(g, P2)))
        member = _plain(views.member_page(g, P1))
        self.assertIn("keep path records", member)
        self.assertIn("relay members", member)
        design = _plain(views.design_page(_setup("replication")))
        self.assertIn("segments cut by content", design)
        self.assertIn("archive: 3 replicas, repaired after 60 s", design)
        self.assertIn("critical: 5 replicas, repaired after 10 s, 2 approvals", design)


@unittest.skipUnless(importlib.util.find_spec("matplotlib"), "needs matplotlib")
class Png(unittest.TestCase):
    def test_the_report_figure_and_its_metrics(self) -> None:
        from tools.eval.guild_graph import main  # noqa: PLC0415 (matplotlib only here)

        with tempfile.TemporaryDirectory() as d:
            source, out = Path(d, "guild.json"), Path(d, "guild.png")
            source.write_text(json.dumps(guild().json()))
            printed = io.StringIO()
            with contextlib.redirect_stdout(printed):
                self.assertEqual(main([str(source), str(out)]), 0)
            self.assertEqual(out.read_bytes()[:4], b"\x89PNG")
            self.assertIn("Files per peer", printed.getvalue())


if __name__ == "__main__":
    unittest.main()
