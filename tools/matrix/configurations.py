"""the configurations the matrix certifies (tools/matrix/properties.md).

Any implementation of a module works with any implementation of another, so the matrix does not
run every combination: it runs enough configurations for every pair of choices of two different
modules to appear in one (pairwise coverage), plus the edges: the one the reference guildfs.ini
names, every advanced implementation together, and every baseline together.
"""

from __future__ import annotations

import itertools

# each module a machine chooses in [modules], as (advanced, baseline). Left out, with one choice a
# backend can run: transport (tcp_direct), control (quorum_store: a guild of several processes
# keeps its records on keepers) and fetch (one implementation each).
DIMENSIONS: dict[str, tuple[str, str]] = {
    "placement": ("gcrush", "round_robin"),
    "routing": ("por", "greedy_nearest"),
    "redundancy": ("erasure", "replication"),
    "cipher": ("xchacha", "plain"),
    "codec": ("lz4", "raw"),
    "identity": ("delegation_chain", "flat_acl"),
    "storage": ("local_disk", "in_memory"),
    "discovery": ("rendezvous", "static_address_book"),
    "chunking": ("gear", "fixed"),
    "liveness": ("swim", "heartbeat"),
    "write": ("chain", "direct"),
    "repair": ("selective", "full"),
}
# what the reference guildfs.ini names, where it is not the advanced implementation
SUBMITTED = {"cipher": "aegis", "codec": "raw"}

Configuration = dict[str, str]
Pair = tuple[tuple[str, str], tuple[str, str]]


def _pairs(configuration: Configuration) -> set[Pair]:
    return set(itertools.combinations(sorted(configuration.items()), 2))


def pairwise(dimensions: dict[str, tuple[str, ...]]) -> list[Configuration]:
    """configurations that together hold every pair of choices of two different modules. Greedy:
    each one added is the candidate that covers the most pairs not yet covered."""
    names = sorted(dimensions)
    candidates = [
        dict(zip(names, choice, strict=True)) for choice in itertools.product(*(dimensions[n] for n in names))
    ]
    missing: set[Pair] = set().union(*(_pairs(c) for c in candidates)) if candidates else set()
    chosen: list[Configuration] = []
    while missing:
        best = max(candidates, key=lambda c: len(_pairs(c) & missing))
        chosen.append(best)
        missing -= _pairs(best)
    return chosen


def configurations() -> list[tuple[str, Configuration]]:
    """every configuration of the matrix, named: the edges first, then the pairwise ones"""
    advanced = {module: choices[0] for module, choices in DIMENSIONS.items()}
    baselines = {module: choices[1] for module, choices in DIMENSIONS.items()}
    named = [
        ("submitted", {**advanced, **SUBMITTED}),
        ("advanced", advanced),
        ("baselines", baselines),
        ("aegis", {**advanced, "cipher": "aegis"}),  # the third cipher, with erasure too
    ]
    seen = [c for _, c in named]
    for c in pairwise(dict(DIMENSIONS)):
        if c not in seen:
            named.append((f"pair-{len(named) - 3}", c))
            seen.append(c)
    return named
