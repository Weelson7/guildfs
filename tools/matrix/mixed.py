"""P2: Linux and Windows peers in one guild. Run from Windows, with a Linux guildfsd built in WSL.

Peers l1, l2 and l3 run on Linux in WSL, w1 and w2 natively on Windows, all on 127.0.0.1 and in
one keyed guild; l1, l2 and w1 are its keepers. WSL 2 forwards a Windows connect to 127.0.0.1
into WSL but not the other way, so w1 and w2 are reached through l1 as their relay, as in
deploy/mixed/run.sh, with no change to the machine's network. Each member acts through a backend
on each side. The tests check D1, F1, V1 and T2 across the two systems: what one side writes, the
other reads; a lost holder on either side loses no file. The outcome of each, and P2 (the worst
of them), goes to build/matrix/mixed.json.

Scratch data lives in %TEMP% on Windows (the guild files, identities and local files, which the
Linux side reads through /mnt) and in /dev/shm on Linux (data and state); both are removed at the
end, and every process started is stopped, or killed. Run it alone: a Windows process that
listens on a Linux peer's port takes the connects WSL would have been forwarded.

Usage: python -m tools.matrix.mixed [--linux WSL_PATH_OF_GUILDFSD]
"""

from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
import time
import unittest
from collections.abc import Callable
from functools import partial
from pathlib import Path
from typing import Any

from tests import os_support
from tests.sim.harness import MiB, _free_ports, payload
from tools.matrix.record import Recording, merged

ROOT = Path(__file__).resolve().parents[2]
OUT = ROOT / "build" / "matrix" / "mixed.json"
TIMEOUT_S = 120
# name: (side, keeper, relayed through l1)
PEERS = {
    "l1": ("linux", True, False),
    "l2": ("linux", True, False),
    "l3": ("linux", False, False),
    "w1": ("windows", True, True),
    "w2": ("windows", False, True),
}
SETUP = "[redundancy]\narchive_replicas = 3\nerasure_data = 2\nerasure_parity = 1\n"
SETUP += "[repair]\nscan_seconds = 1\narchive_delay_seconds = 600\n"


def wsl_path(path: Path) -> str:
    """the path of a Windows file as WSL mounts it"""
    drive, rest = str(path.resolve()).split(":", 1)
    return f"/mnt/{drive.lower()}{rest.replace(chr(92), '/')}"


def wsl(command: str, timeout: float = TIMEOUT_S) -> subprocess.CompletedProcess[str]:
    """a bash command in WSL; its output without what wsl.exe itself prints"""
    done = subprocess.run(
        ["wsl", "-e", "bash", "-c", command],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
        check=False,
    )
    keep = [ln for ln in done.stdout.replace("\0", "").splitlines() if not ln.startswith("wsl:")]
    return subprocess.CompletedProcess(done.args, done.returncode, "\n".join(keep), done.stderr)


