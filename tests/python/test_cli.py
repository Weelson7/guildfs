"""Roadmap P3: several guildfs processes on one machine over loopback, driven by the CLI, a thin
client of the backend it starts
needs guildfsd from the `gcc` preset (build/gcc/deploy/native/guildfsd), or on Windows from the
`mingw` preset, skipped without it
"""

from __future__ import annotations

import argparse
import contextlib
import importlib.util
import io
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time
import unittest
from typing import Any, cast
from unittest import mock

from tests import os_support
from tests.os_support import GUILDFSD, PRESET, PYTHONPATH

sys.path.insert(0, str(PYTHONPATH))
from guildfs import __main__ as cli
from guildfs import local
from guildfs.sync import Counts, sync

RICH = importlib.util.find_spec("rich") is not None  # the tables; --json needs nothing
PEERS = 3
START_TIMEOUT_S = 20.0
POLL_S = 0.2


def _built() -> bool:
    return GUILDFSD.is_file()


def _free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


# path records in the client's state directory: no keepers to keep member records either
SETUP = """[modules]
control = local_store
discovery = static_address_book
[redundancy]
erasure_data = 2
erasure_parity = 1
"""


def _guild_toml(ports: list[int]) -> str:
    text = ""
    for i, port in enumerate(ports):
        text += f'[[peer]]\nname = "p{i + 1}"\nhost = "127.0.0.1"\nport = {port}\n'
        text += f"owner = {i}\ncapacity = 268435456\nkeeper = true\n"
    return text


