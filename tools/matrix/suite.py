"""the certification suite: properties of tools/matrix/properties.md, run on one configuration.

Each test drives a guild of keepers through the guildfs command, as a user would, and never looks
at which implementation runs: the configuration comes from the environment (GFS_MATRIX, the
[modules] of every member's guildfs.ini, as JSON), so the same tests certify every configuration.
A property a configuration cannot offer by nature is skipped with the reason. Tests are named by
the ids of the properties they certify.

Usage: GFS_MATRIX='{"cipher": "xchacha", ...}' python -m unittest tools.matrix.suite [-k f3]
"""

from __future__ import annotations

import json
import os
import random
import shutil
import socket
import string
import subprocess
import sys
import time
import unittest
from collections import Counter
from collections.abc import Mapping
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from tests import os_support
from tests.os_support import GUILDFSD
from tests.sim.harness import SEGMENT, Guild, MiB, Peer, Shape, built, payload

sys.path.insert(0, str(os_support.PYTHONPATH))  # the TUI's link, imported as the TUI does
from guildfs.tui.link import Link, Transfer

KEEPERS = 5
CLIENTS = 6
SMALL_FILES = 300
# three copies, or two data units and one parity unit: either way a file survives one keeper
# lost, and three copies survive two. Repair is quick, so a test sees it happen.
RULES: dict[str, dict[str, object]] = {
    "redundancy": {"archive_replicas": 3, "erasure_data": 2, "erasure_parity": 1},
    "repair": {"scan_seconds": 1, "archive_delay_seconds": 2},
}
# repair that waits longer than a test, for tests where a stopped keeper must not be replaced
SLOW: dict[str, object] = {"scan_seconds": 1, "archive_delay_seconds": 60}
SCANS_S = 3
# 38 days: past TOMBSTONE_RETENTION_ARCHIVE (30 days) and PURGE_WRITE_WINDOW (7 days) together
PURGE_AFTER_S = 38 * 86400
# D2: a file of this many segments, larger than MEM_LIMIT (core/common/config.hpp), which its
# writer and its reader must each stay under. On 2026-11-25 a writer peaked at 411 to 461 MiB and
# a reader at 197 MiB for this file, and the same for one twice as large.
D2_SEGMENTS = 10
MEM_LIMIT = 512 * MiB
# a read's deadline with frozen holders: RPC_TIMEOUT and a connect attempt per holder tried
CALL_DEADLINE_S = 20
NO_FILES = "in_memory storage keeps no unit file on disk"
NO_KEYS = "identity = flat_acl has no root key, delegations nor revocations"
NOT_BUILT = f"the {os_support.PRESET} preset has not been built"
NO_MOUNT = "no guildfs_mount built, or no FUSE (fusermount3, /dev/fuse) here"
MOUNT_WAIT_S = 10
# S4: Spark in local mode on a text of this size, read and written each way
SPARK_HOME = Path(os.environ.get("SPARK_HOME") or Path.home() / "spark-4.2.0-bin-hadoop3")
CONNECTOR = os_support.ROOT / "spark" / "build" / "guildfs-spark.jar"
WORDCOUNT = os_support.ROOT / "spark" / "jobs" / "wordcount.py"
PAGERANK = os_support.ROOT / "spark" / "jobs" / "pagerank.py"
S4_BYTES = 4 * MiB
SPARK_TIMEOUT_S = 300


def configuration() -> dict[str, str]:
    """the [modules] this run certifies; empty for the defaults"""
    chosen: dict[str, str] = json.loads(os.environ.get("GFS_MATRIX", "{}"))
    return chosen


def keepers(count: int = KEEPERS, regions: int = 1) -> list[Peer]:
    """keepers k1, k2, ... spread over `regions` regions in turn"""
    return [Peer(f"k{i}", region=i % regions) for i in range(1, count + 1)]


def tolerated(modules: dict[str, str]) -> int:
    """how many holders of an Archive file may be lost under RULES"""
    redundancy = RULES["redundancy"]
    lost = redundancy["erasure_parity"] if modules.get("redundancy") == "erasure" else 2
    return int(str(lost))


def flip(unit: Path) -> None:
    """flips 16 bytes in the middle of a stored unit, its size unchanged"""
    data = bytearray(unit.read_bytes())
    middle = len(data) // 2
    for i in range(middle, min(middle + 16, len(data))):
        data[i] ^= 0xFF
    unit.write_bytes(bytes(data))


def ini(sections: dict[str, dict[str, object]]) -> str:
    lines = []
    for section, keys in sections.items():
        lines += [f"[{section}]"] + [f"{k} = {v}" for k, v in keys.items()]
    return "\n".join(lines) + "\n"


SESSION_MAGIC = (0x31534647).to_bytes(4, "little")  # core/common/config.hpp, "GFS1"
SESSION_VERSION = 5


def frame(body: bytes) -> bytes:
    """a session frame: its length, little endian, then its bytes"""
    return len(body).to_bytes(4, "little") + body


def frames(data: bytes) -> list[bytes]:
    """the frames in what a peer sent back"""
    out = []
    while len(data) >= 4:
        size = int.from_bytes(data[:4], "little")
        out.append(data[4 : 4 + size])
        data = data[4 + size :]
    return out


def stranger(port: int, *sent: bytes, wait_s: float = 8.0) -> tuple[bytes, bool]:
    """what a peer sends back to a connection that sends `sent`, and whether it closed it"""
    got = b""
    with socket.create_connection(("127.0.0.1", port), timeout=wait_s) as s:
        try:
            for chunk in sent:
                s.sendall(chunk)
            while chunk := s.recv(65536):
                got += chunk
        except TimeoutError:
            return got, False
        except OSError:
            return got, True
    return got, True


def tui_get(link: Link, path: str, local: Path) -> bytes:
    """a file as the TUI's Files screen gets it: a Transfer run over its link"""
    t = Transfer("get", path, local)
    t.run(link)
    if t.state != "done":
        raise AssertionError(f"the TUI's get of {path}: {t.state}")
    return local.read_bytes()


