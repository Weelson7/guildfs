"""Regenerates every P6 table into eval/results.json and eval/results.md, each measure the median
and range of RUNS runs, the variants of each experiment interleaved within every run. Needs the
gcc preset built; the network experiments need unprivileged user namespaces and iptables
(deploy/nat/run.sh). Prints an estimate of the time first.

Usage: python -m tools.eval.run_all [--runs N] [--only NAME ...] [--small]
With --only, the other experiments keep the results of their last run. --small runs smaller
files, to prove the experiments work, not to measure. In results.md, the table of each
experiment run is replaced and the text around it kept; a new experiment's table comes with the
model it is read against.
"""

from __future__ import annotations

import argparse
import json
import os
import time
from collections.abc import Callable
from typing import NamedTuple

from tools.eval import benches, cost, durability, local, network, scaling, tuning
from tools.eval.stats import RUNS, Row
from tools.gates.common import ROOT

OUT = ROOT / "eval"


class Experiment(NamedTuple):
    title: str
    run: Callable[[int], list[Row]]
    seconds_per_run: int  # at full size on an idle machine, measured on 2026-11-24
    model: str = ""


EXPERIMENTS: dict[str, Experiment] = {
    "benches": Experiment("Placement, routing and identity (bench programs)", benches.benches, 15),
    "throughput": Experiment("Throughput and storage per scheme and cipher (loopback)", local.throughput, 30),
    "repair_delay": Experiment(
        "Time to protect a lost holder's files again per delay", local.repair_delays, 60
    ),
    "relay": Experiment("Relayed against direct, through two emulated NATs", network.relayed_direct, 100),
    "uplinks": Experiment("Repair over home uplinks against Architecture §14", network.repair_uplinks, 40),
    "scaling": Experiment(
        "Scaling over clients in the data center (bench_guild)",
        scaling.scaling,
        240,
        "Model: strong scaling (16 files in all, split among p clients) is read with Amdahl's"
        " law, f = (1/S - 1/p) / (1 - 1/p); weak scaling (the same files per client, so the"
        " bytes grow with p, as bench_guild does by default) with Gustafson's, f = (p - S) /"
        " (p - 1). S is the median MB/s at p over the median at one client. Six peers and the"
        " clients share one process and one machine, so p clients also share its cores.",
    ),
    "tuning": Experiment(
        "The tuning keys that bear on throughput, one at a time (bench_guild)",
        tuning.tuning,
        200,
        "Each key of [tuning] is moved alone around its default, the others at theirs. A default"
        " stays unless another value gains for one shape of load and loses for none, beyond the"
        " spread of the runs.",
    ),
    "cost": Experiment(
        "Single-thread references against the guild (not yet a COST)",
        cost.cost,
        10,
        "Model (McSherry, COST): a system is worth scaling once it beats one thread on the same"
        " bytes. Each crossing column is the fewest clients of the strong scaling table whose"
        " median MB/s reaches the reference, or never in the measured range.",
    ),
    "wan_clients": Experiment(
        "Concurrent clients through one emulated uplink (NAT scenario, relayed)",
        network.wan_clients,
        200,
        "Model: every client behind b's NAT sends through b's one uplink, so the uplink bounds"
        " the sum and each client gets rate / clients (uplink_share_MBps). put_MBps counts the"
        " bytes of every client.",
    ),
    "declustered": Experiment(
        "Declustered repair over 4, 6 and 8 keepers (20mbit uplinks)",
        network.declustered,
        240,
        "Model (hw3, declustered recovery): each segment's primary rewrites its lost unit, so"
        " the survivors send in parallel and the time is the lost bytes over the aggregate"
        " uplink of the keepers - 1 survivors (declustered_s); one_uplink_s is Architecture"
        " §14's estimate, over one uplink. transfer_s is repair_s less the 2 s repair delay.",
    ),
    "repair_window": Experiment(
        "Repair window against the guild's MTBF (model, nothing measured)",
        durability.repair_window,
        0,
        "Model (L3, hw3 part 2): repair_h is the bytes of one peer over `senders` uplinks;"
        " guild_mtbf_h is the peer MTBF (10,000 h, assumed) over the peers; q is one peer's"
        " chance to fail inside the window; p_loss is the chance that enough other holders of"
        " one unit fail inside it (any 1 of 1 for 2 copies, 2 of 2 for 3, 2 of 5 for erasure"
        " 4+2), and p_any_second_failure that any other peer does. Failures are taken as"
        " independent and exponential; owners leaving are not independent, which is why owner"
        " is a failure domain.",
    ),
}


def _cell(v: object) -> str:
    if isinstance(v, dict):
        return f"{v['median']:.3g} ({v['min']:.3g} to {v['max']:.3g})"
    return "" if v is None else str(v)


def _table(rows: list[Row]) -> list[str]:
    columns = list(dict.fromkeys(c for r in rows for c in r))
    lines = ["| " + " | ".join(columns) + " |", "|" + "---|" * len(columns)]
    return lines + ["| " + " | ".join(_cell(r.get(c)) for c in columns) + " |" for r in rows]


def _sections(text: str) -> tuple[list[str], dict[str, list[str]]]:
    """the lines before the first section, and each section's lines by title"""
    head: list[str] = []
    sections: dict[str, list[str]] = {}
    current = head
    for line in text.splitlines():
        if line.startswith("## "):
            current = sections.setdefault(line[3:], [])
        else:
            current.append(line)
    return head, sections


def _with_table(lines: list[str], table: list[str]) -> list[str]:
    """`lines` with their first table replaced by `table`, or `table` added after them"""
    at = [i for i, line in enumerate(lines) if line.startswith("|")]
    if not at:
        return ["", *table, *lines]
    end = next((i for i in range(at[0], len(lines)) if not lines[i].startswith("|")), len(lines))
    return lines[: at[0]] + table + lines[end:]


def _write_md(results: dict[str, list[Row]], ran: list[str]) -> None:
    md = OUT / "results.md"
    old = md.read_text("utf-8") if md.exists() else "# P6 results\n"
    head, sections = _sections(old)
    for name in ran:
        e = EXPERIMENTS[name]
        lines = sections.get(e.title) or ["", e.model, ""]
        sections[e.title] = _with_table(lines, _table(results[name]))
    body = [*head]
    for title, lines in sections.items():
        body += [""] if body and body[-1] else []
        body += [f"## {title}", *lines]
    md.write_text("\n".join(body).rstrip() + "\n", "utf-8")


def main() -> int:
    p = argparse.ArgumentParser()
    p.add_argument("--runs", type=int, default=RUNS)
    p.add_argument("--only", nargs="*", choices=list(EXPERIMENTS), default=list(EXPERIMENTS))
    p.add_argument("--small", action="store_true")
    args = p.parse_args()
    os.environ["GFS_EVAL_SMALL"] = "1" if args.small else "0"
    estimate = sum(EXPERIMENTS[n].seconds_per_run for n in args.only) * args.runs
    print(f"estimate: {estimate / 60:.0f} min at full size on an idle machine", flush=True)
    OUT.mkdir(exist_ok=True)
    saved = OUT / "results.json"
    results: dict[str, list[Row]] = json.loads(saved.read_text("utf-8")) if saved.exists() else {}
    for name in args.only:
        start = time.monotonic()
        results[name] = EXPERIMENTS[name].run(args.runs)
        print(f"{name}: {time.monotonic() - start:.0f} s", flush=True)
        # saved after each one: cost reads the scaling just measured, and a failure keeps the rest
        saved.write_text(json.dumps(results, indent=1) + "\n", "utf-8")
        _write_md(results, [name])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
