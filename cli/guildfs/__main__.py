"""The guildfs command (Roadmap P3): a thin client of this machine's backend.

  guildfs start [peer] [--data DIR]                     run the backend in the background
  guildfs stop                                          stop it; transfers in flight fail cleanly
  guildfs serve [peer] [--data DIR]                     run the backend in the foreground
  guildfs status                                        whether it runs, and the guild's peers
  guildfs put <local> <path> [--class swarm|archive|critical]
  guildfs get <path> <local> [--offset N] [--length N]
  guildfs ls [prefix]
  guildfs rm <path>                                     a Critical file needs approvers
  guildfs restore <path>                                undo a deletion while its retention lasts
  guildfs mv <path> <new-path>                          rename a file; no byte moves
  guildfs history <path>
  guildfs snapshot <name> [prefix] [--restore | --drop] take, restore or drop a snapshot
  guildfs snapshot --list                               the snapshots taken
  guildfs cache <path> <peer>                           copy a file to a peer near you
  guildfs sync <folder> [prefix] [--class CLASS] [--watch [--interval S]] [--emptied]
                                                        keep a folder and a prefix in step
  guildfs revoke <name|key> [--at WHEN]                 a founder revokes a member, from now on
  guildfs graph [prefix] [--dot] [--view file PATH | peer NAME | member NAME]
                                                        what this machine knows of the guild, or
                                                        one file's segments, one peer, one member
  guildfs events [--follow] [--count N]                 what the backend saw happen
  guildfs tui                                           the full-screen client (needs Textual)
  guildfs init <file>                                   a new guild root's identity file
  guildfs invite <file> --by <inviter-file> --role member|user|peer|relay|keeper|approver|founder
                                                        a member's identity file, or its renewal

The backend (guildfsd, app/backend.hpp) is one process per state directory: it runs the peer
[machine] peer names, if any, and the client of the member [machine] user or identity names, as
this machine's setup says (--setup, default guildfs.ini). start and serve take --guild FILE,
--as USER, --identity FILE (the peer's identity file when it runs a peer) and --data DIR in place
of what [machine] says; every other command talks to the running backend of the state directory
(--state DIR, else [machine] state) and fails, saying how to start one, when none runs. init and
invite need no guild and no backend: they run guildfsd once. guildfsd is found through $GUILDFSD,
then the PATH, then this repository's build (the gcc preset, or mingw on Windows).

Every command takes --json, which prints one JSON value on stdout instead of Rich output and needs
the standard library alone; an error is then {"error": message}. Otherwise errors are printed as
`guildfs: <message>` on stderr. Options go before or after the command. A failed command exits
with status 1, a usage error with 2. Colour carries meaning only: red is an unreachable peer, or a
file at risk or unavailable; green is a protected file. A get or ls that could not reach a quorum
of keepers says so: what it read may be out of date.
"""

from __future__ import annotations

import argparse
import configparser
import contextlib
import datetime
import json
import os
import shutil
import subprocess
import sys
import time
from collections.abc import Callable
from pathlib import Path
from typing import Any, NoReturn

from guildfs import __version__
from guildfs.local import Backend, BackendError, event_line, listening
from guildfs.sync import Pair, sync

CLASSES = ("swarm", "archive", "critical")
UNIT_SECONDS = {"s": 1, "m": 60, "h": 3600, "d": 86400}
MOST = 1 << 63  # what a number of the local interface stays under
VIEWS = ("file", "peer", "member")
REVOKE_AT = (
    "from when it counts (default: now). What the member signed before stays trusted. A time "
    "ahead (+2h, +3d) retires a peer: no unit goes to it, the keepers store again what it holds, "
    "and it serves until then. A past date, or `start`, also distrusts what a stolen key signed "
    "since."
)
ROLES = ("member", "user", "peer", "relay", "keeper", "approver", "founder")
USAGE_ERROR = 2
START_TIMEOUT_S = 60.0
STOP_TIMEOUT_S = 60.0
POLL_S = 0.05
INTERRUPTED = 130  # the shell's status for a command ended by ctrl-c
# what an interrupt leaves behind, for the commands that change the guild
INTERRUPT = {
    "put": "interrupted; a file the backend already had whole is still stored: guildfs ls shows "
    "it, guildfs rm removes it",
    "sync": "interrupted; the files already put or got stay, the next sync does the rest",
}
BACKEND_OPTIONS = ("guild", "user", "identity", "data")  # what start and serve alone take
ENTRY_KEYS = ("path", "version", "kind", "storage_class", "size", "versions", "untrusted")


