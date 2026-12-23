"""the improvement loop's use cases on a guild spread over the machines of one LAN. Here each
machine is a network namespace on one bridge, its link limited to --rate by netem; with --hosts
they are a cluster's machines, each reached through --reach (Slurm's srun inside an allocation).
A machine runs its peers and the clients that use them, and whatever is done on a machine is done
by a worker started there, so both kinds of machine run the same code. Every answer is checked
against what was written. One JSON document gives each use case's times, the processor time the
backends took and the bytes the machines sent.
Unprivileged; scratch data on /dev/shm here (5 GB at most), under --scratch on a cluster's machines.

usage: python -m tools.eval.lan --guildfsd build/gcc/deploy/native/guildfsd [--rate 1gbit]
       [--nodes 8] [--peers 8] [--only write read ...] [--perf write] [--out FILE]
       python3 -m tools.eval.lan --guildfsd ./guildfsd --hosts $(scontrol show hostnames) --peers 12
"""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import json
import os
import random
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "cli"))
from guildfs.local import Backend  # noqa: E402 (the command's own client, found through cli/)

MiB = 1 << 20
# the large files' size, and each client's file when several write at once; smaller where a
# cluster's limits ask for it
BIG = int(os.environ.get("GFS_LAN_BIG_MIB", "256")) * MiB
SHARED = int(os.environ.get("GFS_LAN_SHARED_MIB", "128")) * MiB
CLIENTS = 4
RUNS = 3
RANGES = 64
RANGE_BYTES = 4 * MiB
SMALL_FILES = 1000
SMALL_BYTES = 8 * 1024
SMALL_READS = 50
META_OPS = 20
REPAIR_DELAY_S = 2
IDLE_S = 10
WAIT_S = 300
TAIL_SAMPLES = 20  # the fewest samples a 95th percentile is given for
PERF = "/usr/lib/linux-tools/5.15.0-204-generic/perf"
SRUN = "srun --nodelist={node} --nodes=1 --ntasks=1 --overlap"
CASES = (
    "write",
    "read",
    "ranges",
    "many",
    "small",
    "meta",
    "classes",
    "idle",
    "degraded",
    "repair",
    "second",
)
Row = dict[str, Any]


# ---- the worker: one operation on the machine it is started on, most of them on a client's backend


def source(path: Path, size: int, seed: int) -> str:
    """`size` bytes that depend only on `seed`, written to `path`; their SHA-256"""
    rng, h = random.Random(seed), hashlib.sha256()
    with path.open("wb") as f:
        for at in range(0, size, 32 * MiB):
            chunk = rng.randbytes(min(32 * MiB, size - at))
            h.update(chunk)
            f.write(chunk)
    return h.hexdigest()