def mounted(g: Guild, test: unittest.TestCase, name: str = "s3") -> Path | None:
    """the guild mounted with guildfs_mount, as deploy/native/mount_test.sh does, a client of the
    default device's backend, unmounted when the test ends; None where FUSE is not available"""
    binary = GUILDFSD.with_name("guildfs_mount")
    if not (binary.is_file() and shutil.which("fusermount3") and Path("/dev/fuse").exists()):
        return None
    mount = g.dir / f"{name}-mnt"
    mount.mkdir()
    g.backend_pid()  # started if it does not run
    cmd = [str(binary), "--state", str(g.dir / "state-default-guild")]
    proc = subprocess.Popen([*cmd, str(mount)], stderr=subprocess.DEVNULL)
    test.addCleanup(proc.wait, MOUNT_WAIT_S)
    test.addCleanup(proc.terminate)
    test.addCleanup(subprocess.run, ["fusermount3", "-uz", str(mount)], check=False)
    deadline = time.monotonic() + MOUNT_WAIT_S
    while not os.path.ismount(mount) and proc.poll() is None and time.monotonic() < deadline:
        time.sleep(0.05)
    return mount if os.path.ismount(mount) else None


def no_spark() -> str:
    """why Spark cannot run here, empty when it can; the connector is built if it is not"""
    if not (shutil.which("java") and shutil.which("javac") and shutil.which("bash")):
        return "no Java 17 (java, javac) or no bash"
    if not (SPARK_HOME / "bin" / "spark-submit").is_file():
        return f"no Spark at {SPARK_HOME} (set SPARK_HOME)"
    if not CONNECTOR.is_file():
        env = {**os.environ, "SPARK_HOME": str(SPARK_HOME)}
        build = os_support.ROOT / "spark" / "build.sh"
        done = subprocess.run(["bash", str(build)], env=env, capture_output=True, text=True, check=False)
        if done.returncode != 0:
            return f"the connector does not build: {done.stderr.strip()}"
    return ""


