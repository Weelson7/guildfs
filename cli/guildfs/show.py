"""the guildfs command's Rich output: tables for ls, history and status, a line for the rest
imported only when output is shown, so --json needs nothing but the standard library
colour carries meaning only: red an unreachable peer or a file at risk or unavailable, green a protected file
"""

from __future__ import annotations

import argparse
import json
from collections.abc import Callable
from typing import Any

from rich.console import Console
from rich.table import Table
from rich.text import Text

from guildfs.local import event_line, revoked_line, sync_line

UNAVAILABLE = "red"
PROTECTED = "green"
HEALTH_STYLES = {"protected": PROTECTED, "at risk": UNAVAILABLE, "unavailable": UNAVAILABLE}


def show(command: str, value: Any, args: argparse.Namespace) -> None:
    def table(title: str, columns: list[str], rows: list[list[Text]]) -> Table:
        t = Table(title=title, title_justify="left")
        for c in columns:
            t.add_column(c, justify="right" if c in ("Version", "Size") else "left")
        for r in rows:
            t.add_row(*r)
        return t

    out = Console(highlight=False, markup=False)
    if command == "ls":
        rows = [
            [
                Text(e["path"]),
                Text(f"v{e['version']}"),
                Text(e["storage_class"]),
                Text(str(e["size"])),
                Text(e["health"], style=HEALTH_STYLES.get(e["health"], "")),
                Text(f"{e['versions']} versions" if e["versions"] > 1 else ""),
            ]
            for e in value
        ]
        out.print(table("Files", ["Path", "Version", "Class", "Size", "Health", "Conflict"], rows))
    elif command == "history":
        rows = [
            [
                Text(f"v{e['version']}"),
                Text(e["kind"]),
                Text(e["storage_class"]),
                Text(str(e["size"])),
            ]
            for e in value
        ]
        out.print(table(f"History of {args.path}", ["Version", "Kind", "Class", "Size"], rows))
    elif command == "status":
        rows = [
            [
                Text(p["name"]),
                Text(p["id"]),
                Text(p["address"]),
                Text(("keeper" if p["keeper"] else "") + (", revoked" if p["revoked"] else "")),
                Text("reachable") if p["reachable"] else Text("unreachable", style=UNAVAILABLE),
            ]
            for p in value
        ]
        out.print(Text(f"backend of {args.state} running"), soft_wrap=True)
        out.print(table("Peers", ["Peer", "Key", "Address", "Role", "State"], rows))
    elif command == "events":
        for e in value:
            out.print(Text(event_line(e)), soft_wrap=True)
    elif command == "graph":
        # each vertex by its name, then each edge between names: what --dot draws, as text
        names = {v["id"]: _name(v) for v in value["vertices"]}
        rows = [[Text(v["kind"]), Text(names[v["id"]]), Text(_facts(v))] for v in value["vertices"]]
        out.print(table("Vertices", ["Kind", "Name", "Facts"], rows))
        rows = [
            [
                Text(names.get(e["from"], e["from"][:8])),
                Text(e["kind"]),
                Text(names.get(e["to"], e["to"][:8])),
            ]
            for e in value["edges"]
        ]
        out.print(table("Edges", ["From", "Kind", "To"], rows))
    else:
        out.print(Text(_line(command, value, args)), soft_wrap=True)


def _name(v: dict[str, Any]) -> str:
    """a graph vertex as a person reads it: its name, the root by its short key, a file by its path"""
    if v.get("name"):
        return str(v["name"])
    return f"root {v['id'][:8]}" if v["kind"] == "root" else v["id"].removeprefix("file:")


def _facts(v: dict[str, Any]) -> str:
    """what a graph vertex says besides its id, kind and name"""
    left = ("id", "kind", "name")
    return ", ".join(f"{k} {x}" for k, x in v.items() if k not in left and x not in (None, "", False))


def _line(command: str, v: Any, args: argparse.Namespace) -> str:
    """a command's answer in one line"""
    stale = "; some keepers did not answer, so a newer version may exist"
    clash = "; {} versions are current, a conflict: this is the newest (guildfs history shows them)"
    lines: dict[str, Callable[[], str]] = {
        "put": lambda: f"{v['path']} v{v['version']}",
        "get": lambda: (
            f"{v['path']} -> {v['local']} ({v['size']} bytes{'' if v['complete'] else stale}"
            f"{clash.format(v['versions']) if v['versions'] > 1 else ''})"
        ),
        "rm": lambda: (
            f"{v['path']} deleted in v{v['version']}"
            if v["deleted"]
            else f"{v['path']}: approval {v['approvals']} of {v['required']} recorded"
        ),
        "restore": lambda: f"{v['path']} restored as v{v['version']}",
        "mv": lambda: f"{v['from']} -> {v['path']} v{v['version']}",
        "snapshot": lambda: (
            ", ".join(f"{n} ({f} files)" for n, f in v["snapshots"].items()) or "no snapshot"
            if "snapshots" in v
            else f"snapshot {args.name} dropped"
            if args.drop
            else (
                f"{v['restored']} files restored from {args.name}"
                if args.restore
                else f"snapshot {args.name} of {v['files']} files"
            )
        ),
        "cache": lambda: f"{v['path']}: {v['segments']} segments cached on {v['peer']}",
        "sync": lambda: sync_line(v),
        "revoke": lambda: revoked_line(v),
        "init": lambda: f"root key {v['root']}: put it in [guild] as root",
        "invite": lambda: f"key {v['key']}: put it in guild.toml as this member's key",
        "start": lambda: f"backend of {v['started']} running, process {v['pid']}",
        "stop": lambda: f"backend of {v['stopped']} stopped",
    }
    return lines[command]() if command in lines else json.dumps(v)
