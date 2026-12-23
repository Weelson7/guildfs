"""the sim suite's harness: a guild of `guildfs serve` processes on loopback, driven through the
guildfs command exactly as a user would type it, with --json so each answer can be checked. Each
device a scenario uses (a state directory, and the member it acts as) gets a backend of its own,
started with `guildfs start` at its first command and stopped with `guildfs stop` at the end.

Scratch data lives on the RAM-backed /dev/shm (or $GFS_SCRATCH, or %TEMP% on Windows), each guild
in a directory named after this process, which a later run removes if this one was killed. Every
peer and backend runs in a process group of its own, stopped when its test ends and, failing that,
killed when this process exits (tests/os_support.py, for Linux and Windows).
Sizes are small: the largest scenario stores a little over one segment, three times.
"""

from __future__ import annotations

import atexit
import contextlib
import itertools
import json
import os
import random
import shutil
import signal
import socket
import subprocess
import sys
import time
import unittest
from collections.abc import Callable, Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from tests import os_support
from tests.os_support import GUILDFSD, PYTHONPATH

COMMAND_TIMEOUT_S = 120
POLL_S = 0.25
MiB = 1 << 20
SEGMENT = 64 * MiB  # SEGMENT_SIZE in core/common/config.hpp
# the erasure code of a scenario's guild: the default, 4 and 2, needs six keepers
SMALL_GUILD = {"erasure_data": 2, "erasure_parity": 1}
# what a charter fixes for the whole guild, by the section of guildfs.ini that says it elsewhere
CHARTER_RULES = {
    "redundancy": (
        "swarm_replicas",
        "archive_replicas",
        "critical_replicas",
        "erasure_data",
        "erasure_parity",
    ),
    "deletion": ("critical_approvals",),
    "repair": ("archive_delay_seconds", "critical_delay_seconds"),
    "modules": ("cipher", "redundancy", "codec", "chunking", "placement", "identity", "control"),
}


def built() -> bool:
    """whether the gcc preset's guildfsd (mingw on Windows) exists; every scenario needs it"""
    return GUILDFSD.is_file()


def payload(size: int, seed: int) -> bytes:
    """reproducible bytes, so a failure can be replayed; in parts, as one call makes 256 MiB at most"""
    source = random.Random(seed)
    return b"".join(source.randbytes(min(SEGMENT, size - at)) for at in range(0, size, SEGMENT))


SCRATCH_PREFIX = "guildfs-cli-"
_running: set[int] = set()  # peers and backends not yet stopped, each a group of its own


def _free_ports(count: int) -> list[int]:
    """distinct ports, all held at once so none is handed out twice"""
    with contextlib.ExitStack() as held:
        sockets = [held.enter_context(socket.socket()) for _ in range(count)]
        for s in sockets:
            s.bind(("127.0.0.1", 0))
        return [int(s.getsockname()[1]) for s in sockets]


def _sweep() -> None:
    """removes what runs that were killed left behind: their directories name their process"""
    for d in Path(os_support.scratch_root()).glob(f"{SCRATCH_PREFIX}*-*"):
        pid = d.name[len(SCRATCH_PREFIX) :].split("-", 1)[0]
        if pid.isdigit() and int(pid) != os.getpid() and not os_support.alive(int(pid)):
            shutil.rmtree(d, ignore_errors=True)


@atexit.register
def _kill_running() -> None:
    for group in list(_running):
        os_support.kill_tree(group)


@dataclass
class Peer:
    name: str
    keeper: bool = True
    region: int = 0
    capacity: int = 256 * MiB
    port: int = 0
    owner: int | None = None  # its index in the guild when not given


@dataclass
class Shape:
    """what the guild.toml and the guildfs.ini of a scenario say"""

    peers: list[Peer]
    users: list[tuple[str, str]] = field(default_factory=list)  # (name, role)
    keyed: bool = False
    # more than none: a keyed guild with a charter, the root and founder2.. its founders, sealed by
    # a majority of them; the rules of `setup` a charter fixes then go into it
    founders: int = 0
    setup: Mapping[str, Mapping[str, object]] = field(default_factory=dict)  # guildfs.ini

    def __post_init__(self) -> None:
        """a scenario's guild has three to five keepers, so unless it says otherwise a segment is
        two data units and one parity unit: one on each of three keepers, any two rebuild it"""
        redundancy = {**SMALL_GUILD, **self.setup.get("redundancy", {})}
        self.setup = {**self.setup, "redundancy": redundancy}


