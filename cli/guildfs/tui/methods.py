"""the course's graph methods (lectures 7 and 8; hw4, hw7, hw8) on what this machine knows of the
guild; a graph is an edge list over vertices 0..n-1 and the CSR built from it, and every function
is short, pure and correct on empty and one-vertex graphs
"""

from __future__ import annotations

from collections.abc import Sequence
from dataclasses import dataclass
from itertools import combinations
from math import sqrt

Edge = tuple[int, int]


@dataclass(frozen=True)
class Csr:
    offsets: list[int]  # n + 1 entries: the edges of v are targets[offsets[v]:offsets[v + 1]]
    targets: list[int]

    @property
    def n(self) -> int:
        return len(self.offsets) - 1

    def out(self, v: int) -> list[int]:
        return self.targets[self.offsets[v] : self.offsets[v + 1]]


# counting sort of the edges by source, as hw7 builds its CSR: count, prefix sum, then place
def csr(n: int, edges: Sequence[Edge]) -> Csr:
    offsets = [0] * (n + 1)
    for src, _ in edges:
        offsets[src + 1] += 1
    for v in range(n):
        offsets[v + 1] += offsets[v]
    targets = [0] * len(edges)
    fill = offsets[:-1]
    for src, dst in edges:
        targets[fill[src]] = dst
        fill[src] += 1
    return Csr(offsets, targets)


# the out-degree of every vertex, as hw4's OutDegree
def degrees(g: Csr) -> list[int]:
    return [g.offsets[v + 1] - g.offsets[v] for v in range(g.n)]


@dataclass(frozen=True)
class Spread:
    mean: float
    low: int
    high: int
    stdev: float

    @property
    def imbalance(self) -> float:
        """the fullest against the mean: 1.0 is a perfect balance"""
        return self.high / self.mean if self.mean else 1.0


def spread(values: Sequence[int]) -> Spread:
    if not values:
        return Spread(0.0, 0, 0, 0.0)
    mean = sum(values) / len(values)
    var = sum((x - mean) ** 2 for x in values) / len(values)
    return Spread(mean, min(values), max(values), sqrt(var))


# replica pairs of each file (its out-edges) whose two holders sit in different groups (owners
# or regions), and all pairs; a holder whose group is unknown (-1) takes part in no pair
def cut_pairs(holders: Csr, group: Sequence[int]) -> tuple[int, int]:
    crossing = total = 0
    for f in range(holders.n):
        known = [group[p] for p in holders.out(f) if group[p] >= 0]
        for a, b in combinations(known, 2):
            total += 1
            crossing += a != b
    return crossing, total


# the share of edges a hash partitioner over `groups` parts cuts: 1 - 1/N (lecture 7, hw7)
def hash_cut(groups: int) -> float:
    return 1 - 1 / groups if groups > 0 else 0.0


# pagerank on an undirected graph given both ways, 20 rounds, damping 0.85; a vertex without
# edges hands its rank to every vertex
def pagerank(g: Csr, rounds: int = 20, damping: float = 0.85) -> list[float]:
    n = g.n
    rank = [1 / n] * n if n else []
    for _ in range(rounds if n else 0):
        dangling = sum(rank[v] for v in range(n) if not g.out(v))
        nxt = [(1 - damping) / n + damping * dangling / n] * n
        for v in range(n):
            for w in g.out(v):
                nxt[w] += damping * rank[v] / len(g.out(v))
        rank = nxt
    return rank


# vertices reached from `sources` by breadth first search, never through `removed`
def reach(g: Csr, sources: Sequence[int], removed: int = -1) -> set[int]:
    seen = {s for s in sources if s != removed}
    frontier = list(seen)
    while frontier:
        nxt = [w for v in frontier for w in g.out(v) if w not in seen and w != removed]
        seen.update(nxt)
        frontier = list(dict.fromkeys(nxt))
    return seen


# for each vertex, the others it alone connects to `sources`: those reached with it, not without
def cut_off(g: Csr, sources: Sequence[int]) -> dict[int, list[int]]:
    every = reach(g, sources)
    out = {}
    for v in range(g.n):
        lost = sorted(every - reach(g, sources, v) - {v})
        if lost:
            out[v] = lost
    return out