class _Parser(argparse.ArgumentParser):
    """reports a usage error as {"error": message} when --json was asked for"""

    json_errors = False

    def error(self, message: str) -> NoReturn:
        if self.json_errors:
            print(json.dumps({"error": message}))
            sys.exit(USAGE_ERROR)
        super().error(message)


def _options(p: argparse.ArgumentParser, default: Callable[[Any], Any]) -> None:
    p.add_argument("--json", action="store_true", default=default(False), help="print JSON")
    p.add_argument("--setup", default=default("guildfs.ini"), help="this machine's setup")
    p.add_argument("--state", default=default(""), help="the backend's state directory")
    p.add_argument("--guild", default=default(""), help="the guild file (start, serve)")
    p.add_argument("--as", dest="user", default=default(""), help="act as this [[user]] (start)")
    p.add_argument("--identity", default=default(""), help="an identity file (start, serve)")
    p.add_argument("--data", default=default(""), help="the peer's data directory (start, serve)")


def _parser(json_errors: bool) -> _Parser:
    # options go before or after the command; SUPPRESS keeps a subparser from resetting what was
    # given before it
    _Parser.json_errors = json_errors
    common = _Parser(add_help=False)
    _options(common, lambda _: argparse.SUPPRESS)
    p = _Parser(prog="guildfs", description="A filesystem for a guild of machines.")
    _options(p, lambda value: value)
    p.add_argument("--version", action="version", version=f"guildfs {__version__}")
    sub = p.add_subparsers(dest="command", required=True)
    for command in ("start", "serve"):
        sub.add_parser(command, parents=[common]).add_argument("peer", nargs="?", default="")
    for command in ("stop", "status", "tui"):
        sub.add_parser(command, parents=[common])
    sub.add_parser("init", parents=[common]).add_argument("file", type=Path)
    invite = sub.add_parser("invite", parents=[common])
    invite.add_argument("file", type=Path)
    invite.add_argument("--by", type=Path, required=True)
    invite.add_argument("--role", choices=ROLES, required=True)
    seal = sub.add_parser("seal", parents=[common])
    seal.add_argument("file", type=Path)
    seal.add_argument("--by", type=Path, required=True)
    put = sub.add_parser("put", parents=[common])
    put.add_argument("local", type=Path)
    put.add_argument("path")
    put.add_argument("--class", dest="storage_class", choices=CLASSES, default="swarm")
    get = sub.add_parser("get", parents=[common])
    get.add_argument("path")
    get.add_argument("local", type=Path)
    get.add_argument("--offset", type=_count, default=0, help="first byte to read")
    get.add_argument("--length", type=_count, default=None, help="bytes to read; all by default")
    sub.add_parser("ls", parents=[common]).add_argument("prefix", nargs="?", default=None)
    graph = sub.add_parser("graph", parents=[common])
    graph.add_argument("prefix", nargs="?", default=None, help="list the files under it too")
    graph.add_argument("--dot", action="store_true", help="print it for Graphviz")
    graph.add_argument("--view", nargs=2, metavar=("VIEW", "NAME"), help="file PATH, peer NAME, member NAME")
    events = sub.add_parser("events", parents=[common])
    events.add_argument("--follow", action="store_true", help="wait for more until ctrl-c")
    events.add_argument("--count", type=_count, default=None, help="stop after this many")
    for command in ("rm", "restore", "history"):
        sub.add_parser(command, parents=[common]).add_argument("path")
    move = sub.add_parser("mv", parents=[common])
    move.add_argument("path")
    move.add_argument("to")
    cache = sub.add_parser("cache", parents=[common])
    cache.add_argument("path")
    cache.add_argument("peer", help="its name in guild.toml, or its key")
    sync_ = sub.add_parser("sync", parents=[common])
    sync_.add_argument("folder", type=Path)
    sync_.add_argument("prefix", nargs="?", default="")
    sync_.add_argument("--class", dest="storage_class", choices=CLASSES, default="swarm")
    sync_.add_argument("--watch", action="store_true", help="repeat until interrupted")
    sync_.add_argument("--emptied", action="store_true", help="the folder was emptied on purpose")
    sync_.add_argument("--interval", type=float, default=5.0, help="seconds between passes")
    _snapshot_and_revoke(sub, common)
    return p