class Mixed:
    """the running guild: its peers on both sides and a backend per member and side"""

    def __init__(self, linux_guildfsd: str) -> None:
        self.bin = linux_guildfsd
        self.win = os_support.scratch("gfs-mixed-")
        self.lin = f"/dev/shm/gfs-mixed-{os.getpid()}"
        self.env = {**os.environ, "PYTHONPATH": str(os_support.PYTHONPATH)}
        self.env["GUILDFSD"] = str(os_support.GUILDFSD)
        self.processes: list[subprocess.Popen[bytes]] = []
        self.peers: dict[str, subprocess.Popen[bytes]] = {}
        self.clients: set[tuple[str, str]] = set()
        self.client_pids: list[int] = []  # the Windows backends
        self.keys: dict[str, str] = {}
        self.files = 0

    # keys and guild files, made on Windows; the Linux side reads them through /mnt

    def keygen(self, *args: str) -> str:
        cmd = [sys.executable, "-m", "guildfs", *args, "--json"]
        done = subprocess.run(cmd, env=self.env, capture_output=True, text=True, check=False)
        if done.returncode != 0:
            raise RuntimeError(f"guildfs {' '.join(args)}: {done.stdout}{done.stderr}")
        answer: dict[str, str] = json.loads(done.stdout)
        return answer.get("root") or answer["key"]

    def identity(self, name: str) -> Path:
        return self.win / f"{name}.id"

    def write_guild(self) -> None:
        self.keys["root"] = self.keygen("init", str(self.identity("root")))
        roles = {n: "keeper" if keeper else "peer" for n, (_, keeper, _) in PEERS.items()}
        for name, role in {**roles, "dave": "user"}.items():
            by = ("--by", str(self.identity("root")), "--role", role)
            self.keys[name] = self.keygen("invite", str(self.identity(name)), *by)
        lines = ["[guild]", f'root = "{self.keys["root"]}"']
        for i, ((name, (_, keeper, relayed)), port) in enumerate(
            zip(PEERS.items(), _free_ports(len(PEERS)), strict=True)
        ):
            lines += ["[[peer]]", f'name = "{name}"', 'host = "127.0.0.1"', f"port = {port}"]
            lines += [f"owner = {i}", f"capacity = {256 * MiB}", f'key = "{self.keys[name]}"']
            lines += [f"keeper = {'true' if keeper else 'false'}"]
            lines += ['relay = "l1"'] if relayed else []
            lines += ["relays = true"] if name == "l1" else []
        lines += ["[[user]]", 'name = "dave"', "approver = false", f'key = "{self.keys["dave"]}"']
        (self.win / "guild.toml").write_text("\n".join(lines) + "\n")
        (self.win / "guildfs.ini").write_text(SETUP)

    # processes

    def start_peer(self, name: str) -> None:
        if PEERS[name][0] == "windows":
            cmd = [sys.executable, "-m", "guildfs", *self.options("windows", name, start=True)]
            cmd += ["--data", str(self.win / name), "serve", name]
            peer = subprocess.Popen(
                cmd, env=self.env, cwd=self.win, stdout=subprocess.DEVNULL, **os_support.new_group()
            )
        else:
            options = " ".join(self.options("linux", name, start=True))
            serve = f"exec {self.bin} {options} --data {self.lin}/{name} serve {name}"
            line = f"mkdir -p {self.lin} && cd {wsl_path(self.win)} && {serve}"
            line += f" > {self.lin}/{name}.log 2>&1"
            peer = subprocess.Popen(
                ["wsl", "-e", "bash", "-c", line],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,  # wsl.exe's own notices; the peer logs to a file
            )
        self.peers[name] = peer
        self.processes.append(peer)

    def options(self, side: str, member: str, device: str = "", start: bool = False) -> list[str]:
        """--setup and --state of a peer, or of a member's backend on a side; --identity too
        for start and serve, which alone take it"""
        state = f"state-{device}-{member}" if device else f"peer-{member}"
        if side == "windows":
            where, setup = str(self.win / state), str(self.win / "guildfs.ini")
            ident = str(self.identity(member))
        else:
            where, setup = f"{self.lin}/{state}", f"{wsl_path(self.win)}/guildfs.ini"
            ident = wsl_path(self.identity(member))
        return ["--setup", setup, "--state", where] + (["--identity", ident] if start else [])

    def stop_peer(self, name: str) -> None:
        peer = self.peers.pop(name)
        self.guildfs(PEERS[name][0], *self.options(PEERS[name][0], name), "stop")
        try:
            peer.wait(timeout=os_support.STOP_TIMEOUT_S)
        except subprocess.TimeoutExpired:
            if PEERS[name][0] == "linux":
                wsl(f"pkill -f -- '[-]-state {self.lin}/peer-{name} '")  # [-]: not this bash
            os_support.kill_tree(peer.pid)

    def stop_all(self) -> None:
        """stops every backend and peer, kills what would not stop, and removes the data"""
        for side, member in list(self.clients):
            self.guildfs(side, *self.options(side, member, side), "stop")
        for pid in self.client_pids:
            os_support.kill_tree(pid)  # gone already, unless it would not stop
        for name in list(self.peers):
            self.stop_peer(name)
        wsl(f"pkill -f -- '[/]{self.lin[1:]}/'; rm -rf {self.lin}")
        for p in self.processes:
            os_support.kill_tree(p.pid)
        shutil.rmtree(self.win, ignore_errors=True)

    # the guildfs command, on either side

    def guildfs(self, side: str, *args: str) -> subprocess.CompletedProcess[str]:
        if side == "windows":
            return subprocess.run(
                [sys.executable, "-m", "guildfs", *args, "--json"],
                env=self.env,
                cwd=self.win,
                capture_output=True,
                text=True,
                timeout=TIMEOUT_S,
                check=False,
            )
        env = f"PYTHONPATH={wsl_path(ROOT / 'cli')} GUILDFSD={self.bin}"
        quoted = " ".join(f"'{a}'" for a in args)
        return wsl(f"cd {wsl_path(self.win)} && {env} python3 -m guildfs {quoted} --json")

    def run(self, side: str, *args: str, member: str = "root") -> subprocess.CompletedProcess[str]:
        """guildfs ARGS through `member`'s backend on `side`, started at its first command"""
        if (side, member) not in self.clients:
            self.clients.add((side, member))
            started = self.guildfs(side, *self.options(side, member, side, start=True), "start")
            if side == "windows" and started.returncode == 0:
                self.client_pids.append(int(json.loads(started.stdout)["pid"]))
        return self.guildfs(side, *self.options(side, member, side), *args)

    def cli(self, side: str, *args: str, member: str = "root") -> Any:
        done = self.run(side, *args, member=member)
        if done.returncode != 0:
            raise AssertionError(f"{side}: guildfs {' '.join(args)}: {done.stdout}{done.stderr}")
        return json.loads(done.stdout) if done.stdout.strip() else None

    def local(self, side: str, data: bytes | None = None) -> str:
        """a new local file in the Windows scratch, as `side` names it; written if data given"""
        self.files += 1
        path = self.win / "local" / f"f{self.files}"
        path.parent.mkdir(exist_ok=True)
        if data is not None:
            path.write_bytes(data)
        return str(path) if side == "windows" else wsl_path(path)

    def put(self, side: str, data: bytes, path: str, member: str = "root") -> None:
        self.cli(side, "put", self.local(side, data), path, "--class", "archive", member=member)

    def get(self, side: str, path: str, *extra: str, member: str = "root") -> bytes:
        out = self.local(side)
        self.cli(side, "get", path, out, *extra, member=member)
        return (self.win / "local" / f"f{self.files}").read_bytes()

    def holders(self, path: str) -> set[str]:
        graph = self.cli("windows", "graph", path)
        names = {v["id"]: v.get("name", "") for v in graph["vertices"] if v["kind"] == "peer"}
        mine = f"file:{path}"
        held = [e["to"] for e in graph["edges"] if e["kind"] == "holds" and e["from"] == mine]
        return {names[e] for e in held}

    def wait_until(self, condition: Callable[[], bool], what: str, timeout_s: float = 90) -> None:
        start = time.monotonic()
        while time.monotonic() - start < timeout_s:
            if condition():
                return
            time.sleep(0.5)
        raise AssertionError(f"timed out after {timeout_s} s waiting for {what}")

    def refused(self, side: str, member: str) -> bool:
        return self.run(side, "ls", member=member).returncode != 0

    def all_reachable(self, side: str) -> bool:
        status = self.run(side, "status")
        peers = json.loads(status.stdout) if status.stdout.strip().startswith("[") else []
        return len(peers) == len(PEERS) and all(p["reachable"] for p in peers)


