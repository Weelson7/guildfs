"""the Slurm deployment (Roadmap P4): tools/make_guild.py, and deploy/slurm/smoke.sh run against a
guild of four peers on three loopback addresses (127.0.0.1 to .3 stand for three nodes)
the smoke run needs guildfsd from the `gcc` preset; it is skipped without it, and on Windows,
since smoke.sh is a bash script for the Linux cluster
"""

from __future__ import annotations

import json
import os
import shutil
import socket
import subprocess
import sys
import time
import unittest

from tests import os_support
from tests.os_support import GUILDFSD, PRESET, PYTHONPATH, ROOT
from tools.make_guild import Shape, guild_toml, guildfs_ini, main

HOSTS = ["127.0.0.1", "127.0.0.2", "127.0.0.3"]
PORT_TRIES = 20
PEERS = 4
START_TIMEOUT_S = 30.0
POLL_S = 0.3


def _free_base_port() -> int:
    """a port whose next PEERS ports all bound at once, so they were free a moment ago"""
    for _ in range(PORT_TRIES):
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            base = int(probe.getsockname()[1])
        held = []
        try:
            for port in range(base, base + PEERS):
                s = socket.socket()
                held.append(s)
                s.bind(("127.0.0.1", port))
            return base
        except OSError:
            continue
        finally:
            for s in held:
                s.close()
    raise RuntimeError(f"no {PEERS} consecutive free ports in {PORT_TRIES} tries")


class MakeGuild(unittest.TestCase):
    def test_peers_spread_over_hosts_with_the_last_ones_not_keepers(self) -> None:
        text = guild_toml(HOSTS, Shape(5, 2, 9000))
        self.assertEqual(text.count("[[peer]]"), 5)
        self.assertEqual(text.count("keeper = true"), 3)
        self.assertEqual(text.count("keeper = false"), 2)
        self.assertIn('host = "127.0.0.2"\nport = 9001\nregion = 1', text)
        self.assertIn('host = "127.0.0.1"\nport = 9003\nregion = 0', text)
        self.assertNotIn("data", text)
        setup = guildfs_ini(HOSTS, Shape(5, 2, 9000))
        self.assertIn("critical_replicas = 3", setup)
        self.assertIn("control = quorum_store", setup)

    def test_impossible_shapes_are_refused(self) -> None:
        for hosts, peers, non_keepers in (([], 1, 0), (HOSTS, 0, 0), (HOSTS, 2, 2)):
            with self.assertRaises(ValueError):
                guild_toml(hosts, Shape(peers, non_keepers))
            with self.assertRaises(ValueError):
                guildfs_ini(hosts, Shape(peers, non_keepers))
        self.assertEqual(main(["--hosts", "h", "--peers", "1", "--out", "/d", "--non-keepers", "1"]), 1)
        with self.assertRaises(ValueError):
            guild_toml(HOSTS, Shape(4, 1, 65534))

    def test_critical_replicas_count_only_the_keepers_regions(self) -> None:
        self.assertIn("critical_replicas = 2", guildfs_ini(HOSTS, Shape(3, 1, 9000)))

    def test_the_erasure_code_fits_the_keepers(self) -> None:
        six = guildfs_ini([f"n{i}" for i in range(6)], Shape(6, 0, 9000))
        self.assertIn("erasure_data = 4\nerasure_parity = 2", six)
        three = guildfs_ini(HOSTS, Shape(4, 1, 9000))
        self.assertIn("erasure_data = 2\nerasure_parity = 1", three)
        five = guildfs_ini([f"n{i}" for i in range(5)], Shape(5, 0, 9000))
        self.assertIn("erasure_data = 3\nerasure_parity = 2", five)
        one_host = guildfs_ini(["n0"], Shape(4, 0, 9000))
        self.assertIn("erasure_data = 3\nerasure_parity = 1", one_host)

    def test_hosts_are_escaped(self) -> None:
        self.assertIn('host = "node\\"1"', guild_toml(['node"1'], Shape(2, 1, 9000)))

    def test_both_files_are_written(self) -> None:
        out = os_support.scratch("guildfs-cli-")
        self.addCleanup(shutil.rmtree, out, True)
        self.assertEqual(main(["--hosts", "h", "--peers", "2", "--out", str(out)]), 0)
        self.assertIn("[[peer]]", (out / "guild.toml").read_text())
        self.assertIn("[modules]", (out / "guildfs.ini").read_text())


class NativeUsage(unittest.TestCase):
    def test_usage_errors_exit_2_before_guildfs_ini_is_read(self) -> None:
        if not GUILDFSD.exists():
            self.skipTest(f"the {PRESET} preset has not been built")
        bad = (["bogus"], ["serve", "a", "b"], ["init"], ["invite", "x.id"], ["put"], ["--as"])
        for args in bad:
            done = subprocess.run(
                [str(GUILDFSD), "--setup", "/nonexistent/guildfs.ini", *args],
                capture_output=True,
                text=True,
                timeout=60,
                check=False,
            )
            self.assertEqual(done.returncode, 2, args)
            self.assertIn("usage", json.loads(done.stdout)["error"])


class SmokeOnLoopback(unittest.TestCase):
    """the cluster check, its peers served through the Python CLI; NativeSmokeOnLoopback serves
    them with guildfsd itself, as the cluster does"""

    command: tuple[str, ...] = (sys.executable, "-m", "guildfs")

    def setUp(self) -> None:
        if sys.platform == "win32":
            self.skipTest("smoke.sh is a bash script for the Linux cluster")
        if not GUILDFSD.is_file():
            self.skipTest(f"the {PRESET} preset has not been built")
        self.dir = os_support.scratch("guildfs-cli-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        shape = Shape(PEERS, 1, _free_base_port())
        (self.dir / "guild.toml").write_text(guild_toml(HOSTS, shape))
        (self.dir / "guildfs.ini").write_text(guildfs_ini(HOSTS, shape))
        self.env = {**os.environ, "PYTHONPATH": str(PYTHONPATH), "GUILDFSD": str(GUILDFSD)}
        self.env["GUILDFS"] = f"{sys.executable} -m guildfs"
        for i in range(PEERS):
            cmd = [*self.command, "--setup", str(self.dir / "guildfs.ini")]
            cmd += ["--data", str(self.dir / "data" / f"p{i + 1}")]
            state = self.dir / "data" / f"p{i + 1}-state"
            peer = subprocess.Popen(
                [*cmd, "--state", str(state), "serve", f"p{i + 1}"],
                env=self.env,
                cwd=self.dir,
                stdout=subprocess.DEVNULL,
                **os_support.new_group(),
            )
            self.addCleanup(os_support.stop, peer, state, self.env)

    def test_the_cluster_smoke_check_passes(self) -> None:
        smoke = ROOT / "deploy" / "slurm" / "smoke.sh"
        deadline = time.monotonic() + START_TIMEOUT_S
        report: dict[str, object] = {}
        while time.monotonic() < deadline:
            done = subprocess.run(
                ["bash", str(smoke), str(self.dir)],
                env=self.env,
                cwd=self.dir,
                capture_output=True,
                text=True,
                timeout=120,
                check=False,
            )
            report = json.loads(done.stdout) if done.stdout.startswith("{") else {}
            if report.get("passed"):
                break
            time.sleep(POLL_S)
        self.assertTrue(report.get("passed"), report)
        self.assertEqual(report["nodes"], 3)
        self.assertEqual(report["non_keepers"], 1)


class NativeSmokeOnLoopback(SmokeOnLoopback):
    command = (str(GUILDFSD),)


if __name__ == "__main__":
    unittest.main()