def _count(text: str) -> int:
    """a count of bytes: a whole number from 0 that fits the local interface's 63 bits"""
    if not text.isdigit() or int(text) >= MOST:
        raise argparse.ArgumentTypeError(f"{text!r} is no whole number from 0 below 2^63")
    return int(text)


def _snapshot_and_revoke(sub: Any, common: argparse.ArgumentParser) -> None:
    snap = sub.add_parser("snapshot", parents=[common])
    snap.add_argument("name", nargs="?", default="")
    snap.add_argument("prefix", nargs="?", default="")
    action = snap.add_mutually_exclusive_group()
    action.add_argument("--list", action="store_true", help="the snapshots taken, with their files")
    action.add_argument("--restore", action="store_true", help="make its versions current again")
    action.add_argument("--drop", action="store_true", help="let purge free what only it kept")
    revoke = sub.add_parser("revoke", parents=[common])
    revoke.add_argument("name")
    revoke.add_argument("--at", metavar="WHEN", help=REVOKE_AT)


# the commands, each a JSON value from the backend


def _entry(e: dict[str, Any]) -> dict[str, Any]:
    return {k: e[k] for k in ENTRY_KEYS}


def _put(b: Backend, args: argparse.Namespace) -> Any:
    return {"path": args.path, "version": b.put(args.local, args.path, args.storage_class)}


def _get(b: Backend, args: argparse.Namespace) -> Any:
    d = b.get(args.path, args.local, args.offset, args.length).last
    return {
        "path": args.path,
        "local": str(args.local),
        "size": d["size"],
        "complete": d["complete"],
        "versions": d["versions"],
    }


def _ls(b: Backend, args: argparse.Namespace) -> Any:
    keys = (*ENTRY_KEYS, "health", "complete")
    return [{k: e[k] for k in keys} for e in b.ls(args.prefix or "")]


def _rm(b: Backend, args: argparse.Namespace) -> Any:
    return {"path": args.path, **b.rm(args.path)}


def _restore(b: Backend, args: argparse.Namespace) -> Any:
    return {"path": args.path, "version": b.request("restore", path=args.path).last["version"]}


def _mv(b: Backend, args: argparse.Namespace) -> Any:
    moved = b.request("rename", **{"from": args.path, "to": args.to}).last
    return {"path": args.to, "from": args.path, "version": moved["version"]}


def _history(b: Backend, args: argparse.Namespace) -> Any:
    return [_entry(e) for e in b.request("history", path=args.path).items]


def _snapshot(b: Backend, args: argparse.Namespace) -> Any:
    if getattr(args, "list", False):
        return {"snapshots": {s["name"]: s["files"] for s in b.request("snapshots").items}}
    if args.drop:
        b.request("drop_snapshot", name=args.name)
        return {"snapshot": args.name, "dropped": True}
    if args.restore:
        n = b.request("restore_snapshot", name=args.name).last["restored"]
        return {"snapshot": args.name, "restored": n}
    n = b.request("snapshot", name=args.name, prefix=args.prefix).last["files"]
    return {"snapshot": args.name, "files": n}