def sha(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while chunk := f.read(8 * MiB):
            h.update(chunk)
    return h.hexdigest()


def small_names() -> list[str]:
    return [f"f{i:04}" for i in range(SMALL_FILES)]


def _small_make(job: Row) -> Row:
    """the folder of small files, the same on whichever machine makes it"""
    rng, folder = random.Random(job["seed"]), Path(job["folder"])
    folder.mkdir(exist_ok=True)
    for name in small_names():
        (folder / name).write_bytes(rng.randbytes(SMALL_BYTES))
    return {}


def _prepare(job: Row) -> Row:
    Path(job["scratch"]).mkdir(parents=True, exist_ok=True)
    return {}


def _sync(job: Row) -> Row:
    """the guildfs command's sync of a folder, timed"""
    argv = [sys.executable, "-m", "guildfs", "--setup", job["setup"], "--state", job["state"]]
    argv += ["sync", job["folder"], job["prefix"], "--class", "archive", "--json"]
    start = time.monotonic()
    subprocess.run(argv, check=True, stdout=subprocess.DEVNULL)
    return {"s": time.monotonic() - start}


def _backends(scratch: str) -> Iterator[tuple[str, int]]:
    """the name and process of each backend of this run on this machine: a peer's name, or the
    name of a client's state folder"""
    for cmdline in [Path("/proc", d, "cmdline") for d in os.listdir("/proc") if d.isdigit()]:
        with contextlib.suppress(OSError, ValueError):
            words = cmdline.read_bytes().decode(errors="replace").split("\0")
            if words[0].endswith("guildfsd") and any(w.startswith(scratch) for w in words):
                peer = words[words.index("serve") + 1]
                yield peer or Path(words[words.index("--state") + 1]).name, int(cmdline.parent.name)


def _usage(job: Row) -> Row:
    """what this machine's backends used so far: processor seconds by name, the bytes its links
    sent, the bytes each of its peers stores"""
    cpu, pids = {}, {}
    for name, pid in _backends(job["scratch"]):
        with contextlib.suppress(OSError):
            fields = Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()
            cpu[name] = (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")
            pids[name] = pid
    links = [d for d in Path("/sys/class/net").iterdir() if d.name != "lo"]
    stored = {
        d.name: sum(f.stat().st_size for f in d.rglob("*") if f.is_file())
        for d in Path(job["scratch"]).glob("p[0-9]*")
        if d.is_dir() and not d.name.endswith("-state")
    }
    sent = sum(int((d / "statistics" / "tx_bytes").read_text()) for d in links)
    return {"cpu": cpu, "pids": pids, "sent": sent, "stored": stored}


def _kill(job: Row) -> Row:
    """ends the backends named, or with `clean` every one of this run and its scratch folder"""
    for name, pid in _backends(job["scratch"]):
        if job["op"] == "clean" or name in job["names"]:
            with contextlib.suppress(OSError):
                os.kill(pid, signal.SIGKILL)
    if job["op"] == "clean":
        shutil.rmtree(job["scratch"], ignore_errors=True)
    return {}


def _ranges(b: Backend, job: Row) -> Row:
    """random ranges of a file, each compared with the same bytes of its source"""
    rng = random.Random(job["seed"])
    size = Path(job["source"]).stat().st_size
    times, wrong = [], 0
    with Path(job["source"]).open("rb") as f:
        for _ in range(job["count"]):
            offset = rng.randrange(0, size - job["length"])
            got = bytearray()
            start = time.monotonic()
            b.request_into(got.extend, path=job["path"], offset=offset, length=job["length"])
            times.append(time.monotonic() - start)
            f.seek(offset)
            wrong += bytes(got) != f.read(job["length"])
    return {"times": times, "wrong": wrong}


def _small_reads(b: Backend, job: Row) -> Row:
    """whole reads of small files, each compared with its source"""
    times, wrong = [], 0
    for name in job["names"]:
        got = bytearray()
        start = time.monotonic()
        b.request_into(got.extend, path=f"{job['prefix']}{name}", offset=0)
        times.append(time.monotonic() - start)
        wrong += bytes(got) != (Path(job["folder"]) / name).read_bytes()
    return {"times": times, "wrong": wrong}


def _timed(b: Backend, op: str, fields: Row) -> float:
    """the seconds one request of the local interface takes"""
    start = time.monotonic()
    b.request(op, **fields)
    return time.monotonic() - start


def _transfer(b: Backend, job: Row) -> Row:
    """a put, whose source is dropped once sent, or a get, whose copy is hashed then dropped"""
    local = Path(job["local"])
    if job["op"] == "put":
        b.put(local, job["path"], job["class"])
    else:
        b.get(job["path"], local)
    return {"local": str(local)}


LOCAL: dict[str, Callable[[Row], Row]] = {
    "prepare": _prepare,
    "make": lambda job: {"sha": source(Path(job["local"]), job["size"], job["seed"])},
    "small_make": _small_make,
    "sync": _sync,
    "usage": _usage,
    "kill": _kill,
    "clean": _kill,
}
ASKED: dict[str, Callable[[Backend, Row], Row]] = {
    "put": _transfer,
    "get": _transfer,
    "ls": lambda b, job: {"entries": b.ls(job["prefix"])},
    "ranges": _ranges,
    "small_reads": _small_reads,
    "status": lambda b, _: {"peers": b.request("status").items},
    "ops": lambda b, job: {"times": [_timed(b, op, fields) for op, fields in job["ops"]]},
}


def work(job: Row) -> Row:
    """what `--job` runs. A job on a backend waits for `at` on the wall clock, which machines
    share, so jobs start together; it gives its start and end on that clock and its length `s`."""
    if job["op"] in LOCAL:
        return LOCAL[job["op"]](job)
    with Backend(Path(job["state"])) as b:
        time.sleep(max(0.0, job.get("at", 0.0) - time.time()))
        start, clock = time.time(), time.monotonic()
        out = ASKED[job["op"]](b, job)
        s = time.monotonic() - clock
    if "local" in out:
        out["sha"] = sha(Path(out["local"])) if job["op"] == "get" else ""
        Path(out["local"]).unlink()
    return out | {"start": start, "end": start + s, "s": s}


# ---- the machines and the guild on them


class Lan:
    """peer p<i> on machine (i - 1) mod machines, and a client backend c<j> on machine j for the
    first CLIENTS machines. `shared` is a folder every machine sees, for the guild's files and the
    logs; `scratch` is a path on each machine, for its data (here they are one folder)."""

    def __init__(self, args: argparse.Namespace) -> None:
        self.cluster = bool(args.hosts)
        self.nodes: list[str] = args.hosts or [f"n{i + 1}" for i in range(args.nodes)]
        self.peers = [f"p{i + 1}" for i in range(args.peers)]
        run = f"gfs-lan-{os.getpid()}"
        if self.cluster:
            self.shared = Path(args.shared or Path.home() / "guildfs-run" / run)
            self.shared.mkdir(parents=True, exist_ok=True)
            self.scratch = Path(args.scratch or f"/tmp/{run}")
        else:
            self.shared = self.scratch = Path(tempfile.mkdtemp(prefix="gfs-lan.", dir="/dev/shm"))
            self._network(args.rate)
        self.reach = args.reach.split() if self.cluster else ["ip", "netns", "exec", "{node}"]
        self.port = args.port
        self.guildfsd = str(Path(args.guildfsd).resolve())
        self.env = {**os.environ, "PYTHONPATH": str(ROOT / "cli"), "GUILDFSD": self.guildfsd}
        self.served: list[subprocess.Popen[bytes]] = []
        self._guild()

    def _sh(self, *argv: str) -> None:
        subprocess.run(argv, check=True)

    def _network(self, rate: str) -> None:
        self._sh("mount", "-t", "tmpfs", "none", "/run")
        os.mkdir("/run/netns")
        self._sh("ip", "netns", "add", "net")
        self._sh("ip", "-n", "net", "link", "add", "name", "lan0", "type", "bridge")
        self._sh("ip", "-n", "net", "link", "set", "lan0", "up")
        for i, ns in enumerate(self.nodes):
            self._sh("ip", "netns", "add", ns)
            self._sh("ip", "-n", ns, "link", "set", "lo", "up")
            self._sh("ip", "link", "add", f"v{i}", "type", "veth", "peer", "name", "eth0", "netns", ns)
            self._sh("ip", "link", "set", f"v{i}", "netns", "net")
            self._sh("ip", "-n", "net", "link", "set", f"v{i}", "master", "lan0")
            self._sh("ip", "-n", "net", "link", "set", f"v{i}", "up")
            self._sh("ip", "-n", ns, "addr", "add", f"{self.address(ns)}/24", "dev", "eth0")
            self._sh("ip", "-n", ns, "link", "set", "eth0", "up")
            if rate != "none":
                shape = ("netem", "delay", "0.1ms", "rate", rate)
                self._sh("ip", "netns", "exec", ns, "tc", "qdisc", "add", "dev", "eth0", "root", *shape)

    def address(self, node: str) -> str:
        return node if self.cluster else f"10.8.0.{10 + int(node[1:])}"

    def node_of(self, name: str) -> str:
        """the machine of a peer p<i> or of a client c<j>"""
        return self.nodes[(int(name[1:]) - 1) % len(self.nodes)]

    def on(self, node: str) -> list[str]:
        return [word.format(node=node) for word in self.reach]

    def _guild(self) -> None:
        ini = "[identity]\nseed = 7\n[repair]\nscan_seconds = 1\n"
        ini += f"archive_delay_seconds = {REPAIR_DELAY_S}\ncritical_delay_seconds = {REPAIR_DELAY_S}\n"
        (self.shared / "guildfs.ini").write_text(ini + os.environ.get("GFS_LAN_INI", ""))
        toml = ""
        for i, p in enumerate(self.peers):
            node = self.node_of(p)
            toml += f'[[peer]]\nname = "{p}"\nhost = "{self.address(node)}"\nport = {self.port + i}\n'
            toml += f"region = {self.nodes.index(node)}\nowner = {i}\ncapacity = {4 << 30}\n"
            toml += "keeper = true\n"
        (self.shared / "guild.toml").write_text(toml)
        self.each(op="prepare")
        clients = [f"c{j + 1}" for j in range(CLIENTS)]
        for name in [*self.peers, *clients]:
            self.serve(name)
        self.wait(self.reachable, "the peers and the clients")

    def serve(self, name: str) -> None:
        """a peer's backend, or a client's, in the foreground of a step on its machine"""
        argv = [self.guildfsd, "--setup", str(self.shared / "guildfs.ini")]
        if name.startswith("p"):
            argv += ["--data", str(self.scratch / name), "--state", str(self.scratch / f"{name}-state")]
            argv += ["serve", name]
        else:
            argv += ["--state", str(self.scratch / name), "serve"]
        with (self.shared / f"{name}.log").open("ab") as log:
            step = subprocess.Popen([*self.on(self.node_of(name)), *argv], stdout=log, stderr=log)
        self.served.append(step)

    def reachable(self) -> bool:
        """whether every client's backend answers and sees every peer"""
        with contextlib.suppress(RuntimeError):
            return all(
                all(p["reachable"] for p in self.do(f"c{j + 1}", op="status")["peers"])
                for j in range(CLIENTS)
            )
        return False

    def start(self, node: str, job: Row) -> subprocess.Popen[str]:
        job |= {"scratch": str(self.scratch), "setup": str(self.shared / "guildfs.ini")}
        argv = [sys.executable, "-m", "tools.eval.lan", "--job", json.dumps(job)]
        return subprocess.Popen(
            [*self.on(node), *argv], cwd=ROOT, env=self.env, stdout=subprocess.PIPE, text=True
        )

    def finish(self, running: list[subprocess.Popen[str]]) -> list[Row]:
        out = []
        for r in running:
            text, _ = r.communicate()
            if r.returncode != 0:
                raise RuntimeError(f"a job failed: {r.args!r}")
            out.append(json.loads(text))
        return out

    def do(self, client: str, **job: Any) -> Row:
        return self.together([(client, job)])[0]

    def together(self, jobs: list[tuple[str, Row]]) -> list[Row]:
        """the jobs started at one instant, each by its own client on its machine"""
        at = time.time() + (1.0 if len(jobs) > 1 else 0.0)
        return self.finish([
            self.start(self.node_of(c), job | {"at": at, "state": str(self.scratch / c)})
            for c, job in jobs
        ])  # fmt: skip

    def each(self, **job: Any) -> list[Row]:
        """a job that asks no backend, on every machine at once"""
        return self.finish([self.start(node, dict(job)) for node in self.nodes])

    def wait(self, done: Callable[[], bool], what: str) -> float:
        start = time.monotonic()
        while not done():
            if time.monotonic() - start > WAIT_S:
                raise RuntimeError(f"timed out waiting for {what}")
            time.sleep(0.25)
        return time.monotonic() - start

    def usage(self) -> Row:
        """what the backends used so far, over every machine: processor seconds and processes by
        name, bytes sent, bytes stored by peer"""
        out: Row = {"cpu": {}, "pids": {}, "sent": 0, "stored": {}}
        for row in self.each(op="usage"):
            out["sent"] += row["sent"]
            for key in ("cpu", "pids", "stored"):
                out[key] |= row[key]
        return out

    def kill(self, *peers: str) -> None:
        for p in peers:
            self.finish([self.start(self.node_of(p), {"op": "kill", "names": [p]})])

    def close(self, logs: str) -> None:
        if logs:
            for log in self.shared.glob("*.log"):
                shutil.copy(log, logs)
        with contextlib.suppress(RuntimeError):
            self.each(op="clean")
        for step in self.served:
            step.kill()
        if not self.cluster:
            shutil.rmtree(self.shared, ignore_errors=True)


# ---- the use cases


class Loop:
    def __init__(self, lan: Lan, perf: list[str]) -> None:
        self.lan = lan
        self.perf = perf
        self.rows: dict[str, Row] = {}
        self.runs: dict[str, int] = {}
        self.written: dict[str, str] = {}  # path -> sha256 of what was put there
        self.seed = 0

    def path(self, name: str) -> str:
        """a file of that name in a machine's scratch folder"""
        return str(self.lan.scratch / name)

    def put(self, client: str, path: str, size: int, kind: str = "archive") -> tuple[str, Row]:
        """a job that puts a new source of `size` bytes at `path`, made on the client's machine"""
        self.seed += 1
        local = self.path(f"src-{client}")
        self.written[path] = self.lan.do(client, op="make", local=local, size=size, seed=self.seed)["sha"]
        return client, {"op": "put", "local": local, "path": path, "class": kind}

    def get(self, client: str, path: str) -> tuple[str, Row]:
        return client, {"op": "get", "path": path, "local": self.path(f"out-{client}")}

    def same(self, job: Row, path: str, when: str) -> None:
        self.check(job["sha"] == self.written[path], f"{path} read back differs {when}")

    @contextlib.contextmanager
    def measured(self, case: str, plain_bytes: int) -> Iterator[Row]:
        """a use case's row, with what it cost: processor seconds per GiB of plain bytes for the
        clients and for the peers, and the bytes sent on the LAN per plain byte"""
        row: Row = {}
        before = self.lan.usage()
        profile = self._profile(case, before["pids"]) if case in self.perf else None
        try:
            yield row
        finally:
            if profile:
                profile.send_signal(signal.SIGINT)
                profile.wait()
        after = self.lan.usage()
        used = {name: after["cpu"].get(name, 0.0) - s for name, s in before["cpu"].items()}
        gib = plain_bytes / (1 << 30)
        row["client_cpu_s_per_GiB"] = sum(v for n, v in used.items() if n.startswith("c")) / gib
        row["peers_cpu_s_per_GiB"] = sum(v for n, v in used.items() if n.startswith("p")) / gib
        row["sent_per_byte"] = (after["sent"] - before["sent"]) / plain_bytes
        # a case run again adds its samples, and its costs to their mean so far
        kept = self.rows.setdefault(case, {})
        runs = self.runs[case] = self.runs.get(case, 0) + 1
        for key, value in row.items():
            if isinstance(value, list):
                kept[key] = kept.get(key, []) + value
            else:
                kept[key] = (kept.get(key, 0.0) * (runs - 1) + value) / runs

    def _profile(self, case: str, pids: dict[str, int]) -> subprocess.Popen[bytes]:
        """perf on the first two clients' backends and on the first peer, while the case runs"""
        data = os.environ.get("GFS_LAN_PERF_DIR", "/dev/shm") + f"/perf-{case}.data"
        of = f"{pids['c1']},{pids['c2']},{pids['p1']}"
        return subprocess.Popen(
            [PERF, "record", "-F", "499", "-g", "-o", data, "-p", of], stderr=subprocess.DEVNULL
        )

    def check(self, ok: bool, what: str) -> None:
        if not ok:
            raise RuntimeError(f"wrong: {what}")

    def protected(self, prefix: str = "") -> bool:
        """whether every durable file under the prefix has all its units; a Swarm file has one copy"""
        listed = self.lan.do("c1", op="ls", prefix=prefix)["entries"]
        self.unprotected = [
            f"{e['path']} ({e['storage_class']}): {e['health']}"
            for e in listed
            if e["storage_class"] != "swarm" and e["health"] != "protected"
        ]
        return not self.unprotected

    def write(self) -> None:
        with self.measured("write", RUNS * BIG) as row:
            jobs = [self.lan.together([self.put("c1", f"big/{r}", BIG)])[0] for r in range(RUNS)]
            row["MBps"] = [BIG / job["s"] / 1e6 for job in jobs]
        listed = self.lan.do("c2", op="ls", prefix="big/")["entries"]
        self.check([e["size"] for e in listed] == [BIG] * RUNS, f"listing after the writes: {listed}")
        self.check(self.protected("big/"), "a written file is not protected")
        stored = sum(self.lan.usage()["stored"].values())
        self.rows["write"]["stored_per_byte"] = stored / (RUNS * BIG)

    def read(self, case: str = "read", when: str = "") -> None:
        with self.measured(case, RUNS * BIG) as row:
            jobs = [self.lan.together([self.get("c2", f"big/{r}")])[0] for r in range(RUNS)]
            row["MBps"] = [BIG / job["s"] / 1e6 for job in jobs]
        for r, job in enumerate(jobs):
            self.same(job, f"big/{r}", when)

    def ranges(self) -> None:
        # the first large file's source again, on the reader's machine: its seed was 1
        big0 = self.path("big0")
        made = self.lan.do("c3", op="make", local=big0, size=BIG, seed=1)
        self.check(made["sha"] == self.written["big/0"], "the source made again differs")
        with self.measured("ranges", RANGES * RANGE_BYTES) as row:
            job = self.lan.do(
                "c3", op="ranges", path="big/0", source=big0, count=RANGES, length=RANGE_BYTES, seed=1
            )
            self.check(job["wrong"] == 0, f"{job['wrong']} ranges differ from the source")
            row["ms"] = [1e3 * t for t in job["times"]]
            row["MBps"] = [RANGES * RANGE_BYTES / sum(job["times"]) / 1e6]

    def many(self) -> None:
        clients = [f"c{j + 1}" for j in range(CLIENTS)]
        for r in range(RUNS):
            puts = [self.put(c, f"many/{r}/{c}", SHARED) for c in clients]
            with self.measured("many_write", CLIENTS * SHARED) as row:
                row["MBps"] = [self.together_rate(self.lan.together(puts))]
            # each client reads the file its neighbour wrote
            paths = [f"many/{r}/{clients[(j + 1) % CLIENTS]}" for j in range(CLIENTS)]
            with self.measured("many_read", CLIENTS * SHARED) as row:
                jobs = self.lan.together([self.get(c, p) for c, p in zip(clients, paths, strict=True)])
                row["MBps"] = [self.together_rate(jobs)]
            for path, job in zip(paths, jobs, strict=True):
                self.same(job, path, "")

    def together_rate(self, jobs: list[Row]) -> float:
        """MB/s of the clients together, from the first start to the last end"""
        seconds = float(max(j["end"] for j in jobs) - min(j["start"] for j in jobs))
        return CLIENTS * SHARED / seconds / 1e6

    def small(self) -> None:
        folder, names = self.path("small"), small_names()
        for client in ("c1", "c2"):  # the writer's machine, and the reader's to compare with
            self.lan.do(client, op="small_make", folder=folder, seed=2)
        with self.measured("small_write", SMALL_FILES * SMALL_BYTES) as row:
            job = self.lan.do("c1", op="sync", folder=folder, prefix="small/")
            row["files_per_s"] = [SMALL_FILES / job["s"]]
        with self.measured("small_list", SMALL_FILES * SMALL_BYTES) as row:
            job = self.lan.do("c2", op="ls", prefix="small/")
            row["ms"] = [1e3 * job["s"]]
        sizes = {e["path"]: e["size"] for e in job["entries"]}
        self.check(sizes == {f"small/{n}": SMALL_BYTES for n in names}, "the listing of the small files")
        some = random.Random(3).sample(names, SMALL_READS)
        with self.measured("small_read", SMALL_READS * SMALL_BYTES) as row:
            job = self.lan.do("c2", op="small_reads", prefix="small/", folder=folder, names=some)
            self.check(job["wrong"] == 0, f"{job['wrong']} small files differ")
            row["ms"] = [1e3 * t for t in job["times"]]

    def meta(self) -> None:
        """what moves no byte, on the small files: renames, deletions and restorations one at a
        time, then one snapshot of all of them"""
        names = small_names()[:META_OPS]
        steps = {
            "rename": [["rename", {"from": f"small/{n}", "to": f"moved/{n}"}] for n in names],
            "delete": [["rm", {"path": f"moved/{n}"}] for n in names],
            "restore": [["restore", {"path": f"moved/{n}"}] for n in names],
            "snapshot": [["snapshot", {"name": "all", "prefix": "small/"}]],
        }
        for step, ops in steps.items():
            job = self.lan.do("c1", op="ops", ops=ops)
            self.rows[f"meta_{step}"] = {"ms": [1e3 * t for t in job["times"]]}
        moved = self.lan.do("c2", op="ls", prefix="moved/")["entries"]
        self.check(
            sorted(e["path"] for e in moved if e["kind"] == "file") == [f"moved/{n}" for n in names],
            "the files renamed, deleted and restored",
        )

    def classes(self) -> None:
        """one large file in each of the other two classes: Swarm keeps one copy on any peer,
        Critical its units in as many regions"""
        for kind in ("swarm", "critical"):
            path = f"{kind}/big"
            with self.measured(f"{kind}_write", BIG) as row:
                row["MBps"] = [BIG / self.lan.together([self.put("c1", path, BIG, kind)])[0]["s"] / 1e6]
            with self.measured(f"{kind}_read", BIG) as row:
                job = self.lan.together([self.get("c2", path)])[0]
                row["MBps"] = [BIG / job["s"] / 1e6]
            self.same(job, path, "")

    def idle(self) -> None:
        """what a guild that is asked nothing costs, with every file written so far in it"""
        before, start = self.lan.usage(), time.monotonic()
        time.sleep(IDLE_S)
        after, seconds = self.lan.usage(), time.monotonic() - start
        peers = [after["cpu"][p] - before["cpu"][p] for p in self.lan.peers]
        self.rows["idle"] = {
            "files": len(self.lan.do("c1", op="ls", prefix="")["entries"]),
            "peer_cpu_percent": 100 * sum(peers) / len(peers) / seconds,
            "sent_kB_per_s": (after["sent"] - before["sent"]) / seconds / 1e3,
        }

    def degraded(self) -> None:
        """the last peer dies (no client on its machine), and the large files are read at once"""
        lost = self.lan.peers[-1]
        self.held = int(self.lan.usage()["stored"][lost])
        self.lan.kill(lost)
        self.killed = time.monotonic()
        self.read("degraded", "with a peer down")

    def repair(self) -> None:
        with self.measured("repair", max(self.held, 1)) as row:
            try:
                self.lan.wait(self.protected, "every file to be protected again")
            except RuntimeError as e:
                raise RuntimeError(f"{e}; still not: {self.unprotected[:5]}") from e
            row["s"] = [time.monotonic() - self.killed]
            row["lost_bytes"] = self.held
            row["MBps"] = [self.held / max(row["s"][0] - REPAIR_DELAY_S, 1e-3) / 1e6]
        self.verify("after the repair")

    def verify(self, when: str) -> None:
        """every large file read back and compared with what was written"""
        for path in self.written:
            if not path.startswith("swarm/"):  # one copy: gone with its holder, as its class says
                self.same(self.lan.together([self.get("c3", path)])[0], path, when)

    def second(self) -> None:
        """two more keepers die once the first one's units are stored again: if the repair gave
        back what was lost, every segment still has its four units"""
        self.lan.kill(*self.lan.peers[-3:-1])
        self.verify("with three keepers lost, two of them after the repair")
        self.rows["second"] = {"files_read": len(self.written)}


def summarised(rows: dict[str, Row]) -> dict[str, Row]:
    out: dict[str, Row] = {}
    for case, row in rows.items():
        out[case] = {}
        for key, value in row.items():
            out[case][key] = value
            if isinstance(value, list):
                s = sorted(value)
                out[case][key] = {"median": statistics.median(s), "min": s[0], "max": s[-1], "n": len(s)}
                if len(s) >= TAIL_SAMPLES:
                    out[case][key]["p95"] = s[int(0.95 * len(s))]
    return out


def run(args: argparse.Namespace) -> int:
    lan = Lan(args)
    loop = Loop(lan, args.perf)
    try:
        for case in CASES:
            if case in args.only:
                getattr(loop, case)()
                print(f"lan: {case} done", file=sys.stderr)
    finally:
        lan.close(args.keep_logs)
    about = {"rate": args.rate, "nodes": len(lan.nodes), "peers": args.peers, "cluster": lan.cluster}
    text = json.dumps({**about, "cases": summarised(loop.rows)}, indent=1)
    if args.out:
        Path(args.out).write_text(text + "\n")
    print(text)
    return 0


def main() -> int:
    p = argparse.ArgumentParser(prog="lan", description=__doc__)
    p.add_argument("--guildfsd", default="build/gcc/deploy/native/guildfsd")
    p.add_argument("--rate", default="none", help="each machine's link, as netem takes it; none: unshaped")
    p.add_argument("--nodes", type=int, default=8, help="how many namespaces, without --hosts")
    p.add_argument("--peers", type=int, default=8)
    p.add_argument("--hosts", nargs="*", default=[], help="a cluster's machines, in place of namespaces")
    p.add_argument("--reach", default=SRUN, help="how a command is run on the host {node}")
    p.add_argument("--shared", default="", help="with --hosts: a folder every host sees")
    p.add_argument("--scratch", default="", help="with --hosts: each host's own folder for the data")
    p.add_argument("--port", type=int, default=7100, help="the first peer's port")
    p.add_argument("--only", nargs="+", default=list(CASES), choices=CASES)
    p.add_argument("--perf", nargs="+", default=[], help="use cases to profile with perf (namespaces)")
    p.add_argument("--keep-logs", default="", help="a folder the backends' logs are copied to")
    p.add_argument("--out", default="")
    p.add_argument("--job", default="", help=argparse.SUPPRESS)
    args = p.parse_args()
    if args.job:
        print(json.dumps(work(json.loads(args.job))))
        return 0
    if not args.hosts and os.environ.get("GFS_LAN_INSIDE") != "1":
        inside = ["unshare", "-Urnm", sys.executable, "-m", "tools.eval.lan", *sys.argv[1:]]
        return subprocess.run(
            inside, env={**os.environ, "GFS_LAN_INSIDE": "1"}, cwd=ROOT, check=False
        ).returncode
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