class MixedGuild(unittest.TestCase):
    """D1, F1, V1 and T2 on one mixed guild"""

    g: Mixed
    linux_guildfsd = ""

    @classmethod
    def setUpClass(cls) -> None:
        cls.g = Mixed(cls.linux_guildfsd)
        cls.addClassCleanup(cls.g.stop_all)
        cls.g.write_guild()
        for name in PEERS:
            cls.g.start_peer(name)
        for side in ("linux", "windows"):
            cls.g.wait_until(partial(cls.g.all_reachable, side), f"every peer seen from {side}")

    def test_d1_bytes_written_on_one_side_are_read_whole_and_by_range_on_the_other(self) -> None:
        g = self.g
        for writer, reader in (("windows", "linux"), ("linux", "windows")):
            for size in (1, MiB, 3 * MiB + 17):
                data = payload(size, seed=size)
                g.put(writer, data, f"d1/{writer}/{size}")
                self.assertEqual(g.get(reader, f"d1/{writer}/{size}"), data)
            whole = payload(3 * MiB + 17, seed=3 * MiB + 17)
            for offset, length in ((0, 1), (MiB - 5, 10), (2 * MiB, MiB + 17)):
                extra = ("--offset", str(offset), "--length", str(length))
                got = g.get(reader, f"d1/{writer}/{3 * MiB + 17}", *extra)
                self.assertEqual(got, whole[offset : offset + length])

    def test_f1_a_file_survives_a_lost_holder_on_either_side(self) -> None:
        g = self.g
        data = payload(2 * MiB, seed=1)
        g.put("windows", data, "f1/doc")
        holders = g.holders("f1/doc")
        sides = {PEERS[h][0] for h in holders}
        self.assertEqual(sides, {"linux", "windows"}, f"held by {holders} only")
        for side in ("windows", "linux"):
            lost = sorted(h for h in holders if PEERS[h][0] == side and h != "l1")
            if not lost:  # l1 is the relay of the Windows peers, never stopped
                print(f"f1: no {side} holder but l1 to stop", file=sys.stderr)
                continue
            print(f"f1: {lost[0]} stopped, of holders {sorted(holders)}", file=sys.stderr)
            g.stop_peer(lost[0])
            for reader in ("linux", "windows"):
                self.assertEqual(g.get(reader, "f1/doc"), data, f"{lost[0]} lost, read on {reader}")
            g.start_peer(lost[0])
            g.wait_until(lambda: g.all_reachable("windows"), f"{lost[0]} to answer again")

    def test_v1_versions_from_both_sides_are_listed_and_restored(self) -> None:
        g = self.g
        versions = [payload(1000 + i, seed=i) for i in range(3)]
        for side, v in zip(("windows", "linux", "windows"), versions, strict=True):
            g.put(side, v, "v1/notes")
        for side in ("linux", "windows"):
            self.assertEqual(len(g.cli(side, "history", "v1/notes")), 3, side)
        self.assertTrue(g.cli("linux", "rm", "v1/notes")["deleted"])
        self.assertEqual(g.cli("windows", "ls", "v1/"), [])
        g.cli("windows", "restore", "v1/notes")
        self.assertEqual(g.get("linux", "v1/notes"), versions[-1])

    def test_t2_a_member_revoked_on_one_side_is_refused_on_both(self) -> None:
        g = self.g
        g.put("windows", b"from dave", "t2/plan", member="dave")
        g.cli("linux", "ls", member="dave")
        self.assertEqual(g.cli("linux", "revoke", "dave")["revoked"], "dave")
        for side in ("windows", "linux"):
            g.wait_until(partial(g.refused, side, "dave"), f"dave to be refused on {side}")
            again = g.run(side, "put", g.local(side, b"again"), "t2/plan", member="dave")
            self.assertIn("revoked", again.stdout, side)
            self.assertEqual(g.get(side, "t2/plan"), b"from dave")