def _cache(b: Backend, args: argparse.Namespace) -> Any:
    n = b.request("cache", path=args.path, peer=args.peer).last["segments"]
    return {"path": args.path, "peer": args.peer, "segments": n}


def _sync(b: Backend, args: argparse.Namespace) -> Any:
    state = Path(args.state)
    pair = Pair(args.folder, args.prefix, state, args.storage_class, args.emptied, lambda: Backend(state))
    c = sync(b, pair, args.watch, args.interval)
    return {"put": c.put, "got": c.got, "deleted": c.deleted, "skipped": c.skipped}


def revoked_at(when: str, now: float) -> int:
    """--at as microseconds since the Unix epoch: `start`, +N and a unit (s, m, h, d), or a date"""
    if when == "start":
        return 0
    if when[:1] == "+" and when[-1:] in UNIT_SECONDS and when[1:-1].isdigit():
        return int((now + int(when[1:-1]) * UNIT_SECONDS[when[-1]]) * 1e6)
    try:
        return int(datetime.datetime.fromisoformat(when).timestamp() * 1e6)
    except ValueError:
        raise RuntimeError(f"revoke: --at {when} is not start, +N[smhd] or a date") from None


def _revoke(b: Backend, args: argparse.Namespace) -> Any:
    if args.at is None:
        b.request("revoke", name=args.name)
        return {"revoked": args.name}
    at = revoked_at(args.at, time.time())
    if not 0 <= at < MOST:
        raise RuntimeError(f"revoke: --at {args.at} is too far")
    b.request("revoke", name=args.name, at_us=at)
    return {"revoked": args.name, "at_us": at}


def _status(b: Backend, _: argparse.Namespace) -> Any:
    keys = ("name", "id", "address", "keeper", "reachable", "revoked")
    return [{k: p[k] for k in keys} for p in b.request("status").items]


def _graph(b: Backend, args: argparse.Namespace) -> Any:
    """as the TUI's Graph screen has it: a learnt member's key resolved in the edges"""
    from guildfs.tui.model import GuildGraph  # noqa: PLC0415 (only graph needs it)

    view = getattr(args, "view", None)
    prefix = "" if view and view[0] in ("file", "peer") else args.prefix
    fields = {} if prefix is None else {"prefix": prefix}
    g = GuildGraph.of(b.request("graph", **fields).items)
    if not view:
        return g.json()
    if view[0] not in VIEWS:
        raise RuntimeError(f"graph: --view {view[0]} is not one of {', '.join(VIEWS)}")
    if not view[1]:
        raise RuntimeError(f"graph: --view {view[0]} needs a name")
    blocks = b.request("blocks", path=view[1]).items if view[0] == "file" else []
    return one_view(g.json(), view, blocks)


def one_view(graph: dict[str, list[dict[str, Any]]], view: list[str], blocks: list[dict[str, Any]]) -> Any:
    """the part of the graph one view shows: a file, its segments and their holders; a peer, what
    it holds and its relays; a member and who delegated it"""
    kind, name = view
    by_name = {v.get("name") or v["id"].removeprefix("file:"): v["id"] for v in graph["vertices"]}
    vid = f"file:{name}" if kind == "file" else by_name.get(name, name)
    if kind != "file" and vid not in {v["id"] for v in graph["vertices"]}:
        raise RuntimeError(f"graph: no {kind} named {name}")
    if kind == "file":
        segments = [
            {"id": f"segment:{i}", "kind": "segment", "name": f"#{i} at {s['offset']}, {s['length']} B"}
            for i, s in enumerate(blocks)
        ]
        edges = [{"from": vid, "to": s["id"], "kind": "has"} for s in segments]
        edges += [
            {
                "from": f"segment:{i}",
                "to": next((v for v in by_name.values() if k.startswith(v)), k),
                "kind": "holds",
            }
            for i, s in enumerate(blocks)
            for k in str(s["holders"]).split(",")
            if k
        ]
    else:
        edges = [e for e in graph["edges"] if vid in (e["from"], e["to"])]
        edges = [e for e in edges if kind == "peer" or e["kind"] == "delegates"]
        segments = []
    ends = {vid} | {e["from"] for e in edges} | {e["to"] for e in edges}
    vertices = [v for v in graph["vertices"] if v["id"] in ends]
    known = {v["id"] for v in vertices}
    vertices += [
        {"id": x, "kind": "peer", "name": x[:8]} for x in ends - known if not x.startswith("segment:")
    ]
    return {"vertices": vertices + segments, "edges": edges}


