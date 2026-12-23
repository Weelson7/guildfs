"""the Graph screen's views, each a page of text from what the backend gives: the guild, where one
file's segments live (blocks), one peer, one member, and the design (setup); pure, so the tests
check them without a backend
"""

from __future__ import annotations

from typing import Any

from rich.text import Text

from guildfs.local import Answer
from guildfs.tui.model import GuildGraph, measured
from guildfs.tui.window import human

# what each module's implementation does, as guildfs.ini says it
DOES = {
    "gcrush": "units placed by weight across failure domains (owners, regions)",
    "round_robin": "units dealt to the peers in turn (the baseline)",
    "por": "a read fetches from the holders measured fastest",
    "greedy_nearest": "a read fetches from the nearest holder (the baseline)",
    "replication": "Archive and Critical units copied whole to several peers",
    "erasure": "Archive and Critical units cut into k data and m parity units",
    "raw": "segments stored uncompressed",
    "lz4": "segments compressed with lz4",
    "plain": "units stored unsealed",
    "xchacha": "units sealed with XChaCha20-Poly1305",
    "aegis": "units sealed with AEGIS-256",
    "aead": "units sealed with an AEAD cipher",
    "delegation_chain": "members proven by certificates from the root",
    "flat_acl": "members listed in the guild file",
    "quorum_store": "path records on the keepers, read and written by quorum",
    "local_store": "path records in this client's state only",
    "local_disk": "a peer keeps its units on disk",
    "in_memory": "a peer keeps its units in memory",
    "tcp_direct": "members talk over TCP, through a relay when not reachable",
    "in_process": "members inside one process (tests)",
    "rendezvous": "members found from the guild file, then the records on the keepers",
    "static_address_book": "members found from the guild file alone",
    "gear": "segments cut by content, so an edit moves only the cuts near it",
    "fixed": "segments cut every fixed size (the baseline)",
    "swim": "liveness by round robin probes, indirect when one fails",
    "heartbeat": "liveness by pinging every member each round (the baseline)",
    "chain": "a unit sent once, each holder forwarding it to the next",
    "direct": "the writer sends a unit to every holder itself (the baseline)",
    "dynamic": "a free holder takes the next piece of a read; slow calls are hedged",
    "static": "pieces dealt to holders up front, retried on others",
    "standard": "the repair pass scans, audits and stores again what is missing",
    "full": "repair scans every path each pass",
    "selective": "repair scans the paths at risk first",
}
CLASSES = ("swarm", "archive", "critical")
CHARTER = "charter: not given by the backend (guild.toml holds it; the setup below is what runs)"


def erasure(setup: Answer | None) -> bool:
    return setup is not None and {"name": "redundancy", "implementation": "erasure"} in setup.items


def class_line(setup: Answer | None, storage_class: str) -> str:
    """what a storage class means under this setup"""
    if setup is None:
        return f"{storage_class}: setup unknown"
    s = setup.last
    if storage_class == "swarm":
        return f"swarm: {s.get('swarm_replicas', '?')} replicas, no repair"
    delay = s.get(f"{storage_class}_delay", "?")
    if erasure(setup):
        k, m = s.get("erasure_data", "?"), s.get("erasure_parity", "?")
        how = f"erasure k={k} m={m}: any {k} of {k}+{m} units rebuild a segment"
    else:
        how = f"{s.get(f'{storage_class}_replicas', '?')} replicas"
    extra = f", {s.get('critical_approvals', '?')} approvals to delete" if storage_class == "critical" else ""
    return f"{storage_class}: {how}, repaired after {delay} s{extra}"


def _head(title: str) -> Text:
    return Text(title, style="bold")


def _role(g: GuildGraph, v: dict[str, Any]) -> str:
    if v["kind"] == "user":
        return "user, approver" if v.get("approver") else "user"
    parts = ["keeper" if v.get("keeper") else "peer"]
    relayed = [g.label(a) for a, b, k in g.edges if k == "relayed_by" and b == v["id"]]
    parts += [f"relay of {', '.join(relayed)}" if relayed else "relay"] if v.get("relays") else []
    parts += ["learnt"] if v.get("learnt") else []
    return ", ".join(parts + (["revoked"] if v.get("revoked") else []))


def _reach(v: dict[str, Any]) -> Text:
    if v.get("reachable"):
        return Text("reachable", style="green")
    return Text("unreachable now", style="red")