def main() -> None:
    parser = argparse.ArgumentParser(prog="tools.matrix.mixed")
    default = f"{wsl_path(ROOT)}/build/gcc/deploy/native/guildfsd"
    parser.add_argument("--linux", default=default, help="the Linux guildfsd, as a WSL path")
    args = parser.parse_args()
    if sys.platform != "win32":
        print("skip: the mixed guild runs from Windows, with WSL")
        return
    if not os_support.GUILDFSD.is_file() or wsl(f"test -x {args.linux}").returncode != 0:
        sys.exit(f"build both: {os_support.GUILDFSD} and, in WSL, {args.linux}")
    MixedGuild.linux_guildfsd = args.linux
    suite = unittest.TestLoader().loadTestsFromTestCase(MixedGuild)
    runner = unittest.TextTestRunner(stream=sys.stderr, verbosity=2, resultclass=Recording)
    result = runner.run(suite)
    assert isinstance(result, Recording)
    outcomes = dict(result.outcomes)
    for p in ("D1", "F1", "V1", "T2"):
        outcomes.setdefault(p, "fail: not run")
        outcomes["P2"] = merged(outcomes.get("P2", ""), outcomes[p])
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(json.dumps(outcomes, indent=1, sort_keys=True) + "\n", "utf-8")
    print(json.dumps(outcomes, indent=1, sort_keys=True))
    sys.exit(0 if result.wasSuccessful() else 1)


if __name__ == "__main__":
    main()