def _events(b: Backend, args: argparse.Namespace) -> Any:
    """the events the backend keeps; with --follow, each as it comes, one per line"""
    fields: dict[str, object] = {} if args.count is None else {"count": args.count}
    if not args.follow:
        return b.request("events", **fields).items
    show: Callable[[dict[str, Any]], str] = json.dumps if args.json else event_line
    with contextlib.suppress(KeyboardInterrupt):
        b.follow(lambda e: print(show(e), flush=True), "events", follow=True, **fields)
    return None


def quoted(text: str) -> str:
    """`text` as it stands inside a Graphviz string: a path may hold a quote or a backslash"""
    return text.replace("\\", "\\\\").replace('"', '\\"')


def dot(graph: dict[str, list[dict[str, Any]]]) -> str:
    """the graph for Graphviz: `guildfs graph "" --dot | dot -Tpng -o guild.png`"""
    from guildfs.tui.model import measured  # noqa: PLC0415 (as _graph)

    shapes = {"root": "doubleoctagon", "peer": "box", "user": "ellipse", "file": "note", "segment": "box3d"}
    styles = {"delegates": "solid", "relayed_by": "dashed", "holds": "dotted", "has": "bold"}
    lines = ["digraph guild {", "  rankdir=TB;"]
    for v in graph["vertices"]:
        name = v.get("name") or v["id"].removeprefix("file:")[:40]
        down = v["kind"] == "peer" and not v.get("reachable")
        extra = ", color=red" if down else ""
        label = "\\n".join([quoted(name), *measured(v)])  # a line break in a Graphviz label
        lines.append(f'  "{quoted(v["id"])}" [label="{label}", shape={shapes[v["kind"]]}{extra}];')
    for e in graph["edges"]:
        held = f', label="{e["held_bytes"]} B"' if "held_bytes" in e else ""
        ends = f'"{quoted(e["from"])}" -> "{quoted(e["to"])}"'
        lines.append(f"  {ends} [style={styles[e['kind']]}{held}];")
    return "\n".join([*lines, "}"])


def _stop(b: Backend, args: argparse.Namespace) -> Any:
    b.request("stop")
    b.close()
    # the port, not its file: a backend in a read-only folder stops but cannot remove the file
    deadline = time.monotonic() + STOP_TIMEOUT_S
    while listening(Path(args.state)):
        if time.monotonic() > deadline:
            raise RuntimeError(f"the backend of {args.state} did not stop in time")
        time.sleep(POLL_S)
    return {"stopped": args.state}


COMMANDS: dict[str, Callable[[Backend, argparse.Namespace], Any]] = {
    "put": _put,
    "get": _get,
    "ls": _ls,
    "rm": _rm,
    "restore": _restore,
    "mv": _mv,
    "history": _history,
    "snapshot": _snapshot,
    "sync": _sync,
    "cache": _cache,
    "revoke": _revoke,
    "status": _status,
    "graph": _graph,
    "events": _events,
    "stop": _stop,
}


# the backend's process


def _state(args: argparse.Namespace) -> Path:
    """--state, else [machine] state in guildfs.ini, taken from that file's directory"""
    setup = Path(args.setup)
    if args.state:
        return Path(args.state).absolute()
    ini = configparser.ConfigParser(interpolation=None, strict=False)
    try:
        ini.read(setup, encoding="utf-8-sig")
    except configparser.Error as e:
        raise OSError(f"cannot read {setup}: {e}") from e
    return (setup.parent / ini.get("machine", "state", fallback=".guildfs")).absolute()