class Guild:
    """a running guild of one scenario, stopped and removed when the test ends"""

    def __init__(self, test: unittest.TestCase, shape: Shape) -> None:
        self.test = test
        self.shape = shape
        _sweep()
        self.dir = os_support.scratch(SCRATCH_PREFIX)
        test.addCleanup(shutil.rmtree, self.dir, True)
        self.env = {**os.environ, "PYTHONPATH": str(PYTHONPATH), "GUILDFSD": str(GUILDFSD)}
        self.processes: dict[str, subprocess.Popen[bytes]] = {}
        self.backends: dict[Path, int] = {}  # client backends by state directory: their pid
        self._files = itertools.count()
        self.keys: dict[str, str] = {}
        if shape.keyed:
            self._make_keys()
        for p, port in zip(shape.peers, _free_ports(len(shape.peers)), strict=True):
            p.port = port
        (self.dir / "guild.toml").write_text(self.guild_toml())
        (self.dir / "guildfs.ini").write_text(self._ini())
        for name in self.founders()[: self.quorum()]:
            self.seal(name)
        test.addCleanup(self.stop_all)
        for p in shape.peers:
            self.start(p.name)
        self.wait_until(self.all_reachable, "every peer to answer")

    # keys, guild.toml and guildfs.ini

    def _make_keys(self) -> None:
        self.keys["root"] = self._run_raw("init", str(self.identity("root")))["root"]
        for name in self.founders()[1:]:
            self.keys[name] = self.invite(name, "founder")
        for p in self.shape.peers:
            role = "keeper" if p.keeper else "peer"
            self.keys[p.name] = self.invite(p.name, role)
        for name, role in self.shape.users:
            self.keys[name] = self.invite(name, role)

    def invite(self, name: str, role: str) -> str:
        args = ("invite", str(self.identity(name)), "--by", str(self.identity("root")))
        return str(self._run_raw(*args, "--role", role)["key"])

    def _ini(self) -> str:
        """every member's guildfs.ini: the defaults (local_disk, tcp_direct, quorum_store,
        rendezvous, erasure) and what the scenario sets"""
        lines = []
        for section, keys in self.shape.setup.items():
            lines += [f"[{section}]"] + [f"{k} = {v}" for k, v in keys.items()]
        return "\n".join(lines) + "\n"

    def founders(self) -> list[str]:
        """the founders of a chartered guild, the root first; none in a guild without a charter"""
        return (
            ["root"] + [f"founder{i}" for i in range(2, self.shape.founders + 1)]
            if self.shape.founders
            else []
        )

    def quorum(self) -> int:
        """how many founders seal a charter: a majority"""
        return self.shape.founders // 2 + 1 if self.shape.founders else 0

    def seal(self, founder: str, guild: Path | None = None) -> None:
        """appends `founder`'s seal to the guild file"""
        self._run_raw("seal", str(guild or self.dir / "guild.toml"), "--by", str(self.identity(founder)))

    def charter(self, version: int = 1, **rules: object) -> list[str]:
        """the [charter] and [[founder]] tables: the scenario's rules, then `rules` over them"""
        said: dict[str, object] = {}
        for section, keys in CHARTER_RULES.items():
            said.update({k: v for k, v in self.shape.setup.get(section, {}).items() if k in keys})
        said.update(rules)
        lines = ["[charter]", f"version = {version}", f"quorum = {self.quorum()}"]
        lines += [f'{k} = "{v}"' if isinstance(v, str) else f"{k} = {v}" for k, v in said.items()]
        for name in self.founders():
            lines += ["[[founder]]", f'key = "{self.keys[name]}"']
        return lines

    def guild_toml(self, version: int = 1, **rules: object) -> str:
        """the guild file, unsealed; in a chartered guild with charter `version` and `rules`"""
        lines = ["[guild]"] + ([f'root = "{self.keys["root"]}"'] if self.shape.keyed else [])
        lines += self.charter(version, **rules) if self.shape.founders else []
        for i, p in enumerate(self.shape.peers):
            lines += ["[[peer]]", f'name = "{p.name}"', 'host = "127.0.0.1"', f"port = {p.port}"]
            owner = i if p.owner is None else p.owner
            lines += [f"region = {p.region}", f"owner = {owner}", f"capacity = {p.capacity}"]
            lines += [f"keeper = {'true' if p.keeper else 'false'}"]
            lines += [f'key = "{self.keys[p.name]}"'] if self.shape.keyed else []
        for name, role in self.shape.users:
            lines += ["[[user]]", f'name = "{name}"']
            lines += [f"approver = {'true' if role == 'approver' else 'false'}"]
            lines += [f'key = "{self.keys[name]}"'] if self.shape.keyed else []
        return "\n".join(lines) + "\n"

    def identity(self, name: str) -> Path:
        return self.dir / f"{name}.id"

    # peers

    def start(self, name: str) -> None:
        cmd = [sys.executable, "-m", "guildfs", "--setup", str(self.dir / "guildfs.ini")]
        cmd += ["--data", str(self.dir / name), "--state", str(self.dir / f"peer-{name}")]
        cmd += ["--identity", str(self.identity(name))] if self.shape.keyed else []
        with (self.dir / f"{name}.err").open("ab") as said:
            peer = subprocess.Popen(
                [*cmd, "serve", name],
                env=self.env,
                cwd=self.dir,
                stdout=subprocess.DEVNULL,
                stderr=said,
                **os_support.new_group(),
            )
        self.processes[name] = peer
        _running.add(peer.pid)

    def said(self, name: str) -> str:
        """what peer `name` wrote on stderr so far, over every time it ran"""
        log = self.dir / f"{name}.err"
        return log.read_text(errors="replace") if log.is_file() else ""

    def stop(self, name: str) -> None:
        peer = self.processes.pop(name)
        os_support.stop(peer, self.dir / f"peer-{name}", self.env)
        _running.discard(peer.pid)

    def restart(self, name: str) -> None:
        """starts `name` again and waits until every peer answers"""
        self.start(name)
        self.wait_until(self.all_reachable, f"{name} to answer again")

    def stop_all(self) -> None:
        if os.environ.get("GFS_SIM_SAID"):  # what the peers said, for a scenario being debugged
            for p in self.shape.peers:
                sys.stderr.write(self.said(p.name))
        for state, pid in list(self.backends.items()):
            self._guildfs(["--state", str(state), "stop"])
            os_support.kill_tree(pid)  # gone already, unless it would not stop
            _running.discard(pid)
        self.backends.clear()
        for name in list(self.processes):
            self.stop(name)

    def all_reachable(self) -> bool:
        status = self.answer("status")
        return isinstance(status, list) and all(p["reachable"] for p in status)

    # the guildfs command

    def _guildfs(self, args: list[str]) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, "-m", "guildfs", *args, "--json"],
            env=self.env,
            cwd=self.dir,
            capture_output=True,
            text=True,
            timeout=COMMAND_TIMEOUT_S,
            check=False,
        )

    def _run_raw(self, *args: str) -> Any:
        """a command that needs no guildfs.ini nor guild.toml (init, invite)"""
        done = self._guildfs(list(args))
        self.test.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        return json.loads(done.stdout)

    def _backend(self, member: str, state: str) -> subprocess.CompletedProcess[str] | None:
        """starts the backend of device `state` acting as `member`, unless it runs; what failed
        if it could not start"""
        directory = self.dir / f"state-{state}-{member or 'guild'}"
        if directory in self.backends:
            return None
        cmd = ["--setup", str(self.dir / "guildfs.ini"), "--state", str(directory)]
        if member and self.shape.keyed:
            cmd += ["--identity", str(self.identity(member))]
        elif member:
            cmd += ["--as", member]
        done = self._guildfs([*cmd, "start"])
        if done.returncode != 0:
            return done
        self.backends[directory] = int(json.loads(done.stdout)["pid"])
        _running.add(self.backends[directory])
        return None

    def run(self, *args: str, member: str = "", state: str = "default") -> subprocess.CompletedProcess[str]:
        """guildfs ARGS --json through the backend of a device: a state directory of its own per
        `state` and `member` (an identity in a keyed guild, else --as). What failed to start
        the backend, if it did not."""
        member = member or ("root" if self.shape.keyed else "")  # the administrator, by default
        failed = self._backend(member, state)
        directory = self.dir / f"state-{state}-{member or 'guild'}"
        cmd = ["--setup", str(self.dir / "guildfs.ini"), "--state", str(directory)]
        return failed or self._guildfs([*cmd, *args])

    def answer(self, *args: str, member: str = "", state: str = "default") -> Any:
        """the command's JSON answer, or None if it printed nothing; failed or not"""
        done = self.run(*args, member=member, state=state)
        return json.loads(done.stdout) if done.stdout.strip() else None

    def cli(self, *args: str, member: str = "", state: str = "default") -> Any:
        """the command's JSON answer; the test fails unless it succeeded"""
        done = self.run(*args, member=member, state=state)
        self.test.assertEqual(done.returncode, 0, f"guildfs {' '.join(args)}: {done.stdout}")
        return json.loads(done.stdout) if done.stdout.strip() else None

    def error(self, *args: str, member: str = "", state: str = "default") -> str:
        """the error message of a command that must fail"""
        done = self.run(*args, member=member, state=state)
        self.test.assertEqual(done.returncode, 1, f"guildfs {' '.join(args)} should fail")
        return str(json.loads(done.stdout)["error"])

    # files

    def local(self, name: str, data: bytes | None = None) -> Path:
        """a local file of the scenario, written if `data` is given"""
        path = self.dir / "local" / name
        if data is not None:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        return path

    def put(self, data: bytes, path: str, storage_class: str = "archive", **as_who: str) -> Any:
        local = self.local(f"in-{next(self._files)}", data)
        return self.cli("put", str(local), path, "--class", storage_class, **as_who)

    def get(self, path: str, **as_who: str) -> bytes:
        out = self.local(f"out-{next(self._files)}")
        self.cli("get", path, str(out), **as_who)
        return out.read_bytes()

    def get_range(self, path: str, offset: int, length: int, **as_who: str) -> bytes:
        out = self.local(f"out-{next(self._files)}")
        self.cli("get", path, str(out), "--offset", str(offset), "--length", str(length), **as_who)
        return out.read_bytes()

    def stored_bytes(self) -> int:
        """what every peer's units take on disk together"""
        return sum(f.stat().st_size for f in self.dir.glob("**/units/**/*") if f.is_file())

    def units(self, peer: str) -> list[Path]:
        """the unit files a peer keeps in its data directory"""
        return [f for f in (self.dir / peer).glob("**/units/**/*") if f.is_file()]

    def holders(self, path: str, **as_who: str) -> set[str]:
        """the peers a file's manifest names, by name, as the guild's graph has them"""
        graph = self.cli("graph", path, **as_who)
        names = {v["id"]: v.get("name", "") for v in graph["vertices"] if v["kind"] == "peer"}
        mine = f"file:{path}"
        held = [e["to"] for e in graph["edges"] if e["kind"] == "holds" and e["from"] == mine]
        return {names.get(e) or e for e in held}

    @staticmethod
    def loads(done: subprocess.CompletedProcess[str]) -> Any:
        """the JSON a command printed, an empty answer if it printed none"""
        return json.loads(done.stdout) if done.stdout.strip() else {}

    def raw(self, *args: str) -> subprocess.CompletedProcess[str]:
        """guildfs ARGS --json from the guild's directory, with no backend and no check"""
        return self._guildfs(list(args))

    def setup_with(self, name: str, guild: Path | None = None, **sections: Mapping[str, object]) -> Path:
        """a guildfs.ini beside the guild's own: the scenario's settings with `sections` over them,
        naming another guild file if `guild` is given"""
        said: dict[str, dict[str, object]] = {s: dict(v) for s, v in self.shape.setup.items()}
        for section, keys in sections.items():
            said.setdefault(section, {}).update(keys)
        if guild is not None:
            said["machine"] = {"guild": guild}
        lines: list[str] = []
        for section, keys in said.items():
            lines += [f"[{section}]"] + [f"{k} = {v}" for k, v in keys.items()]
        setup = self.dir / f"{name}.ini"
        setup.write_text("\n".join(lines) + "\n")
        return setup

    def start_on(self, setup: Path, member: str, state: str) -> tuple[list[str], Any]:
        """starts a backend of `member` on another guildfs.ini, stopped when the test ends: the
        arguments its commands take (for raw), and what the start answered"""
        base = ["--setup", str(setup), "--state", str(self.dir / state)]
        who = ["--identity", str(self.identity(member))] if self.shape.keyed else []
        started = self.raw(*base, *who, "start")
        self.test.addCleanup(self.raw, *base, "stop")
        return base, self.loads(started)

    def add_user(self, name: str, role: str, by: str) -> str:
        """invites `name` by member `by` (not the root) and lists it in guild.toml; its key"""
        args = ("invite", str(self.identity(name)), "--by", str(self.identity(by)))
        self.keys[name] = str(self._run_raw(*args, "--role", role)["key"])
        user = ["[[user]]", f'name = "{name}"', "approver = false", f'key = "{self.keys[name]}"']
        with (self.dir / "guild.toml").open("a") as toml:
            toml.write("\n".join(user) + "\n")
        return self.keys[name]

    def health(self, prefix: str = "", **as_who: str) -> dict[str, str]:
        return {e["path"]: e["health"] for e in self.cli("ls", prefix, **as_who)}

    # faults the matrix injects

    def start_with(
        self, name: str, setup: Path | None = None, identity: Path | None = None, data: str = ""
    ) -> subprocess.Popen[bytes]:
        """starts peer `name` with another guildfs.ini, identity file or data directory than its
        own; stop() stops it as any peer"""
        cmd = [sys.executable, "-m", "guildfs", "--setup", str(setup or self.dir / "guildfs.ini")]
        cmd += ["--data", str(self.dir / (data or name)), "--state", str(self.dir / f"peer-{name}")]
        chosen = identity or (self.identity(name) if self.shape.keyed else None)
        cmd += ["--identity", str(chosen)] if chosen else []
        with (self.dir / f"{name}.err").open("ab") as said:
            peer = subprocess.Popen(
                [*cmd, "serve", name],
                env=self.env,
                cwd=self.dir,
                stdout=subprocess.DEVNULL,
                stderr=said,
                **os_support.new_group(),
            )
        self.processes[name] = peer
        _running.add(peer.pid)
        return peer

    def backend_pid(self, state: str = "default", member: str = "") -> int:
        """the pid of a device's backend, started if it does not run"""
        member = member or ("root" if self.shape.keyed else "")
        self.cli("ls", member=member, state=state)
        return self.backends[self.dir / f"state-{state}-{member or 'guild'}"]

    def freeze(self, name: str) -> None:
        """stops peer `name` with SIGSTOP (Linux only): its port stays open, it answers nothing.
        It is woken before the guild stops, even if the test fails."""
        if sys.platform != "win32":
            group = self.processes[name].pid
            self.test.addCleanup(self._thaw, group)
            os.killpg(group, signal.SIGSTOP)

    @staticmethod
    def _thaw(group: int) -> None:
        if sys.platform != "win32":
            with contextlib.suppress(ProcessLookupError, PermissionError):
                os.killpg(group, signal.SIGCONT)

    def wait_until(self, condition: Callable[[], bool], what: str, timeout_s: float = 60) -> float:
        """seconds it took for `condition` to hold; the test fails if it never does"""
        start = time.monotonic()
        while time.monotonic() - start < timeout_s:
            if condition():
                return time.monotonic() - start
            time.sleep(POLL_S)
        self.test.fail(f"timed out after {timeout_s} s waiting for {what}")