def guild_page(g: GuildGraph) -> list[Text]:
    peers, users = g.of_kind("peer"), g.of_kind("user")
    roots = g.of_kind("root")
    keepers = [g.label(v["id"]) for v in peers if v.get("keeper")]
    regions = sorted({str(v["region"]) for v in peers if "region" in v})
    lines = [_head("Guild")]
    lines.append(Text(f"root {roots[0]['id'][:16] if roots else 'unknown'}: delegates every member"))
    lines.append(Text(f"{len(peers)} peers, {len(users)} users, keepers {', '.join(keepers) or 'none'}"))
    lines.append(Text(f"regions {', '.join(regions) or 'unknown'}"))
    lines.append(Text(CHARTER, style="dim"))
    for v in peers:
        line = Text(f"  {g.label(v['id']):<10} {_role(g, v):<16} ")
        line.append_text(_reach(v))
        where = f" region {v['region']}" if "region" in v else ""
        line.append(where + "".join(f", {x}" for x in measured(v)))
        lines.append(line)
    lines += [Text(f"  {g.label(v['id']):<10} {_role(g, v)}") for v in users]
    return lines


def file_page(g: GuildGraph, path: str, blocks: list[dict[str, Any]], setup: Answer | None) -> list[Text]:
    v = g.vertices.get(f"file:{path}", {})
    sc = str(v.get("storage_class", "swarm"))
    lines = [_head(f"File {path}")]
    size = human(v["size"]) if "size" in v else "size unknown"
    lines.append(Text(f"v{v.get('version', '?')}, {size}, health {v.get('health', 'unknown')}"))
    lines.append(Text(class_line(setup, sc)))
    lines.append(Text(f"{len(blocks)} segments (cut by content, 16 to 64 MiB):"))
    for i, b in enumerate(blocks):
        keys = [k for k in str(b.get("holders", "")).split(",") if k]
        names = [g.label(g.resolve(k)) for k in keys]
        line = Text(f"  #{i} at {human(int(b['offset']))}, {human(int(b['length']))}: ")
        line.append(", ".join(names) or "no holder", style="" if names else "red")
        down = [n for k, n in zip(keys, names, strict=True) if not g.vertices[g.resolve(k)].get("reachable")]
        line.append(f" ({', '.join(down)} unreachable)" if down else "", style="red")
        lines.append(line)
    return lines


def peer_page(g: GuildGraph, vid: str) -> list[Text]:
    v = g.vertices[vid]
    lines = [_head(f"Peer {g.label(vid)}"), Text(f"key {vid[:16]}, {_role(g, v)}")]
    line = Text("now ")
    line.append_text(_reach(v))
    line.append(f", liveness {v.get('liveness', 'unknown')}")
    lines.append(line)
    lines.append(Text(", ".join(measured(v)) or "nothing measured yet"))
    where = [f"{k} {v[k]}" for k in ("address", "region", "owner") if k in v]
    where += [f"capacity {human(v['capacity'])}"] if "capacity" in v else []
    lines.append(Text(", ".join(where) or "address unknown"))
    held = [
        (g.label(a), f.get("held_bytes", 0))
        for (a, b, k), f in zip(g.edges, g.edge_fields, strict=True)
        if k == "holds" and b == vid
    ]
    total = sum(n for _, n in held)
    lines.append(Text(f"holds {len(held)} files, {human(total)}:"))
    lines += [Text(f"  {name}: {human(n)}") for name, n in held]
    return lines


def member_page(g: GuildGraph, vid: str) -> list[Text]:
    v = g.vertices[vid]
    by = [
        g.label(a) if g.vertices[a]["kind"] != "root" else f"root {a[:8]}"
        for a, b, k in g.edges
        if k == "delegates" and b == vid
    ]
    lines = [_head(f"Member {g.label(vid)}"), Text(f"key {vid[:16]}, {_role(g, v)}")]
    lines.append(Text(f"delegated by {', '.join(by) or 'unknown (no delegation edge)'}"))
    may = ["read and write files"]
    if v["kind"] == "peer":
        may += ["store units for the guild"]
        may += ["keep path records and vote in quorums"] if v.get("keeper") else []
        may += ["relay members not reachable directly"] if v.get("relays") else []
    else:
        may += ["approve a Critical deletion"] if v.get("approver") else []
    lines.append(Text("may " + ", ".join(may)))
    return lines


def design_page(setup: Answer | None) -> list[Text]:
    if setup is None:
        return [Text("Asking the backend for its setup...")]
    lines = [_head("Design: a module for each interface")]
    for m in setup.items:
        line = Text(f"  {m['name']:<11} {m['implementation']:<19}", style="")
        line.append(DOES.get(m["implementation"], ""), style="dim")
        lines.append(line)
    lines += [Text(""), _head("Storage classes")]
    lines += [Text("  " + class_line(setup, c)) for c in CLASSES]
    s = setup.last
    lines.append(Text(f"  scrub every {s.get('scrub', '?')} s, repair scan {s.get('repair_scan', '?')} s"))
    return lines