def _guildfsd() -> str:
    found = os.environ.get("GUILDFSD") or shutil.which("guildfsd")
    name, preset = ("guildfsd.exe", "mingw") if sys.platform == "win32" else ("guildfsd", "gcc")
    built = Path(__file__).resolve().parents[2] / "build" / preset / "deploy" / "native" / name
    if found or built.is_file():
        return found or str(built)
    raise OSError(f"guildfsd not found: set GUILDFSD, put it on the PATH, or build {preset}")


def _backend_command(args: argparse.Namespace) -> list[str]:
    """guildfsd serve with this command line's setup, as absolute paths"""
    cmd = [_guildfsd(), "--setup", str(Path(args.setup).absolute()), "--state", args.state]
    for option in BACKEND_OPTIONS:
        value = getattr(args, option)
        path = value if option == "user" else str(Path(value).absolute())
        cmd += [f"--{'as' if option == 'user' else option}", path] if value else []
    return [*cmd, "serve", *([args.peer] if args.peer else [])]


def _said_why(log: Path, start: int) -> str | None:
    """the error the backend printed since byte `start` of its log, whatever it said after"""
    with log.open("rb") as f:
        f.seek(start)
        lines = f.read().decode(errors="replace").splitlines()
    for line in reversed(lines):
        with contextlib.suppress(ValueError):
            said = json.loads(line) if line.startswith("{") else {}
            if "error" in said:
                return str(said["error"])
    return None


def _started(state: Path, child: subprocess.Popen[bytes], logged: int) -> dict[str, Any]:
    """waits until the backend answers, or says why it stopped"""
    deadline = time.monotonic() + START_TIMEOUT_S
    while time.monotonic() < deadline:
        if child.poll() is not None:
            why = _said_why(state / "backend.log", logged)
            raise RuntimeError(why or f"guildfsd exited with status {child.returncode}")
        try:
            with Backend(state) as b:
                return {"started": str(state), "pid": child.pid, "peer": b.about.get("peer", "")}
        except BackendError:
            time.sleep(POLL_S)
    child.kill()
    raise RuntimeError(f"the backend of {state} did not answer within {START_TIMEOUT_S:.0f} s")


def clear_stale_port(state: Path) -> None:
    """fails if a backend answers; a port file a killed backend left is removed when nothing listens
    there or what listens closes the connection (another program took the port), since a refused
    connect takes about 2 s on Windows and would slow each poll of a start; a backend that refused
    the hello or answered slowly keeps it, or it would run with no port file"""
    try:
        with Backend(state) as b:
            peer = b.about.get("peer")
            who = f"peer {peer!r}" if peer else "a client, no peer"
            raise RuntimeError(f"a backend already runs for {state} ({who})")
    except BackendError as e:
        cause = e.__cause__
        if isinstance(cause, OSError) and not isinstance(cause, TimeoutError):
            (state / "backend.port").unlink(missing_ok=True)


def _start(args: argparse.Namespace) -> Any:
    """guildfsd serve, detached from this terminal, its output in <state>/backend.log"""
    state = Path(args.state)
    clear_stale_port(state)
    state.mkdir(parents=True, exist_ok=True)
    detach: dict[str, Any] = {"start_new_session": True}
    if sys.platform == "win32":
        detach = {"creationflags": subprocess.DETACHED_PROCESS | subprocess.CREATE_NEW_PROCESS_GROUP}
    with (state / "backend.log").open("ab") as log:
        logged = log.tell()
        child = subprocess.Popen(
            _backend_command(args), stdin=subprocess.DEVNULL, stdout=log, stderr=log, **detach
        )
    return _started(state, child, logged)