class Command(unittest.TestCase):
    """runs guildfs in a scratch directory, and stops what it started"""

    def scratch(self) -> None:
        if not _built():
            self.skipTest(f"the {PRESET} preset has not been built")
        self.dir = os_support.scratch("guildfs-cli-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.env = {**os.environ, "PYTHONPATH": str(PYTHONPATH), "GUILDFSD": str(GUILDFSD)}

    def _cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        cmd = [sys.executable, "-m", "guildfs", *args]
        return subprocess.run(
            cmd, env=self.env, cwd=self.dir, capture_output=True, text=True, timeout=60, check=False
        )

    def _json(self, *args: str) -> Any:
        done = self._cli(*args, "--json")
        return json.loads(done.stdout)

    def _shown(self, text: str, *args: str) -> None:
        """a command for a person, whose Rich output holds `text`; without Rich it runs with --json
        so the test goes on, and its output is not checked"""
        done = self._cli(*args) if RICH else self._cli(*args, "--json")
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        if RICH:
            self.assertIn(text, done.stdout)

    def start(self, *args: str) -> Any:
        """guildfs start, stopped when the test ends, killed if it does not stop"""
        started = self._json(*args, "start")
        if "pid" in started:
            self.addCleanup(self._stop_backend, args, int(started["pid"]))
        return started

    def _stop_backend(self, args: tuple[str, ...], pid: int) -> None:
        self._cli(*args, "stop")
        os_support.kill_tree(pid)  # gone already, unless it would not stop


class LocalGuild(Command):
    def setUp(self) -> None:
        self.scratch()
        (self.dir / "guildfs.ini").write_text(SETUP)
        (self.dir / "guild.toml").write_text(_guild_toml([_free_port() for _ in range(PEERS)]))
        self.peers = []
        for i in range(PEERS):
            name = f"p{i + 1}"
            args = ("--data", str(self.dir / name), "--state", str(self.dir / f"{name}-state"))
            cmd = [sys.executable, "-m", "guildfs", *args, "serve", name]
            peer = subprocess.Popen(
                cmd, env=self.env, cwd=self.dir, stdout=subprocess.DEVNULL, **os_support.new_group()
            )
            self.peers.append(peer)
            self.addCleanup(os_support.stop, peer, self.dir / f"{name}-state", self.env)
        self.assertIn("pid", self.start())
        self._wait_reachable()

    def _wait_reachable(self) -> None:
        deadline = time.monotonic() + START_TIMEOUT_S
        while time.monotonic() < deadline:
            status = self._json("status")
            if isinstance(status, list) and all(p["reachable"] for p in status):
                return
            time.sleep(POLL_S)
        self.fail(f"peers did not start: {self._cli('status').stdout}")

    def test_put_get_ls_history_rm(self) -> None:
        data = bytes(range(256)) * 4000
        (self.dir / "in.bin").write_bytes(data)
        self._shown("photos/a.bin v1", "put", "in.bin", "photos/a.bin", "--class", "archive")
        self._shown("out.bin", "get", "photos/a.bin", "out.bin")
        self.assertEqual((self.dir / "out.bin").read_bytes(), data)
        part = self._json("get", "photos/a.bin", "part.bin", "--offset", "1000", "--length", "50")
        self.assertEqual(part["size"], 50)
        self.assertEqual((self.dir / "part.bin").read_bytes(), data[1000:1050])
        listed = self._json("ls", "photos/")
        self.assertEqual(len(listed), 1)
        self.assertEqual(listed[0]["storage_class"], "archive")
        self.assertEqual(listed[0]["health"], "protected")
        self.assertEqual(listed[0]["size"], 1024000)
        self._shown("photos/a.bin", "ls")
        self._shown("photos/a.bin v2", "put", "in.bin", "photos/a.bin")
        self.assertEqual([e["version"] for e in self._json("history", "photos/a.bin")], [1, 2])
        self.assertEqual(self._json("snapshot", "s1", "photos/")["files"], 1)
        self.assertEqual(self._json("snapshot", "--list"), {"snapshots": {"s1": 1}})
        self._shown("s1 (1 files)", "snapshot", "--list")
        self.assertEqual(self._json("mv", "photos/a.bin", "photos/b.bin")["version"], 1)
        self.assertEqual(self._json("get", "photos/b.bin", "moved.bin")["size"], 1024000)
        self._shown("photos/b.bin -> photos/a.bin v4", "mv", "photos/b.bin", "photos/a.bin")
        self._shown("deleted in v5", "rm", "photos/a.bin")
        self.assertEqual(self._json("ls"), [])
        graph = self._json("graph", "")
        self.assertEqual(len([v for v in graph["vertices"] if v["kind"] == "peer"]), PEERS)
        self._shown("running", "status")
        events = self._json("events")
        self.assertIn(
            ("put", "photos/a.bin", 1024000),
            [(e["kind"], e.get("path"), e.get("size")) for e in events],
        )
        self.assertIn("get photos/a.bin 1024000 bytes", self._cli("events").stdout)
        last = self._cli("events", "--follow", "--count", "1", "--json").stdout.splitlines()
        self.assertEqual(json.loads(last[0])["seq"], 1)

    def test_misuse_is_answered_in_the_commands_own_words(self) -> None:
        version = self._cli("--version")
        self.assertEqual((version.returncode, version.stdout.strip()), (0, "guildfs 0.1.0"))
        self.assertEqual(self._cli("events", "--count", "-3").returncode, 2)
        self.assertIn("needs a name", self._json("graph", "--view", "member", "")["error"])
        self.assertIn("(a client, no peer)", self._json("start")["error"])
        tui = self._cli("tui")  # run without a terminal
        self.assertEqual(tui.returncode, 2)
        self.assertIn("the TUI needs a terminal", tui.stderr)
        (self.dir / "five").write_bytes(b"12345")
        self.assertEqual(self._json("put", "five", "a.txt")["version"], 1)
        missing = self._json("get", "a.txt", "no/such/dir/out")["error"]
        self.assertIn("does not exist", missing)
        self.assertNotIn(".part", missing)
        past = self._json("get", "a.txt", "past", "--offset", "6")["error"]
        self.assertIn("offset 6 is past its end (5 bytes)", past)
        self.assertFalse((self.dir / "past").exists())
        self.assertFalse((self.dir / "past.part").exists())
        self.assertEqual(self._json("get", "a.txt", "end", "--offset", "5")["size"], 0)

    def test_errors_are_reported_with_exit_status_1(self) -> None:
        missing = self._cli("get", "nothing", "out.bin")
        self.assertEqual(missing.returncode, 1)
        self.assertIn("guildfs: get nothing: no such file", missing.stderr)
        self.assertFalse((self.dir / "out.bin.part").exists())
        failed = self._json("get", "nothing", "out.bin")
        self.assertEqual(failed, {"error": "get nothing: no such file"})
        self.assertEqual(self._cli("put", "no-such-local-file", "x").returncode, 1)
        self.assertIn("needs control quorum_store", self._json("revoke", "p3")["error"])
        # a backend acts for one member: who it is is said when it starts
        late = self._cli("status", "--guild", str(self.dir / "none.toml"))
        self.assertEqual(late.returncode, 2)
        self.assertIn("go with start or serve", late.stderr)
        both = self._cli("graph", "--dot", "--json")
        self.assertEqual(both.returncode, 2)
        self.assertIn("two outputs", json.loads(both.stdout)["error"])
        self.assertIn("graph: no peer named nobody", self._json("graph", "--view", "peer", "nobody")["error"])
        self._shown("delegates", "graph", "--view", "peer", "p1")
        self.assertIn("already runs", self._json("start")["error"])
        self.assertIn("no backend runs", self._json("--state", "elsewhere", "status")["error"])
        # guildfs.ini errors name the file and the line, the old guild.toml says where things went
        (self.dir / "bad.ini").write_text("[modules]\nplacement = crush\n")
        bad = self._json("--setup", "bad.ini", "--state", "s1", "start")["error"]
        self.assertIn("bad.ini line 2: [modules] placement = crush", bad)
        (self.dir / "old.toml").write_text('[implementations]\nstorage = "local_disk"\n')
        old = self._json("--guild", "old.toml", "--state", "s2", "start")["error"]
        self.assertIn("[implementations] is in guildfs.ini now", old)
        self.assertIn("no peer named", self._json("--state", "s3", "serve", "nobody")["error"])

    def test_a_stopped_peer_is_unreachable_and_reads_go_around_it(self) -> None:
        (self.dir / "in.txt").write_text("survives")
        self._shown("doc v1", "put", "in.txt", "doc", "--class", "archive")
        os_support.ask_to_stop(self.peers[0], self.dir / "p1-state", self.env)
        self.assertEqual(self.peers[0].wait(timeout=10), 0)
        self.assertFalse((self.dir / "p1-state" / "backend.port").exists())
        status = self._json("status")
        self.assertEqual(status[0]["name"], "p1")
        self.assertFalse(status[0]["reachable"])
        self.assertTrue(status[1]["reachable"] and status[1]["keeper"])
        self._shown("unreachable", "status")
        self._shown("out.txt", "get", "doc", "out.txt")
        self.assertEqual((self.dir / "out.txt").read_text(), "survives")

    def test_stop_then_start_again_over_the_files_a_crash_left(self) -> None:
        self.assertEqual(self._json("stop"), {"stopped": str(self.dir / ".guildfs")})
        self.assertIn("no backend runs", self._cli("status").stderr)
        (self.dir / ".guildfs" / "backend.port").write_text("1\n")
        (self.dir / ".guildfs" / "backend.token").write_text("stale")
        self.assertIn("pid", self.start())
        self.assertEqual(len(self._json("status")), PEERS)

    @unittest.skipIf(sys.platform == "win32" or os.getuid() == 0, "a folder's write bit binds no one")
    def test_stop_in_a_read_only_state_folder_says_it_stopped(self) -> None:
        state = self.dir / ".guildfs"
        state.chmod(0o555)
        self.addCleanup(state.chmod, 0o755)
        self.assertEqual(self._json("stop"), {"stopped": str(state)})
        self.assertIn("no backend runs", self._cli("status").stderr)


class Keys(Command):
    """guildfs init and invite, which need no guild.toml, no peers and no backend"""

    def test_init_and_invite_print_the_keys_guild_toml_names(self) -> None:
        self.scratch()
        root = self._json("init", "root.id")["root"]
        self.assertEqual(len(root), 64)
        invite = ("invite", "alice.id", "--by", "root.id", "--role", "user", "--json")
        key = json.loads(self._cli(*invite).stdout)["key"]
        self.assertNotEqual(key, root)
        self.assertEqual(json.loads(self._cli(*invite).stdout)["key"], key)  # renewed, same key
        self._shown("put it in guild.toml", *invite[:-1])
        self.assertEqual(self._cli("invite", "x.id", "--by", "root.id", "--role", "god").returncode, 2)
        # a root is made once; a member invites, a user holds no right to
        self.assertIn("exists", self._json("init", "root.id")["error"])
        wrong = ("invite", "bob.id", "--by", "alice.id", "--role", "user", "--json")
        self.assertIn("no right to invite", json.loads(self._cli(*wrong).stdout)["error"])
        member = ("invite", "carol.id", "--by", "root.id", "--role", "member", "--json")
        self.assertEqual(len(json.loads(self._cli(*member).stdout)["key"]), 64)
        device = ("invite", "nas.id", "--by", "carol.id", "--role", "peer", "--json")
        self.assertEqual(len(json.loads(self._cli(*device).stdout)["key"]), 64)


class Client(unittest.TestCase):
    """the client against a backend that is silent, gone or odd: no guildfsd needed"""

    def setUp(self) -> None:
        self.dir = os_support.scratch("guildfs-client-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        (self.dir / "backend.token").write_text("t")

    def _listen(self, hello: bool) -> None:
        """a listener on the port file's port that reads the hello and answers it, then says nothing
        until the client leaves, or that closes the connection instead"""
        server = socket.create_server(("127.0.0.1", 0))
        self.addCleanup(server.close)
        (self.dir / "backend.port").write_text(f"{server.getsockname()[1]}\n")

        def serve() -> None:
            conn, _ = server.accept()
            with conn:
                conn.settimeout(10)
                conn.recv(1 << 16)
                if hello:
                    header = local.encode(ok=True)
                    conn.sendall(struct.pack(">I", len(header)) + header)
                    while conn.recv(1 << 16):
                        pass

        thread = threading.Thread(target=serve, daemon=True)
        thread.start()
        self.addCleanup(thread.join, 10)

    def test_a_request_times_out_on_silence(self) -> None:
        self._listen(hello=True)
        with (
            mock.patch.object(local, "SILENCE_TIMEOUT_S", 0.2),
            local.Backend(self.dir) as b,
            self.assertRaises(local.BackendError) as caught,
        ):
            b.ls("")
        self.assertEqual(caught.exception.code, "timeout")

    def test_the_port_file_goes_only_when_nothing_listens_on_it(self) -> None:
        self._listen(hello=False)  # a live backend that refused the hello keeps its file
        cli.clear_stale_port(self.dir)
        self.assertTrue((self.dir / "backend.port").exists())
        (self.dir / "backend.port").write_text(f"{_free_port()}\n")
        cli.clear_stale_port(self.dir)
        self.assertFalse((self.dir / "backend.port").exists())

    def test_revoke_at_is_a_time_ahead_a_date_or_the_start(self) -> None:
        self.assertEqual(cli.revoked_at("start", 100.0), 0)
        self.assertEqual(cli.revoked_at("+90s", 100.0), 190_000_000)
        self.assertEqual(cli.revoked_at("+2h", 0.0), 7_200_000_000)
        self.assertEqual(cli.revoked_at("+3d", 0.0), 3 * 86_400_000_000)
        self.assertEqual(cli.revoked_at("2026-11-20T10:00:00+00:00", 0.0), 1_795_168_800_000_000)
        for odd in ("+2", "2h", "+h", "soon", ""):
            with self.assertRaisesRegex(RuntimeError, "is not start"):
                cli.revoked_at(odd, 0.0)
        # the time goes to the backend as it is, and none means now, which the backend reads
        sent: list[dict[str, Any]] = []
        backend = mock.Mock()
        backend.request.side_effect = lambda op, **fields: sent.append(fields)
        args = cli._parser(False).parse_args(["revoke", "p4", "--at", "start"])
        self.assertEqual(cli._revoke(backend, args), {"revoked": "p4", "at_us": 0})
        self.assertEqual(
            cli._revoke(backend, cli._parser(False).parse_args(["revoke", "p4"])), {"revoked": "p4"}
        )
        self.assertEqual(sent, [{"name": "p4", "at_us": 0}, {"name": "p4"}])

    def test_counts_names_and_local_files_are_checked_before_the_backend_is_asked(self) -> None:
        self.assertEqual(cli._count("0"), 0)
        self.assertEqual(cli._count("70000000"), 70_000_000)
        for odd in ("-5", "-1", "99999999999999999999", "1.5", ""):
            with self.assertRaises(argparse.ArgumentTypeError):
                cli._count(odd)
        backend = mock.Mock()
        far = cli._parser(False).parse_args(["revoke", "p4", "--at", "+99999999999d"])
        with self.assertRaisesRegex(RuntimeError, "is too far"):
            cli._revoke(backend, far)
        backend.request.assert_not_called()
        # a path may hold a quote or a backslash: Graphviz gets them escaped
        graph = {
            "vertices": [{"id": 'file:a"b\\c', "kind": "file"}, {"id": "k", "kind": "peer", "name": "k1"}],
            "edges": [{"from": 'file:a"b\\c', "to": "k", "kind": "holds"}],
        }
        drawn = cli.dot(graph)
        self.assertIn('"file:a\\"b\\\\c" -> "k"', drawn)
        self.assertIn('label="a\\"b\\\\c"', drawn)

    def test_interrupts_and_odd_answers_end_in_one_line(self) -> None:
        cases: list[tuple[BaseException, str, int]] = [
            (KeyboardInterrupt(), "interrupted", cli.INTERRUPTED),
            (KeyError("version"), "an answer lacks the field 'version'", 1),
            (json.JSONDecodeError("Expecting value", "", 0), "Expecting value", 1),
        ]
        for raised, said, status in cases:
            out, err = io.StringIO(), io.StringIO()
            failing = mock.patch.object(cli, "_run", side_effect=raised)
            with failing, contextlib.redirect_stdout(out):
                self.assertEqual(cli.main(["status", "--json"]), status)
            self.assertIn(said, json.loads(out.getvalue())["error"])
            with failing, contextlib.redirect_stderr(err):
                self.assertEqual(cli.main(["status"]), status)
            lines = err.getvalue().splitlines()
            self.assertEqual(len(lines), 1)
            self.assertIn(f"guildfs: {said}", lines[0])

    def test_an_interrupted_put_says_the_file_may_still_be_stored(self) -> None:
        out = io.StringIO()
        with mock.patch.object(cli, "_run", side_effect=KeyboardInterrupt()), contextlib.redirect_stdout(out):
            self.assertEqual(cli.main(["put", "a", "b", "--json"]), cli.INTERRUPTED)
        self.assertIn("is still stored", json.loads(out.getvalue())["error"])

    def test_a_start_that_fails_says_the_backends_own_error(self) -> None:
        log = self.dir / "backend.log"
        log.write_text('{"error": "an older start"}\n')
        logged = log.stat().st_size
        self.assertIsNone(cli._said_why(log, logged))  # this start said nothing
        with log.open("a") as f:
            f.write('{"error": "charter 2 is sealed by 1 of the 2 founders it needs"}\np3: announce: late\n')
        self.assertEqual(cli._said_why(log, logged), "charter 2 is sealed by 1 of the 2 founders it needs")

    def test_sync_watch_ends_quietly_on_an_interrupt(self) -> None:
        passes = [Counts(put=1), KeyboardInterrupt()]
        with mock.patch("guildfs.sync.sync_once", side_effect=passes):
            total = sync(cast(Any, None), cast(Any, None), watch=True, interval=0)
        self.assertEqual(total.put, 1)
        with (
            mock.patch("guildfs.sync.sync_once", side_effect=KeyboardInterrupt()),
            self.assertRaises(KeyboardInterrupt),
        ):
            sync(cast(Any, None), cast(Any, None))


if __name__ == "__main__":
    unittest.main()
