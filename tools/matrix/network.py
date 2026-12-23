"""N1 and N3 on Linux: the namespace scenario of deploy/nat/run.sh in each of its modes.

The script builds a guild of three keepers from a guildfsd binary, two of them behind NATs (one
symmetric), inside an unprivileged user and network namespace of its own; it touches nothing of
the host. Each mode passes if the script exits 0: the file went through the relay and came back,
and no connection from the internet reached a private address.

The script writes its own guildfs.ini (seed 7, three Archive copies) with cipher = xchacha and
every other module at its default, or with the [modules] of the configuration --config names
(tools.matrix.configurations). A peer joins only under rendezvous and delegation_chain (guild.hpp,
invalid()), so the join mode is skipped, with that reason, for a configuration without them.

Usage: python -m tools.matrix.network [--binary PATH] [--mode relayed,join,slow,crowd,upgrade]
       [--config NAME]
"""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from pathlib import Path

from tools.gates.common import run_whole
from tools.matrix.configurations import Configuration, configurations

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "deploy" / "nat" / "run.sh"
BINARY = ROOT / "build" / "gcc" / "deploy" / "native" / "guildfsd"
TIMEOUT_S = 300
# mode: (GFS_NAT_MODE, GFS_NAT_RATE, the properties it certifies)
MODES: dict[str, tuple[str, str, str]] = {
    "relayed": ("relayed", "", "N1"),
    "join": ("join", "", "N1, T5 behind a NAT"),
    "slow": ("relayed", "20mbit", "N3"),
    "crowd": ("relayed", "20mbit", "N3, four puts of 8 MB at once"),
    "upgrade": ("upgrade", "20mbit", "N2"),
}
# what the crowd mode adds: each put then gets a quarter of the uplink, 0.6 MB/s
CROWD = {"GFS_NAT_CLIENTS": "4", "GFS_NAT_BYTES": "8000000"}
# a file whose read through the relay lasts several seconds at 20mbit, so the path opens during it
UPGRADE = {"GFS_NAT_BYTES": "8000000"}


def cannot_join(modules: Configuration) -> bool:
    """whether no peer can join under `modules`: it needs member records and certificates"""
    return (
        modules.get("discovery", "rendezvous") != "rendezvous"
        or modules.get("identity", "delegation_chain") != "delegation_chain"
    )


def run(mode: str, binary: Path, modules: Configuration) -> tuple[bool, float, str]:
    """runs the scenario in one mode: whether it passed, its seconds and its last line"""
    nat_mode, rate, _ = MODES[mode]
    if mode == "join" and cannot_join(modules):
        return True, 0.0, "skip: a peer joins only under rendezvous and delegation_chain"
    env = {**os.environ, "GFS_NAT_MODE": nat_mode, "GFS_PYTHON": sys.executable}
    env |= {"GFS_NAT_RATE": rate} if rate else {}
    env |= CROWD if mode == "crowd" else {}
    env |= UPGRADE if mode == "upgrade" else {}
    env |= {"GFS_NAT_MODULES": "\n".join(f"{k} = {v}" for k, v in modules.items())} if modules else {}
    start = time.monotonic()
    # in a session of its own, killed whole: the namespaces' peers go with it
    passed, output = run_whole(["bash", str(SCRIPT), str(binary)], env, TIMEOUT_S)
    lines = output.strip().splitlines()
    return passed, time.monotonic() - start, lines[-1] if lines else ""


def main() -> None:
    parser = argparse.ArgumentParser(prog="tools.matrix.network")
    parser.add_argument("--binary", type=Path, default=BINARY)
    parser.add_argument("--mode", default=",".join(MODES), help="modes, comma separated")
    parser.add_argument("--config", default="", help="a configuration of the matrix, by name")
    args = parser.parse_args()
    named = dict(configurations())
    if args.config and args.config not in named:
        parser.error(f"no such configuration: {args.config}")
    modules = named.get(args.config, {})
    if not sys.platform.startswith("linux"):
        print("skip: network namespaces are Linux only")
        return
    modes = [m.strip() for m in args.mode.split(",") if m.strip()]
    unknown = [m for m in modes if m not in MODES]
    if unknown:
        parser.error(f"no such mode: {', '.join(unknown)}")
    results: dict[str, dict[str, object]] = {}
    for mode in modes:
        passed, seconds, last = run(mode, args.binary, modules)
        results[mode] = {"passed": passed, "seconds": round(seconds), "last": last}
        verdict = "PASS" if passed else "FAIL"
        print(f"{verdict} {mode:<8} {seconds:5.0f}s  {MODES[mode][2]}: {last}", flush=True)
    print(json.dumps(results, indent=1))
    sys.exit(0 if all(r["passed"] for r in results.values()) else 1)


if __name__ == "__main__":
    main()