def _serve(args: argparse.Namespace) -> NoReturn:
    """guildfsd serve in this process's place, so signals reach it"""
    cmd = _backend_command(args)
    if sys.platform == "win32":
        child = subprocess.Popen(cmd)
        while True:
            # ctrl-c reached the backend too, which stops by itself
            with contextlib.suppress(KeyboardInterrupt):
                sys.exit(child.wait())
    os.execv(cmd[0], cmd)


def _keys(args: argparse.Namespace) -> Any:
    """init and invite, which need no guild: guildfsd makes the keys it will name"""
    cmd = [_guildfsd(), "init", str(args.file)]
    if args.command == "invite":
        cmd = [_guildfsd(), "invite", str(args.file), "--by", str(args.by), "--role", args.role]
    if args.command == "seal":
        cmd = [_guildfsd(), "seal", str(args.file), "--by", str(args.by)]
    done = subprocess.run(cmd, capture_output=True, text=True, check=False)
    answer: dict[str, Any] = json.loads(done.stdout or "{}")
    if done.returncode != 0:
        raise RuntimeError(answer.get("error", done.stderr.strip()))
    if args.command == "seal":
        # the founder's seal goes at the end of the guild file it was made over
        with args.file.open("a", encoding="utf-8") as guild:
            guild.write("\n" + answer["seal"])
    return answer


def _tui(args: argparse.Namespace) -> int:
    if not (sys.stdin.isatty() and sys.stdout.isatty()):
        print("guildfs: the TUI needs a terminal", file=sys.stderr)
        return USAGE_ERROR
    try:
        from guildfs.tui.app import run  # noqa: PLC0415 (Textual is loaded for the TUI alone)
    except ImportError:
        print("guildfs: the TUI needs Textual: pip install textual==8.2.8", file=sys.stderr)
        return 1
    return run(_state(args), Path(args.setup).absolute())


def _run(args: argparse.Namespace) -> Any:
    if args.command in ("init", "invite", "seal"):
        return _keys(args)
    args.state = str(_state(args))
    if args.command == "serve":
        _serve(args)
    if args.command == "start":
        return _start(args)
    with Backend(Path(args.state)) as b:
        return COMMANDS[args.command](b, args)


def _show(args: argparse.Namespace, value: Any) -> None:
    try:
        from guildfs.show import show  # noqa: PLC0415 (Rich is loaded only to show)
    except ImportError as e:
        raise OSError("the tables need Rich (pip install rich==14.2.0), --json nothing") from e
    show(args.command, value, args)


def main(argv: list[str] | None = None) -> int:
    given = sys.argv[1:] if argv is None else argv
    parser = _parser("--json" in given)
    args = parser.parse_args(given)
    if args.command not in ("start", "serve") and any(getattr(args, o) for o in BACKEND_OPTIONS):
        parser.error(
            "--guild, --as, --identity and --data go with start or serve: a backend acts "
            "for one member; stop it and start it again to change them"
        )
    if getattr(args, "dot", False) and args.json:
        parser.error("--dot and --json are two outputs: give one")
    try:
        if args.command == "tui":
            return _tui(args)
        value = _run(args)
        if args.command == "graph" and args.dot:
            print(dot(value))
        elif value is None:
            pass  # printed as it came
        elif args.json:
            print(json.dumps(value))
        else:
            _show(args, value)
    except KeyboardInterrupt:
        return _failed(args, INTERRUPT.get(args.command, "interrupted"), INTERRUPTED)
    except KeyError as e:
        return _failed(args, f"an answer lacks the field {e}", 1)
    except (RuntimeError, OSError, ValueError) as e:  # JSONDecodeError is a ValueError
        return _failed(args, str(e), 1)
    return 0


def _failed(args: argparse.Namespace, error: str, status: int) -> int:
    """the one line an error ends with, or its JSON under --json; returns the exit status"""
    if args.json:
        print(json.dumps({"error": error}))
    else:
        print(f"guildfs: {error}", file=sys.stderr)
    return status


if __name__ == "__main__":
    sys.exit(main())
