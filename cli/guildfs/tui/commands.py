"""the commands beyond put and get, each a form whose answers become the command line's arguments
for the guildfs command's own function (guildfs.__main__): snapshot, cache, one pass of sync,
revoke, invite and seal; an error is said in one line
"""

from __future__ import annotations

import argparse
from collections.abc import Callable
from functools import partial
from pathlib import Path
from typing import TYPE_CHECKING, Any

from guildfs import __main__ as cli
from guildfs.local import revoked_line, sync_line
from guildfs.tui.dialogs import Answers, Form

if TYPE_CHECKING:
    from guildfs.tui.base import Base

ACTIONS = ("take", "restore", "drop", "list")
Fields = list[tuple[str, str, str]]


def _path(text: str) -> Path:
    return Path(text).expanduser().absolute()


def _snapshot(got: Answers) -> argparse.Namespace:
    if got["action"] not in ACTIONS or not (got["name"] or got["action"] == "list"):
        raise ValueError(f"a name, and an action of {', '.join(ACTIONS)}")
    action = got["action"]
    return argparse.Namespace(
        **got, restore=action == "restore", drop=action == "drop", list=action == "list"
    )


def _sync(state: Path, got: Answers) -> argparse.Namespace:
    if got["class"] not in cli.CLASSES or not _path(got["folder"]).is_dir():
        raise ValueError(f"{got['folder']} is no folder, or the class is not one of {', '.join(cli.CLASSES)}")
    return argparse.Namespace(
        folder=_path(got["folder"]),
        prefix=got["prefix"],
        state=str(state),
        storage_class=got["class"],
        emptied=False,
        watch=False,
        interval=0.0,
    )


def _revoke(got: Answers) -> argparse.Namespace:
    if not got["name"]:
        raise ValueError("a member's name or key")
    return argparse.Namespace(name=got["name"], at=got["at"] or None)


def _keys(command: str, got: Answers) -> argparse.Namespace:
    if command == "invite" and got["role"] not in cli.ROLES:
        raise ValueError(f"a role of {', '.join(cli.ROLES)}")
    if not got["file"] or not got["by"]:
        raise ValueError("a file and the identity file of who signs")
    return argparse.Namespace(
        command=command, file=_path(got["file"]), by=_path(got["by"]), role=got.get("role")
    )


def _said(name: str, d: dict[str, Any]) -> str:
    if name == "snapshot" and "snapshots" in d:
        return ", ".join(f"{n} ({f} files)" for n, f in d["snapshots"].items()) or "no snapshot"
    if name == "snapshot":
        did = "dropped" if d.get("dropped") else f"{d.get('restored', d.get('files'))} files"
        return f"snapshot {d['snapshot']}: {did}"
    if name == "cache":
        return f"{d['path']} cached on {d['peer']}: {d['segments']} segments"
    if name == "sync":
        return f"sync: {sync_line(d)}"
    if name == "revoke":
        return revoked_line(d)
    return f"{name}: key {d.get('key', '')[:16]}" if name == "invite" else f"{name}: sealed"


# each command: its title, its fields given the file chosen, and its arguments from the answers
def forms(state: Path, chosen: str) -> dict[str, tuple[str, Fields, Callable[[Answers], Any]]]:
    by = ("by", "Identity file of who signs (a founder for seal)", "")
    return {
        "snapshot": (
            "Snapshot a prefix",
            [
                ("name", "Name", ""),
                ("prefix", "Prefix", ""),
                ("action", "take, restore, drop or list", "take"),
            ],
            _snapshot,
        ),
        "cache": (
            "Keep a copy near you",
            [("path", "Guild path", chosen), ("peer", "Peer", "")],
            lambda got: argparse.Namespace(**got),
        ),
        "sync": (
            "Sync a folder once",
            [("folder", "Local folder", ""), ("prefix", "Prefix", ""), ("class", "Storage class", "swarm")],
            partial(_sync, state),
        ),
        "revoke": (
            "Revoke a member (a founder)",
            [("name", "Name or key", ""), ("at", "From when: empty now, start, +2h, a date", "")],
            _revoke,
        ),
        "invite": (
            "Invite a member",
            [("file", "New identity file", ""), by, ("role", ", ".join(cli.ROLES), "member")],
            partial(_keys, "invite"),
        ),
        "seal": ("Seal the guild file", [("file", "Guild file", ""), by], partial(_keys, "seal")),
    }


def ask(screen: Base, name: str, chosen: str = "") -> None:
    """the command's form, then the command in a worker, its outcome said in one line"""
    link = screen.guild.link
    title, fields, make = forms(link.state, chosen)[name]

    def job(args: argparse.Namespace) -> str:
        try:
            if name in ("invite", "seal"):
                return _said(name, cli._keys(args))
            with link.backend() as b:
                return _said(name, cli.COMMANDS[name](b, args))
        except RuntimeError as e:
            raise ValueError(str(e)) from e

    def done(message: str) -> None:
        screen.notify(message, timeout=8)
        screen.action_reload()

    def answered(got: Answers | None) -> None:
        if not got:
            return
        try:
            args = make(got)
        except ValueError as e:
            screen.notify(f"{name}: {e}", severity="error")
            return
        screen.background(partial(job, args), done, group="command")

    screen.app.push_screen(Form(title, fields), answered)
