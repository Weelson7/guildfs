"""Writes a guild.toml and the guildfs.ini its peers share, for peers spread over hosts (Roadmap
P4: Slurm deployment).

Peer i runs on host i mod len(hosts), the order srun --distribution=cyclic gives tasks, with
port BASE_PORT + i, one region per host, and one owner per peer. The last --non-keepers peers
hold no KEEPER grant and are otherwise provisioned exactly like the others (Architecture §0).
Path records are quorum-replicated on the keepers. Each peer is started with its own data
directory (`guildfs --setup <out>/guildfs.ini --data DIR serve pN`).

Usage: python -m tools.make_guild --hosts h1 h2 h3 --peers 4 --out DIR [--non-keepers 1]
"""

from __future__ import annotations

import argparse
import json
import sys
from dataclasses import dataclass
from pathlib import Path

BASE_PORT = 7100
MAX_PORT = 65535
CAPACITY = 1 << 30  # bytes per peer


@dataclass(frozen=True)
class Shape:
    peers: int
    non_keepers: int = 1
    base_port: int = BASE_PORT


def _quoted(text: str) -> str:
    """a TOML basic string: JSON's escapes are TOML's for every character"""
    return json.dumps(text, ensure_ascii=False)


# the units of a segment under the default erasure code (RS_K + RS_M), and the fewest regions a
# Critical file is spread over
MAX_UNITS = 6
MIN_REGIONS = 3


def _check(hosts: list[str], shape: Shape) -> None:
    peers, non_keepers, base_port = shape.peers, shape.non_keepers, shape.base_port
    if not hosts or peers < 1 or not 0 <= non_keepers < peers:
        raise ValueError("needs a host, a peer, and at least one keeper")
    if not 0 < base_port <= MAX_PORT - peers + 1:
        raise ValueError(f"ports {base_port} to {base_port + peers - 1} are not all valid")


def guildfs_ini(hosts: list[str], shape: Shape) -> str:
    """the guildfs.ini every peer and the client share"""
    _check(hosts, shape)
    # Critical units go to keepers only, one per region: count the regions keepers are in.
    keepers = shape.peers - shape.non_keepers
    regions = min(len(hosts), keepers)
    # a segment's units, each on a keeper of its own (for Critical, in a region of its own): the
    # default, 4 data and 2 parity, where six fit; fewer where they do not, with one parity unit
    # below five. Two keepers are the least an erasure code takes.
    units = max(2, min(MAX_UNITS, regions if regions >= MIN_REGIONS else keepers))
    parity = 2 if units > MIN_REGIONS + 1 else 1
    lines = [
        "# written by tools/make_guild.py",
        "[modules]",
        "storage = local_disk",
        "transport = tcp_direct",
        "control = quorum_store",
        "[redundancy]",
        f"erasure_data = {units - parity}",
        f"erasure_parity = {parity}",
        f"critical_replicas = {min(3, regions)}",
    ]
    return "\n".join(lines) + "\n"


def guild_toml(hosts: list[str], shape: Shape) -> str:
    """the guild.toml text; every value derives from the arguments, so reruns agree"""
    _check(hosts, shape)
    lines: list[str] = []
    for i in range(shape.peers):
        keeper = "true" if i < shape.peers - shape.non_keepers else "false"
        lines += [
            "[[peer]]",
            f'name = "p{i + 1}"',
            f"host = {_quoted(hosts[i % len(hosts)])}",
            f"port = {shape.base_port + i}",
            f"region = {i % len(hosts)}",
            f"owner = {i}",
            f"capacity = {CAPACITY}",
            f"keeper = {keeper}",
            "",
        ]
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    p = argparse.ArgumentParser(prog="make_guild", description=__doc__)
    p.add_argument("--hosts", nargs="+", required=True)
    p.add_argument("--peers", type=int, required=True)
    p.add_argument("--out", type=Path, required=True, help="where guild.toml and guildfs.ini go")
    p.add_argument("--non-keepers", type=int, default=1)
    p.add_argument("--base-port", type=int, default=BASE_PORT)
    args = p.parse_args(argv)
    try:
        shape = Shape(args.peers, args.non_keepers, args.base_port)
        texts = {"guild.toml": guild_toml(args.hosts, shape)}
        texts["guildfs.ini"] = guildfs_ini(args.hosts, shape)
    except ValueError as e:
        print(f"make_guild: {e}", file=sys.stderr)
        return 1
    for name, text in texts.items():
        (args.out / name).write_text(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