def words(size: int, seed: int) -> bytes:
    """about `size` bytes of lines of words that repeat as in prose: a Zipf law over 5000 words"""
    source = random.Random(seed)
    letters = string.ascii_lowercase
    vocabulary = ["".join(source.choices(letters, k=source.randint(1, 9))) for _ in range(5000)]
    weights = [1 / rank for rank in range(1, len(vocabulary) + 1)]
    drawn = source.choices(vocabulary, weights, k=size // 6)
    return "".join(" ".join(drawn[at : at + 12]) + "\n" for at in range(0, len(drawn), 12)).encode()


def spark_submit(g: Guild, *args: str) -> float:
    """seconds `spark-submit ARGS` took in local mode, with the connector on the guild's default
    backend and Spark's scratch in the guild's directory; the test fails if it fails"""
    scratch = g.dir / "spark"
    (scratch / "tmp").mkdir(parents=True, exist_ok=True)
    conf = {
        "spark.hadoop.fs.gfs.impl": "guildfs.spark.GuildFileSystem",
        "spark.hadoop.fs.gfs.state": str(g.dir / "state-default-guild"),
        "spark.local.dir": str(scratch),
        "spark.driver.extraJavaOptions": f"-Djava.io.tmpdir={scratch / 'tmp'}",
        "spark.eventLog.enabled": "false",
        "spark.ui.enabled": "false",
    }
    cmd = [str(SPARK_HOME / "bin" / "spark-submit"), "--master", "local[2]", "--driver-memory", "1g"]
    cmd += ["--jars", str(CONNECTOR)] + [f"--conf={k}={v}" for k, v in conf.items()]
    env = {**os.environ, "SPARK_LOCAL_IP": "127.0.0.1", "PYSPARK_PYTHON": sys.executable}
    env.pop("PYTHONPATH", None)
    start = time.monotonic()
    done = subprocess.run(
        [*cmd, *args], env=env, capture_output=True, text=True, timeout=SPARK_TIMEOUT_S, check=False
    )
    g.test.assertEqual(done.returncode, 0, f"spark-submit {' '.join(args)}: {done.stderr[-3000:]}")
    return time.monotonic() - start


def parts(folder: Path) -> list[str]:
    """the lines of the part files a Spark job saved in a local folder, sorted"""
    return sorted(line for part in sorted(folder.glob("part-*")) for line in part.read_text().splitlines())


def shared_guild(cls: type[unittest.TestCase], shape: Shape) -> Guild:
    """a guild for every test of `cls`, stopped when the class is done"""

    class Holder(unittest.TestCase):  # stands for the class; inside, so no loader runs it
        def runTest(self) -> None:  # noqa: N802 (unittest's name)
            pass

    holder = Holder()
    cls.addClassCleanup(holder.doCleanups)
    return Guild(holder, shape)


class Shared(unittest.TestCase):
    """properties that stop no peer, on one guild of five keepers"""

    g: Guild
    modules: dict[str, str]

    @classmethod
    def setUpClass(cls) -> None:
        cls.modules = configuration()
        if built():
            setup: dict[str, Mapping[str, object]] = {**RULES, "modules": cls.modules}
            cls.g = shared_guild(cls, Shape(peers=keepers(regions=2), setup=setup))

    def setUp(self) -> None:
        if not built():
            self.skipTest(NOT_BUILT)

    def test_d1_a_read_returns_what_was_written_whole_and_by_range(self) -> None:
        g = self.g
        for size in (1, MiB, 3 * MiB + 17):
            data = payload(size, seed=size)
            g.put(data, f"d1/{size}")
            self.assertEqual(g.get(f"d1/{size}", state="reader"), data)
        whole = payload(3 * MiB + 17, seed=3 * MiB + 17)
        for offset, length in ((0, 1), (MiB - 5, 10), (2 * MiB, MiB + 17)):
            got = g.get_range(f"d1/{3 * MiB + 17}", offset, length, state="reader")
            self.assertEqual(got, whole[offset : offset + length])

    def test_d4_the_same_content_stored_twice_costs_its_space_once(self) -> None:
        if self.modules.get("storage") == "in_memory":
            self.skipTest(NO_FILES)
        g = self.g
        data = payload(2 * MiB, seed=4)
        g.put(data, "d4/first")
        once = g.stored_bytes()
        g.put(data, "d4/second")
        self.assertLess(g.stored_bytes() - once, len(data) // 10)
        self.assertEqual(g.get("d4/second"), data)

    def test_d5_many_small_files_are_put_listed_and_read_back(self) -> None:
        g = self.g
        up, down = g.dir / "d5-up", g.dir / "d5-down"
        files = {f"f{i:03}": payload(100 + 7 * i, seed=5000 + i) for i in range(SMALL_FILES)}
        up.mkdir()
        down.mkdir()
        for name, data in files.items():
            (up / name).write_bytes(data)
        self.assertEqual(g.cli("sync", str(up), "d5/", state="d5-up")["put"], SMALL_FILES)
        self.assertEqual(len(g.cli("ls", "d5/", state="d5-down")), SMALL_FILES)
        self.assertEqual(g.cli("sync", str(down), "d5/", state="d5-down")["got"], SMALL_FILES)
        for name, data in files.items():
            self.assertEqual((down / name).read_bytes(), data, name)

    def test_p3_an_invalid_setup_is_refused_at_start_with_its_reason(self) -> None:
        g = self.g
        rendezvous: dict[str, object] = {"discovery": "rendezvous", "control": "local_store"}
        cases: list[tuple[tuple[str, ...], dict[str, dict[str, object]]]] = [
            (("discovery", "control"), {"modules": rendezvous}),
            (("placement",), {"modules": {"placement": "no_such_placement"}}),
            (("erasure",), {"redundancy": {"erasure_data": 12, "erasure_parity": 8}}),
        ]
        for i, (keys, bad) in enumerate(cases):
            sections = {"modules": {**self.modules, **bad.get("modules", {})}}
            sections |= {k: v for k, v in bad.items() if k != "modules"}
            setup, state = g.dir / f"p3-{i}.ini", g.dir / f"p3-state-{i}"
            setup.write_text(ini(sections))
            on = ("--setup", str(setup), "--state", str(state))
            self.addCleanup(g.raw, *on, "stop")
            done = g.raw(*on, "start")
            said = (done.stdout + done.stderr).lower()
            self.assertNotEqual(done.returncode, 0, f"{bad} started: {said}")
            named = any(k in said for k in keys)
            self.assertTrue(named, f"{bad}: the reason names none of {keys}: {said}")

    def test_s1_many_clients_at_once_each_read_their_own(self) -> None:
        g = self.g

        def work(i: int) -> bool:
            mine = payload(200_000 + i, seed=100 + i)
            g.put(mine, f"s1/{i}", state=f"c{i}")
            g.put(mine, "s1/shared", state=f"c{i}")
            return g.get(f"s1/{i}", state=f"c{i}") == mine

        with ThreadPoolExecutor(CLIENTS) as pool:
            self.assertTrue(all(pool.map(work, range(CLIENTS))))
        # the shared path has one current version, and it is one of the clients'
        shared = g.get("s1/shared", state="reader")
        self.assertIn(shared, [payload(200_000 + i, seed=100 + i) for i in range(CLIENTS)])
        self.assertEqual(len(g.cli("ls", "s1/")), CLIENTS + 1)

    def test_s2_each_keeper_stores_about_its_share(self) -> None:
        if self.modules.get("storage") == "in_memory":
            self.skipTest(NO_FILES)
        g = self.g
        names = [p.name for p in g.shape.peers]

        def stored(p: str) -> int:
            return sum(f.stat().st_size for f in g.units(p))

        before = {p: stored(p) for p in names}
        folder = g.dir / "s2"
        folder.mkdir()
        for i in range(40):
            (folder / f"f{i}").write_bytes(payload(64 * 1024, seed=2000 + i))
        g.cli("sync", str(folder), "s2/", "--class", "archive", state="s2")
        grown = {p: stored(p) - before[p] for p in names}
        share = sum(grown.values()) / len(names)  # equal capacities
        for p, size in grown.items():
            self.assertTrue(share / 2 <= size <= 2 * share, f"{p} grew {size}, its share {share}")

    def test_s5_a_members_graph_matches_the_guild(self) -> None:
        g = self.g
        names = [p.name for p in g.shape.peers]

        def stored(p: str) -> int:
            return sum(f.stat().st_size for f in g.units(p))

        before = {p: stored(p) for p in names}
        g.put(payload(MiB, seed=55), "s5/doc")
        graph = g.cli("graph", "s5/", state="reader")
        peers = {v["id"]: v.get("name", "") for v in graph["vertices"] if v["kind"] == "peer"}
        self.assertEqual(sorted(peers.values()), sorted(names))  # every keeper, and no other
        files = [v["id"] for v in graph["vertices"] if v["kind"] == "file"]
        self.assertEqual(files, ["file:s5/doc"])
        held = {peers[e["to"]] for e in graph["edges"] if e["kind"] == "holds"}
        self.assertEqual(len(held), 3)  # RULES: three copies, or two data units and one parity
        if self.modules.get("storage") != "in_memory":
            grew = {p for p in names if stored(p) > before[p]}
            self.assertEqual(held, grew)  # the holders it names are those whose disks grew

    def test_s3_the_cli_the_tuis_calls_and_the_mount_see_the_same_files(self) -> None:
        g = self.g
        data = payload(300_000, seed=3)
        g.put(data, "s3/by-cli")
        link = Link(g.dir / "state-default-guild", g.dir / "guildfs.ini")  # the CLI's backend
        listed = [e["path"] for e in link.call("ls", prefix="s3/").items]
        self.assertEqual(listed, ["s3/by-cli"])
        self.assertEqual(tui_get(link, "s3/by-cli", g.local("s3-tui-got")), data)
        mount = mounted(g, self)
        if mount is None:
            self.skipTest(f"the mount part: {NO_MOUNT}")
        self.assertEqual((mount / "s3" / "by-cli").read_bytes(), data)
        (mount / "s3" / "by-mount").write_bytes(data[:1000])
        self.assertEqual(g.get("s3/by-mount", state="s3-reader"), data[:1000])
        self.assertEqual(tui_get(link, "s3/by-mount", g.local("s3-tui-mount")), data[:1000])
        self.assertEqual(sorted(os.listdir(mount / "s3")), ["by-cli", "by-mount"])

    def test_s4_spark_counts_the_same_words_on_local_files_the_connector_and_the_mount(self) -> None:
        missing = no_spark()
        if missing:
            self.skipTest(missing)
        g = self.g
        text = words(S4_BYTES, seed=4)
        expected = sorted(f"{w}\t{n}" for w, n in Counter(text.decode().split()).items())
        local = g.local("s4/words.txt", text)
        g.put(text, "s4/words.txt")
        seconds = {"local": spark_submit(g, str(WORDCOUNT), local.as_uri(), (local.parent / "out").as_uri())}
        self.assertEqual(parts(local.parent / "out"), expected, "Spark on local files")
        seconds["connector"] = spark_submit(g, str(WORDCOUNT), "gfs:///s4/words.txt", "gfs:///s4/out-gfs")
        saved = [e["path"] for e in g.cli("ls", "s4/out-gfs/", state="s4-reader")]
        self.assertIn("s4/out-gfs/_SUCCESS", saved)
        got = [g.get(p, state="s4-reader").decode() for p in sorted(saved) if "/part-" in p]
        self.assertEqual(sorted("".join(got).splitlines()), expected, "Spark through the connector")
        mount = mounted(g, self, "s4")
        if mount is None:
            self.skipTest(f"the mount part: {NO_MOUNT}")
        through = mount / "s4"
        out = through / "out-mount"
        seconds["mount"] = spark_submit(g, str(WORDCOUNT), (through / "words.txt").as_uri(), out.as_uri())
        self.assertEqual(parts(out), expected, "Spark through the mount")
        sys.stderr.write(" ".join(f"{k} {s:.1f} s" for k, s in seconds.items()) + " ")

    def test_t3_a_stranger_is_refused_at_the_handshake(self) -> None:
        g = self.g
        port = g.shape.peers[0].port
        made_up = SESSION_MAGIC + bytes([SESSION_VERSION]) + payload(96, seed=31)
        forged_auth = payload(64, seed=32) + b"\x00"  # a signature by no key, no chain
        for case in (payload(64, seed=30), frame(payload(101, seed=33))):
            self.assertTrue(stranger(port, case)[1], f"junk {case[:8].hex()} kept open")
        got, closed = stranger(port, frame(made_up), frame(forged_auth), frame(b"\x07" * 40))
        self.assertTrue(closed, "a made-up hello kept its session")
        self.assertLessEqual(len(frames(got)), 2, "more than a hello and an auth came back")
        # a client of another seed has a key the guild never gave
        setup, state = g.dir / "t3-stranger.ini", g.dir / "t3-stranger"
        setup.write_text(ini({"identity": {"seed": 4242}, "modules": dict(self.modules)}))
        on = ("--setup", str(setup), "--state", str(state))
        self.addCleanup(g.raw, *on, "stop")
        g.raw(*on, "start")
        self.assertNotEqual(g.raw(*on, "ls").returncode, 0, "a stranger listed the guild")
        put = g.raw(*on, "put", str(g.local("t3-in", b"stranger")), "t3/stranger")
        self.assertNotEqual(put.returncode, 0, "a stranger wrote a file")
        self.assertEqual(g.cli("ls", "t3/"), [])
        self.assertTrue(g.all_reachable())

    def test_t3_units_on_disk_hold_no_plaintext(self) -> None:
        if self.modules.get("storage") == "in_memory":
            self.skipTest(NO_FILES)
        if self.modules.get("cipher", "plain") == "plain":
            self.skipTest("cipher = plain stores units in the clear by definition")
        g = self.g
        before = set(g.dir.glob("**/units/**/*"))
        marker = b"guildfs-t3-marker-0123456789"
        g.put(marker * 4000 + payload(50_000, seed=34), "t3/secret")
        added = [f for f in g.dir.glob("**/units/**/*") if f.is_file() and f not in before]
        self.assertTrue(added, "no unit file of t3/secret")
        for unit in added:
            self.assertNotIn(marker, unit.read_bytes(), unit)

    def test_v1_v3_versions_history_deletion_and_restore(self) -> None:
        g = self.g
        versions = [payload(1000 + i, seed=i) for i in range(3)]
        for v in versions:
            g.put(v, "v1/notes")
        self.assertEqual(len(g.cli("history", "v1/notes")), 3)
        self.assertEqual(g.get("v1/notes"), versions[-1])
        self.assertTrue(g.cli("rm", "v1/notes")["deleted"])
        self.assertEqual(g.cli("ls", "v1/"), [])
        g.cli("restore", "v1/notes")
        self.assertEqual(g.get("v1/notes", state="reader"), versions[-1])

    def test_v2_two_writers_at_once_both_keep_their_version(self) -> None:
        g = self.g
        mine = {w: payload(5000 + i, seed=200 + i) for i, w in enumerate(("w1", "w2"))}
        for w in mine:
            g.cli("ls", "v2/", state=w)  # each writer's backend runs before they write
        with ThreadPoolExecutor(2) as pool:
            list(pool.map(lambda w: g.put(mine[w], "v2/same", state=w), mine))
        history = g.cli("history", "v2/same", state="v2-reader")
        self.assertEqual(len(history), 2, history)
        self.assertIn(g.get("v2/same", state="v2-reader"), list(mine.values()))

    def test_v5_a_snapshot_keeps_deleted_files_readable(self) -> None:
        g = self.g
        files = {f"v5/{i}": payload(3000 + i, seed=300 + i) for i in range(3)}
        for path, data in files.items():
            g.put(data, path)
        self.assertEqual(g.cli("snapshot", "v5-snap", "v5/")["files"], len(files))
        for path in files:
            self.assertTrue(g.cli("rm", path)["deleted"])
        self.assertEqual(g.cli("ls", "v5/"), [])
        self.assertEqual(g.cli("snapshot", "v5-snap", "--restore")["restored"], len(files))
        for path, data in files.items():
            self.assertEqual(g.get(path, state="v5-reader"), data, path)


class Durable(unittest.TestCase):
    """properties that stop or wipe keepers, each on a guild of its own"""

    def setUp(self) -> None:
        if not built():
            self.skipTest(NOT_BUILT)
        self.modules = configuration()

    def guild(self, peers: list[Peer], **sections: Mapping[str, object]) -> Guild:
        setup: dict[str, Mapping[str, object]] = {**RULES, **sections, "modules": self.modules}
        return Guild(self, Shape(peers=peers, setup=setup))

    def test_d3_a_corrupted_unit_is_never_returned_and_is_made_whole_again(self) -> None:
        if self.modules.get("storage") == "in_memory":
            self.skipTest(NO_FILES)
        # each keeper scrubs its own units every second, so a test sees the damage found
        g = self.guild(keepers(regions=2), repair={**RULES["repair"], "scrub_seconds": 1})
        names = [p.name for p in g.shape.peers]
        before = {p: set(g.units(p)) for p in names}
        data = payload(MiB, seed=3)
        g.put(data, "d3/doc")
        added = {p: set(g.units(p)) - before[p] for p in names}
        holders = [p for p in names if added[p]]
        self.assertTrue(holders, "no keeper stored a unit file of d3/doc")
        # every holder's units but those the read needs at least
        whole: dict[Path, tuple[str, bytes]] = {}
        for p in holders[: tolerated(self.modules)]:
            for unit in added[p]:
                whole[unit] = (p, unit.read_bytes())
                flip(unit)
        self.assertEqual(g.get("d3/doc", state="d3-reader"), data)

        # a scrub finds each damaged unit and the repair stores it again from the others: in place
        # or, if the repairer suspected a holder just then, on another keeper, the file then
        # naming that one and the damaged copy no longer counting
        def repaired() -> bool:
            named = g.holders("d3/doc")
            return all(
                keeper not in named or (unit.is_file() and unit.read_bytes() == was)
                for unit, (keeper, was) in whole.items()
            )

        g.wait_until(repaired, "the damaged units to be whole again, or held elsewhere", timeout_s=120)
        g.wait_until(lambda: g.health("d3/") == {"d3/doc": "protected"}, "the file to be protected")
        self.assertEqual(g.get("d3/doc", state="d3-later"), data)
        moved = [k for unit, (k, was) in whole.items() if not unit.is_file() or unit.read_bytes() != was]
        print(
            f"d3: history {len(g.cli('history', 'd3/doc'))}, left damaged on {sorted(set(moved))}",
            file=sys.stderr,
        )

    def test_v3_v5_past_its_retention_a_deletion_frees_its_space_but_for_a_snapshots(self) -> None:
        if self.modules.get("storage") == "in_memory":
            self.skipTest("in_memory storage is empty after the restart that moves the clocks")
        g = self.guild(keepers(3))
        kept = {f"v5/{i}": payload(300_000 + i, seed=350 + i) for i in range(2)}
        gone = payload(900_000, seed=33)
        for path, data in kept.items():
            g.put(data, path)
        g.put(gone, "v3/doc")
        self.assertEqual(g.cli("snapshot", "v5-snap", "v5/")["files"], len(kept))
        full = g.stored_bytes()
        for path in [*kept, "v3/doc"]:
            self.assertTrue(g.cli("rm", path)["deleted"])
        time.sleep(SCANS_S)  # every keeper notes when it first saw the deletions
        self.assertEqual(g.stored_bytes(), full)  # within the retention nothing is freed
        # every machine's clock moves PURGE_AFTER_S ahead: past the retention and the purge window
        ahead = g.setup_with("ahead", machine={"clock_ahead_seconds": PURGE_AFTER_S})
        names = [p.name for p in g.shape.peers]
        for name in names:
            g.stop(name)
        for name in names:
            g.start_with(name, ahead)
        base, started = g.start_on(ahead, "", "v3-later")
        self.assertNotIn("error", started)
        g.wait_until(
            lambda: g.stored_bytes() <= full - len(gone),
            "the purge to free the deleted file's units",
            timeout_s=120,
        )
        # what the snapshot names is kept, and comes back; the other deletion cannot be undone
        self.assertGreaterEqual(g.stored_bytes(), sum(len(d) for d in kept.values()))
        restored = g.loads(g.raw(*base, "snapshot", "v5-snap", "--restore"))
        self.assertEqual(restored["restored"], len(kept))
        for path, data in kept.items():
            out = g.local(f"v5-out-{path[-1]}")
            self.assertEqual(g.raw(*base, "get", path, str(out)).returncode, 0, path)
            self.assertEqual(out.read_bytes(), data, path)
        self.assertNotEqual(g.raw(*base, "restore", "v3/doc").returncode, 0)

    def test_f1_f2_a_file_survives_a_lost_keeper_and_is_repaired(self) -> None:
        g = self.guild(keepers(regions=2))
        data = payload(2 * MiB, seed=1)
        g.put(data, "f1/doc")
        g.stop("k1")
        self.assertEqual(g.get("f1/doc", state="reader"), data)
        g.wait_until(
            lambda: g.health("f1/") == {"f1/doc": "protected"},
            "repair to bring the file back to its target",
            timeout_s=120,
        )
        self.assertEqual(g.get("f1/doc", state="later"), data)

    def test_f3_a_keeper_back_before_the_delay_causes_no_repair_and_is_used(self) -> None:
        if self.modules.get("storage") == "in_memory":
            self.skipTest("in_memory storage comes back empty after a restart")
        # two parity units: one lost holder leaves a margin, so the delay applies; with a single
        # one the file would be one failure from loss, and repair rightly does not wait
        spare = {**RULES["redundancy"], "erasure_parity": 2}
        g = self.guild(keepers(), repair=SLOW, redundancy=spare)
        data = payload(MiB, seed=33)
        g.put(data, "f3/doc")
        holders = g.holders("f3/doc")
        back = sorted(holders)[0]
        units = {p.name: len(g.units(p.name)) for p in g.shape.peers if p.name != back}
        g.stop(back)
        time.sleep(SCANS_S)
        g.restart(back)
        time.sleep(SCANS_S)
        self.assertEqual(g.holders("f3/doc", state="later"), holders)
        self.assertEqual({p: len(g.units(p)) for p in units}, units, "a unit moved")
        # the others it may lose, so the read needs the keeper that came back
        for p in sorted(holders - {back})[:2]:
            g.stop(p)
        self.assertEqual(g.get("f3/doc", state="reader"), data)

    def test_f4_an_owner_leaving_with_all_their_machines_loses_no_archive_file(self) -> None:
        if self.modules.get("placement") == "round_robin":
            self.skipTest("round_robin, the baseline, places without regard to owners")
        owners = (0, 0, 1, 1, 2)
        g = self.guild([Peer(f"k{i + 1}", owner=o) for i, o in enumerate(owners)], repair=SLOW)
        files = {f"f4/{i}": payload(200_000 + i, seed=400 + i) for i in range(4)}
        for path, data in files.items():
            g.put(data, path)
        g.stop("k1")
        g.stop("k2")
        for path, data in files.items():
            self.assertEqual(g.get(path, state="reader"), data, path)

    def test_f5_f6_critical_needs_its_target_and_swarm_reads_while_a_holder_lives(self) -> None:
        redundancy: dict[str, object] = {"archive_replicas": 3, "critical_replicas": 4}
        redundancy |= {"erasure_data": 2, "erasure_parity": 2}
        g = self.guild(keepers(regions=KEEPERS), redundancy=redundancy, repair=SLOW)
        first, second = payload(100_000, seed=50), payload(100_000, seed=51)
        g.put(first, "f5/doc", "critical")
        swarm = payload(300_000, seed=6)
        g.put(swarm, "f6/doc", "swarm")
        self.assertEqual(g.health("f6/"), {"f6/doc": "swarm"})
        down = sorted({p.name for p in g.shape.peers} - g.holders("f6/doc"))[:2]
        for p in down:
            g.stop(p)
        self.assertEqual(g.get("f6/doc", state="reader"), swarm)
        # three keepers up, four needed: a Critical write fails and leaves nothing
        g.error("put", str(g.local("f5-second", second)), "f5/doc", "--class", "critical")
        g.error("put", str(g.local("f5-new", second)), "f5/new", "--class", "critical")
        self.assertEqual([e["path"] for e in g.cli("ls", "f5/")], ["f5/doc"])
        self.assertEqual(len(g.cli("history", "f5/doc")), 1)
        self.assertEqual(g.get("f5/doc", state="reader"), first)
        for p in down:
            g.start(p)
        g.wait_until(g.all_reachable, "the stopped keepers to answer again")
        g.put(second, "f5/doc", "critical")
        self.assertEqual(len(g.cli("history", "f5/doc")), 2)
        self.assertEqual(g.get("f5/doc", state="later"), second)

    def test_d2_a_file_larger_than_the_memory_it_may_take_is_written_and_read(self) -> None:
        # a machine may have less memory than a file: D2_SEGMENTS segments and a byte, one copy
        # (Default class), written by one backend and read by another, each of which must stay
        # under MEM_LIMIT, below the file's size
        peers = keepers(3)
        for p in peers:
            p.capacity = D2_SEGMENTS * SEGMENT  # room for the one copy on any of them
        g = self.guild(peers)
        size = D2_SEGMENTS * SEGMENT + 1
        data = payload(size, seed=2)
        g.put(data, "d2/big", "swarm", state="d2-writer")
        self.assertEqual(g.get("d2/big", state="d2-reader"), data)
        border = g.get_range("d2/big", SEGMENT - 10, 11, state="d2-reader")
        self.assertEqual(border, data[SEGMENT - 10 : SEGMENT + 1])
        self.assertEqual(g.get_range("d2/big", size - 5, 5, state="d2-reader"), data[-5:])
        peaks = {s: os_support.peak_memory(g.backend_pid(s)) for s in ("d2-writer", "d2-reader")}
        print(f"d2: file {size >> 20} MiB, peak memory {peaks}", file=sys.stderr)
        if None in peaks.values():
            self.skipTest("no peak memory of a process on this system")
        for state, peak in peaks.items():
            self.assertLess(peak or 0, MEM_LIMIT, state)
        self.assertGreater(size, MEM_LIMIT)

    def test_f7_a_writer_killed_mid_put_leaves_the_previous_version(self) -> None:
        if self.modules.get("storage") == "in_memory":
            self.skipTest("in_memory storage shows no unit file to time the kill by")
        g = self.guild(keepers(3))
        old = payload(100_000, seed=70)
        g.put(old, "f7/doc", state="f7-writer")
        pid = g.backend_pid("f7-writer")
        # two whole segments and more: under fixed chunking too, a segment is still to store when
        # the first one's units land, however long the kill takes (a process tree on Windows)
        big = str(g.local("f7-big", payload(2 * SEGMENT + MiB, seed=71)))
        before = g.stored_bytes()
        with ThreadPoolExecutor(1) as pool:
            put = pool.submit(g.run, "put", big, "f7/doc", state="f7-writer")
            # part way: once the first units land, or a second in when no unit is a file
            on_disk = self.modules.get("storage") != "in_memory"
            start = time.monotonic()
            while not put.done() and time.monotonic() - start < (60 if on_disk else 1):
                if on_disk and g.stored_bytes() > before:
                    break
                time.sleep(0.02)
            os_support.kill_tree(pid)
            done = put.result()
        self.assertNotEqual(done.returncode, 0, "the put ended before the kill: " + done.stdout)
        self.assertEqual(g.get("f7/doc", state="f7-reader"), old)
        self.assertEqual(len(g.cli("history", "f7/doc", state="f7-reader")), 1)

    def test_n4_frozen_holders_are_routed_around_within_a_calls_deadline(self) -> None:
        if sys.platform == "win32":
            self.skipTest("a process is frozen with SIGSTOP, which Windows has not")
        g = self.guild(keepers(), repair=SLOW)
        data = payload(MiB, seed=44)
        g.put(data, "n4/doc")
        g.cli("ls", state="n4-reader")  # the reader's backend runs, so only the read is timed
        # as many holders as a read may lose: the read must use what is left
        for p in sorted(g.holders("n4/doc"))[: tolerated(self.modules)]:
            g.freeze(p)
        start = time.monotonic()
        self.assertEqual(g.get("n4/doc", state="n4-reader"), data)
        took = time.monotonic() - start
        # two silent holders cost 24 s on 2026-11-24, one deadline each; 13 s on 2026-11-25
        frozen = tolerated(self.modules)
        self.assertLess(took, CALL_DEADLINE_S, f"{took:.1f} s with {frozen} holders frozen")

    def test_p4_a_member_with_other_settings_is_told_of_and_harms_no_file(self) -> None:
        # k5 restarts with another cipher and one copy per Archive unit: the others say so where
        # they read its member record, and their files must stay readable
        g = self.guild(keepers())
        files = {f"p4/{i}": payload(100_000 + i, seed=480 + i) for i in range(4)}
        for path, data in files.items():
            g.put(data, path)
        cipher = "xchacha" if self.modules.get("cipher", "plain") == "plain" else "plain"
        modules: dict[str, object] = {**self.modules, "cipher": cipher}
        odd: dict[str, dict[str, object]] = {**RULES, "modules": modules}
        odd["redundancy"] = {**RULES["redundancy"], "archive_replicas": 1}
        setup = g.dir / "p4-odd.ini"
        setup.write_text(ini(odd))
        g.stop("k5")
        k5 = g.start_with("k5", setup)
        g.wait_until(g.all_reachable, "k5 to answer again")
        time.sleep(2 * SCANS_S)  # k5's repair scans run with its own settings
        print(f"p4: k5 with cipher {cipher} is still up: {k5.poll() is None}", file=sys.stderr)
        files["p4/later"] = payload(100_000, seed=489)
        g.put(files["p4/later"], "p4/later")
        for path, data in files.items():
            self.assertEqual(g.get(path, state="p4-reader"), data, path)
        if self.modules.get("discovery") == "static_address_book":
            return  # no member records: nothing tells a member what the others run with
        g.wait_until(
            lambda: any("runs with other settings" in g.said(k) for k in ("k1", "k2", "k3", "k4")),
            "a keeper to say that k5 runs with other settings",
        )

    def test_f8_a_keeper_that_lost_its_disk_is_filled_again(self) -> None:
        if self.modules.get("storage") == "in_memory":
            self.skipTest(NO_FILES)
        # three keepers, three units a segment: only the wiped keeper can bring it back to target
        g = self.guild(keepers(3))
        data = payload(MiB, seed=8)
        g.put(data, "f8/doc")
        held = len(g.units("k1"))
        self.assertGreater(held, 0)
        g.stop("k1")
        shutil.rmtree(g.dir / "k1")
        g.restart("k1")
        g.wait_until(lambda: len(g.units("k1")) >= held, "k1 to hold its units again", 60)
        g.stop("k2")
        self.assertEqual(g.get("f8/doc", state="reader"), data)


def keyed_shape(modules: dict[str, str]) -> Shape:
    users = [("alice", "approver"), ("bob", "approver"), ("carol", "user")]
    users += [("dave", "user"), ("mia", "member")]
    redundancy = {**RULES["redundancy"], "critical_replicas": 3}
    setup: dict[str, Mapping[str, object]] = {"redundancy": redundancy, "modules": modules}
    setup["repair"] = RULES["repair"]
    return Shape(peers=keepers(regions=KEEPERS), users=users, keyed=True, setup=setup)


class Keyed(unittest.TestCase):
    """properties of members and keys, on one guild with a root key"""

    g: Guild
    reason = ""

    @classmethod
    def setUpClass(cls) -> None:
        modules = configuration()
        cls.reason = NOT_BUILT if not built() else ""
        cls.reason = NO_KEYS if modules.get("identity") == "flat_acl" else cls.reason
        if not cls.reason:
            cls.g = shared_guild(cls, keyed_shape(modules))

    def setUp(self) -> None:
        if self.reason:
            self.skipTest(self.reason)

    def test_t1_a_user_reads_and_writes_and_cannot_invite(self) -> None:
        g = self.g
        data = payload(20_000, seed=71)
        g.put(data, "t1/notes", member="carol", state="carol")
        self.assertEqual(g.get("t1/notes", member="carol", state="carol"), data)
        self.assertEqual(g.get("t1/notes", member="bob", state="bob"), data)
        by_user = ("invite", str(g.identity("eve")), "--by", str(g.identity("carol")))
        refused = g.raw(*by_user, "--role", "user")
        self.assertNotEqual(refused.returncode, 0)
        self.assertIn("no right to invite", refused.stdout)

    def test_t2_a_revoked_member_is_refused_and_what_it_wrote_stays(self) -> None:
        g = self.g
        g.put(b"from dave", "t2/plan", member="dave", state="dave")
        self.assertEqual(g.cli("revoke", "dave")["revoked"], "dave")
        g.wait_until(
            lambda: g.run("ls", member="dave", state="dave-later").returncode != 0,
            "every keeper to refuse dave",
        )
        self.assertIn("revoked", g.error("ls", member="dave", state="dave-later"))
        again = str(g.local("t2-again", b"again"))
        self.assertIn("revoked", g.error("put", again, "t2/plan", member="dave", state="dave"))
        # what dave wrote before stays: revoking a member loses no file
        self.assertEqual(g.get("t2/plan", member="bob", state="bob"), b"from dave")

    def test_t4_a_keeper_with_another_keepers_name_is_refused(self) -> None:
        # a genuine keeper key of the guild, whose own guild.toml says it is k3
        g = self.g
        mine = g.invite("k3x", "keeper")
        toml = g.dir / "t4-guild.toml"
        toml.write_text((g.dir / "guild.toml").read_text().replace(g.keys["k3"], mine))
        sections = {s: dict(v) for s, v in g.shape.setup.items()}
        sections["machine"] = {"guild": toml}
        setup = g.dir / "t4.ini"
        setup.write_text(ini(sections))
        g.stop("k3")
        self.addCleanup(g.restart, "k3")
        impostor = g.start_with("k3", setup, g.identity("k3x"), data="k3-impostor")
        self.addCleanup(g.stop, "k3")

        def reachable() -> bool:
            status = g.answer("status", state="t4")
            return any(p["name"] == "k3" and p["reachable"] for p in status or [])

        g.wait_until(lambda: not reachable(), "the guild to refuse the impostor", 40)
        files = {f"t4/{i}": payload(20_000 + i, seed=440 + i) for i in range(6)}
        for path, data in files.items():
            g.put(data, path, state="t4")
        for path, data in files.items():
            self.assertNotIn("k3", g.holders(path, state="t4"), path)
            self.assertEqual(g.get(path, member="carol", state="carol"), data, path)
        self.assertEqual([f for f in (g.dir / "k3-impostor").glob("**/units/**/*")], [])
        self.assertFalse(reachable(), f"impostor accepted; it exited with {impostor.poll()}")

    def test_t5_a_user_invited_by_a_member_reads_and_writes(self) -> None:
        g = self.g
        g.add_user("nina", "user", by="mia")
        data = payload(30_000, seed=75)
        g.put(data, "t5/from-nina", member="nina", state="nina")
        self.assertEqual(g.get("t5/from-nina", member="carol", state="carol"), data)
        self.assertEqual(g.get("t5/from-nina", member="nina", state="nina"), data)

    def test_v4_deleting_a_critical_file_needs_its_approvers(self) -> None:
        g = self.g
        will = payload(40_000, seed=74)
        g.put(will, "v4/will", "critical", member="carol", state="carol")
        self.assertIn("only an approver", g.error("rm", "v4/will", member="carol", state="carol"))
        first = g.cli("rm", "v4/will", member="alice", state="alice")
        self.assertEqual((first["deleted"], first["approvals"], first["required"]), (False, 1, 2))
        self.assertEqual(g.get("v4/will", member="carol", state="carol"), will)
        self.assertTrue(g.cli("rm", "v4/will", member="bob", state="bob")["deleted"])


class Chartered(unittest.TestCase):
    """properties of a guild with a charter: three founders, who seal its rules"""

    g: Guild
    reason = ""

    @classmethod
    def setUpClass(cls) -> None:
        modules = configuration()
        cls.reason = NOT_BUILT if not built() else ""
        cls.reason = NO_KEYS if modules.get("identity") == "flat_acl" else cls.reason
        if not cls.reason:
            shape = keyed_shape(modules)
            shape.founders = 3
            cls.g = shared_guild(cls, shape)

    def setUp(self) -> None:
        if self.reason:
            self.skipTest(self.reason)

    def test_t6_a_keeper_retired_from_a_time_ahead_is_emptied_while_it_serves(self) -> None:
        g = self.g
        files = {f"t6/{i}": payload(50_000 + i, seed=760 + i) for i in range(4)}
        for path, data in files.items():
            g.put(data, path)
        target = {path: len(g.holders(path)) for path in files}
        names = [p.name for p in g.shape.peers]
        leaving = max(names, key=lambda k: sum(k in g.holders(path) for path in files))
        self.assertEqual(g.cli("revoke", leaving, "--at", "+1h")["revoked"], leaving)
        g.wait_until(
            lambda: not any(leaving in g.holders(path) for path in files),
            f"the files to leave {leaving}",
            timeout_s=120,
        )
        self.assertTrue({p["name"]: p["reachable"] for p in g.cli("status")}[leaving])
        for path, data in files.items():
            self.assertEqual(len(g.holders(path)), target[path], path)
            self.assertEqual(g.get(path, member="bob", state="bob"), data, path)
        g.put(b"after", "t6/after")
        self.assertNotIn(leaving, g.holders("t6/after"))

    def test_t7_only_a_quorum_of_founders_seals_or_changes_the_charter(self) -> None:
        g = self.g
        sealed = (g.dir / "guild.toml").read_text()
        # one seal of the two it needs, then a rule changed after the founders sealed
        (g.dir / "t7-one.toml").write_text(sealed[: sealed.rindex("[[seal]]")])
        _, said = g.start_on(g.setup_with("t7-one", g.dir / "t7-one.toml"), "alice", "t7-one")
        self.assertIn("charter 1 is sealed by 1 of the 2 founders it needs", said["error"])
        self.assertIn("critical_replicas = 3", sealed)
        (g.dir / "t7-edited.toml").write_text(
            sealed.replace("critical_replicas = 3", "critical_replicas = 2")
        )
        fewer = {**dict(g.shape.setup["redundancy"]), "critical_replicas": 2}
        edited = g.setup_with("t7-edited", g.dir / "t7-edited.toml", redundancy=fewer)
        _, said = g.start_on(edited, "alice", "t7-edited")
        self.assertIn("charter 1 is sealed by 0 of the 2 founders it needs", said["error"])
        # the next charter: refused with one founder's seal, taken with two, and never left again
        second = g.dir / "t7-second.toml"
        second.write_text(g.guild_toml(2, critical_replicas=2))
        g.seal("founder2", second)
        setup = g.setup_with("t7-second", second, redundancy=fewer)
        # (a setup that still asks for charter 1's three copies is refused with charter 2)
        _, said = g.start_on(g.setup_with("t7-stale", second), "carol", "t7-stale")
        self.assertIn("charter 2 rules [redundancy] replicas otherwise", said["error"])
        first, started = g.start_on(g.dir / "guildfs.ini", "bob", "t7-bob")
        self.assertNotIn("error", started)
        self.assertEqual(g.raw(*first, "stop").returncode, 0)
        _, said = g.start_on(setup, "bob", "t7-bob")
        self.assertIn("charter 2 is sealed by 1 of the 2 founders it needs", said["error"])
        g.seal("founder3", second)
        base, started = g.start_on(setup, "bob", "t7-bob")
        self.assertNotIn("error", started)
        data = payload(10_000, seed=77)
        g.put(data, "t7/doc")
        got = g.raw(*base, "get", "t7/doc", str(g.local("t7-out")))
        self.assertEqual(got.returncode, 0, got.stdout)
        self.assertEqual(g.local("t7-out").read_bytes(), data)
        self.assertEqual(g.raw(*base, "stop").returncode, 0)
        _, said = g.start_on(g.dir / "guildfs.ini", "bob", "t7-bob")
        self.assertIn("charter 1 is older than the charter 2 this member accepted", said["error"])

    def test_t8_any_founder_revokes_a_member_another_invited_and_its_file_stays(self) -> None:
        g = self.g
        g.add_user("omar", "user", by="founder2")
        g.put(b"from omar", "t8/plan", member="omar", state="omar")
        self.assertEqual(g.cli("revoke", "omar", member="founder3", state="f3"), {"revoked": "omar"})
        g.wait_until(
            lambda: g.run("ls", member="omar", state="omar-later").returncode != 0,
            "every keeper to refuse omar",
        )
        self.assertIn("revoked", g.error("ls", member="omar", state="omar-later"))
        self.assertEqual(g.get("t8/plan", member="carol", state="carol"), b"from omar")
        self.assertIn("only a founder", g.error("revoke", "carol", member="alice", state="alice"))


if __name__ == "__main__":
    unittest.main()
