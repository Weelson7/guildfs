"""the loop's cases (tools/eval/lan.py) on HDFS, for the comparison: a name node and a data node a
machine, started for this run alone inside a Slurm allocation, their data under --scratch on each
machine, once with 3 replicas and once with the erasure code RS-3-2. The machines are reached as
lan.py reaches them (--reach), the sources and the checks are its own, and the operations are
timed inside the client (HdfsBench.java), its Java machine's start left out.

usage: python3 -m tools.eval.hdfs --hosts $(scontrol show hostnames) --reach "srun ..." \
       --shared DIR --scratch DIR [--hadoop /opt/hadoop-3.5.0] [--port 21000] [--out FILE]
"""

from __future__ import annotations

import argparse
import contextlib
import json
import os
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

from tools.eval import lan

Row = dict[str, Any]
MODES = {"rep": "three replicas", "ec": "RS-3-2-1024k"}
JAVA = "/usr/lib/jvm/java-17-openjdk-amd64"
HEAP = "384m"
DEAD_S = 20  # a data node is declared dead after 2 rechecks of 5 s and 10 heartbeats of 1 s
SETTINGS = {
    "dfs.replication": "3",
    "dfs.permissions.enabled": "false",
    "dfs.namenode.datanode.registration.ip-hostname-check": "false",
    "dfs.heartbeat.interval": "1",
    "dfs.namenode.heartbeat.recheck-interval": "5000",
    "dfs.namenode.redundancy.interval.seconds": "1",
    "dfs.namenode.safemode.extension": "0",
}


def _usage(job: Row) -> Row:
    """what this machine's HDFS daemons used so far, as lan.py's worker says it of backends"""
    cpu = {}
    for cmdline in [Path("/proc", d, "cmdline") for d in os.listdir("/proc") if d.isdigit()]:
        with contextlib.suppress(OSError, ValueError):
            text = cmdline.read_bytes().decode(errors="replace")
            if job["scratch"] in text and "-Dproc_" in text:
                fields = (cmdline.parent / "stat").read_text().rsplit(")", 1)[1].split()
                name = text.split("-Dproc_")[1].split("\0")[0] + "@" + os.uname().nodename
                cpu[name] = (int(fields[11]) + int(fields[12])) / os.sysconf("SC_CLK_TCK")
    links = [d for d in Path("/sys/class/net").iterdir() if d.name != "lo"]
    data = Path(job["scratch"]) / "data"
    stored = sum(f.stat().st_size for f in data.rglob("blk_*") if f.is_file() and "meta" not in f.name)
    sent = sum(int((d / "statistics" / "tx_bytes").read_text()) for d in links)
    return {"cpu": cpu, "sent": sent, "stored": {os.uname().nodename: stored}}


def _kill(job: Row) -> Row:
    """ends this machine's data node, or with `clean` every daemon of the run and its scratch"""
    wanted = "-Dproc_" if job["op"] == "clean" else "-Dproc_datanode"
    for cmdline in [Path("/proc", d, "cmdline") for d in os.listdir("/proc") if d.isdigit()]:
        with contextlib.suppress(OSError, ValueError):
            text = cmdline.read_bytes().decode(errors="replace")
            if job["scratch"] in text and wanted in text:
                os.kill(int(cmdline.parent.name), 9)
    if job["op"] == "clean":
        subprocess.run(["rm", "-rf", job["scratch"]], check=False)
    return {}


class Hdfs:
    def __init__(self, args: argparse.Namespace) -> None:
        self.nodes: list[str] = args.hosts
        self.reach = args.reach.split()
        self.shared = Path(args.shared)
        self.scratch = args.scratch
        self.bin = f"{args.hadoop}/bin/hdfs"
        conf = self.shared / "conf"
        conf.mkdir(parents=True, exist_ok=True)
        name, port = self.nodes[-1], args.port  # the name node on the last machine, which has no client
        site = SETTINGS | {
            "dfs.namenode.name.dir": f"file://{self.scratch}/name",
            "dfs.datanode.data.dir": f"file://{self.scratch}/data",
            "dfs.namenode.http-address": f"{name}:{port + 1}",
            "dfs.datanode.address": f"0.0.0.0:{port + 2}",
            "dfs.datanode.http.address": f"0.0.0.0:{port + 3}",
            "dfs.datanode.ipc.address": f"0.0.0.0:{port + 4}",
        }
        self._write(conf / "hdfs-site.xml", site)
        self._write(conf / "core-site.xml", {"fs.defaultFS": f"hdfs://{name}:{port}"})
        self.env = {
            **os.environ,
            "JAVA_HOME": JAVA,
            "HADOOP_CONF_DIR": str(conf),
            "HADOOP_LOG_DIR": f"{self.scratch}/logs",
            "HADOOP_HEAPSIZE_MAX": HEAP,
            "HADOOP_OPTS": "-XX:ActiveProcessorCount=2",
        }
        self.steps: list[subprocess.Popen[bytes]] = []
        self.classpath = ""

    def _write(self, path: Path, settings: dict[str, str]) -> None:
        rows = "".join(
            f"<property><name>{k}</name><value>{v}</value></property>\n" for k, v in settings.items()
        )
        path.write_text(f'<?xml version="1.0"?>\n<configuration>\n{rows}</configuration>\n')

    def on(self, node: str) -> list[str]:
        return [word.format(node=node) for word in self.reach]

    def hdfs(self, *words: str, node: str = "") -> str:
        """an hdfs command, on the last machine unless told"""
        done = subprocess.run(
            [*self.on(node or self.nodes[-1]), self.bin, *words],
            env=self.env, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, check=False,
        )  # fmt: skip
        return done.stdout

    def serve(self, node: str, daemon: str) -> None:
        with (self.shared / f"{daemon}-{node}.log").open("ab") as log:
            step = subprocess.Popen([*self.on(node), self.bin, daemon], env=self.env, stdout=log, stderr=log)
        self.steps.append(step)

    def start(self) -> None:
        self.each(op="prepare")
        self.hdfs("namenode", "-format", "-force", "-nonInteractive")
        self.serve(self.nodes[-1], "namenode")
        for node in self.nodes:
            self.serve(node, "datanode")
        self.wait(lambda: self.live() == len(self.nodes), "the data nodes")
        self.hdfs("dfs", "-mkdir", "/rep", "/ec")
        self.hdfs("ec", "-enablePolicy", "-policy", MODES["ec"])
        self.hdfs("ec", "-setPolicy", "-path", "/ec", "-policy", MODES["ec"])
        self.classpath = f"{self.shared}/classes:" + self.hdfs("classpath").strip()
        (self.shared / "classes").mkdir(exist_ok=True)
        java = [f"{JAVA}/bin/javac", "-cp", self.classpath, "-d", str(self.shared / "classes")]
        subprocess.run([*java, str(Path(__file__).with_name("HdfsBench.java"))], check=True)

    def live(self) -> int:
        report = self.hdfs("dfsadmin", "-report")
        return int(report.split("Live datanodes (")[1].split(")")[0]) if "Live datanodes (" in report else 0

    def wait(self, done: Any, what: str) -> float:
        start = time.monotonic()
        while not done():
            if time.monotonic() - start > lan.WAIT_S:
                raise RuntimeError(f"timed out waiting for {what}")
            time.sleep(1)
        return time.monotonic() - start

    def job(self, node: str, job: Row) -> subprocess.Popen[str]:
        """a job of lan.py's worker, or of this file's (usage, kill, clean), on a machine"""
        module = "tools.eval.hdfs" if job["op"] in ("usage", "kill", "clean") else "tools.eval.lan"
        argv = [sys.executable, "-m", module, "--job", json.dumps(job | {"scratch": self.scratch})]
        return subprocess.Popen([*self.on(node), *argv], cwd=lan.ROOT, stdout=subprocess.PIPE, text=True)

    def each(self, **job: Any) -> list[Row]:
        return self.finish([self.job(node, dict(job)) for node in self.nodes])

    def finish(self, running: list[subprocess.Popen[str]]) -> list[Row]:
        out = []
        for r in running:
            text, _ = r.communicate()
            if r.returncode != 0:
                raise RuntimeError(f"a job failed: {r.args!r}")
            out.append(json.loads(text.strip().splitlines()[-1]))
        return out

    def bench(self, jobs: list[tuple[int, list[str]]]) -> list[Row]:
        """HdfsBench operations started at one instant, each on the machine of its client"""
        at = time.time() + (4.0 if len(jobs) > 1 else 0.0)
        java = [f"{JAVA}/bin/java", "-XX:ActiveProcessorCount=2", f"-Xmx{HEAP}", "-cp", self.classpath]
        return self.finish([
            subprocess.Popen(
                [*self.on(self.nodes[client]), *java, "HdfsBench", words[0], str(at), *words[1:]],
                env=self.env, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
            )
            for client, words in jobs
        ])  # fmt: skip

    def usage(self) -> Row:
        out: Row = {"cpu": {}, "sent": 0, "stored": {}}
        for row in self.each(op="usage"):
            out["sent"] += row["sent"]
            out["cpu"] |= row["cpu"]
            out["stored"] |= row["stored"]
        return out

    def close(self) -> None:
        with contextlib.suppress(RuntimeError):
            self.each(op="clean")
        for step in self.steps:
            step.kill()


class Cases:
    def __init__(self, fs: Hdfs) -> None:
        self.fs = fs
        self.rows: dict[str, Row] = {}
        self.runs: dict[str, int] = {}
        self.written: dict[str, str] = {}
        self.seed = 100

    def local(self, name: str) -> str:
        return f"{self.fs.scratch}/{name}"

    def make(self, client: int, size: int, seed: int = 0) -> tuple[str, str]:
        """a source on the client's machine; where it is, and its SHA-256"""
        self.seed += 1
        local = self.local(f"src-{client}")
        job = {"op": "make", "local": local, "size": size, "seed": seed or self.seed}
        return local, self.fs.finish([self.fs.job(self.fs.nodes[client], job)])[0]["sha"]

    def put(self, client: int, path: str, size: int) -> tuple[int, list[str]]:
        local, self.written[path] = self.make(client, size)
        return client, ["put", local, path]

    def measured(self, case: str, plain: int, jobs: list[Row], before: Row) -> Row:
        """the row of a case: what its clients and the daemons used per GiB, and the bytes sent"""
        after, gib = self.fs.usage(), plain / (1 << 30)
        daemons = sum(after["cpu"].get(n, 0.0) - s for n, s in before["cpu"].items())
        row = {
            "client_cpu_s_per_GiB": sum(j["cpu_s"] for j in jobs) / gib,
            "peers_cpu_s_per_GiB": daemons / gib,
            "sent_per_byte": (after["sent"] - before["sent"]) / plain,
        }
        kept = self.rows.setdefault(case, {})
        runs = self.runs[case] = self.runs.get(case, 0) + 1
        for key, value in row.items():
            kept[key] = (kept.get(key, 0.0) * (runs - 1) + value) / runs
        return kept

    def check(self, ok: bool, what: str) -> None:
        if not ok:
            raise RuntimeError(f"wrong: {what}")

    def read(self, mode: str, case: str) -> None:
        before, jobs = self.fs.usage(), []
        for r in range(lan.RUNS):
            path = f"/{mode}/big{r}"
            jobs += self.fs.bench([(1, ["get", path, self.local("out-1")])])
            self.check(jobs[-1]["sha"] == self.written[path], f"{path} read back differs ({case})")
        row = self.measured(f"{mode}/{case}", lan.RUNS * lan.BIG, jobs, before)
        row["MBps"] = row.get("MBps", []) + [lan.BIG / j["s"] / 1e6 for j in jobs]

    def settled(self) -> Row:
        """the usage once the data nodes have freed what was deleted: two equal totals in a row"""
        last, now = -1, self.fs.usage()
        while sum(now["stored"].values()) != last:
            last = sum(now["stored"].values())
            time.sleep(2)
            now = self.fs.usage()
        return now

    def large(self, mode: str) -> None:
        before = self.settled()
        jobs = [self.fs.bench([self.put(0, f"/{mode}/big{r}", lan.BIG)])[0] for r in range(lan.RUNS)]
        row = self.measured(f"{mode}/write", lan.RUNS * lan.BIG, jobs, before)
        row["MBps"] = row.get("MBps", []) + [lan.BIG / j["s"] / 1e6 for j in jobs]
        time.sleep(2)  # the data nodes report what they finalised
        grown = sum(self.fs.usage()["stored"].values()) - sum(before["stored"].values())
        row["stored_per_byte"] = grown / (lan.RUNS * lan.BIG)
        self.read(mode, "read")
        # the first file's source again, on the third client's machine, for the ranges
        seed = self.seed - lan.RUNS + 1
        local, digest = self.make(2, lan.BIG, seed)
        self.check(digest == self.written[f"/{mode}/big0"], "the source made again differs")
        before = self.fs.usage()
        words = ["ranges", f"/{mode}/big0", local, str(lan.RANGES), str(lan.RANGE_BYTES), "1"]
        job = self.fs.bench([(2, words)])[0]
        self.check(job["wrong"] == 0, f"{job['wrong']} ranges differ")
        row = self.measured(f"{mode}/ranges", lan.RANGES * lan.RANGE_BYTES, [job], before)
        row["ms"] = [1e3 * t for t in job["times"]]

    def many(self, mode: str) -> None:
        clients = list(range(lan.CLIENTS))
        for r in range(lan.RUNS):
            paths = [f"/{mode}/many{r}-{c}" for c in clients]
            puts = [self.put(c, path, lan.SHARED) for c, path in zip(clients, paths, strict=True)]
            before = self.fs.usage()
            jobs = self.fs.bench(puts)
            row = self.measured(f"{mode}/many_write", lan.CLIENTS * lan.SHARED, jobs, before)
            row["MBps"] = [*row.get("MBps", []), self.rate(jobs)]
            before = self.fs.usage()
            gets = [(c, ["get", paths[(c + 1) % lan.CLIENTS], self.local(f"out-{c}")]) for c in clients]
            jobs = self.fs.bench(gets)
            row = self.measured(f"{mode}/many_read", lan.CLIENTS * lan.SHARED, jobs, before)
            row["MBps"] = [*row.get("MBps", []), self.rate(jobs)]
            for c, job in zip(clients, jobs, strict=True):
                path = paths[(c + 1) % lan.CLIENTS]
                self.check(job["sha"] == self.written[path], f"{path} read back differs")
            # these files are not kept: a machine's memory holds its data
            self.fs.hdfs("dfs", "-rm", "-skipTrash", *paths)
            for path in paths:
                del self.written[path]

    def rate(self, jobs: list[Row]) -> float:
        seconds = float(max(j["end"] for j in jobs) - min(j["start"] for j in jobs))
        return lan.CLIENTS * lan.SHARED / seconds / 1e6

    def small(self) -> None:
        folder = self.local("small")
        for client in (0, 1):
            made = {"op": "small_make", "folder": folder, "seed": 2}
            self.fs.finish([self.fs.job(self.fs.nodes[client], made)])
        plain = lan.SMALL_FILES * lan.SMALL_BYTES
        self.fs.hdfs("dfs", "-mkdir", "/rep/small")
        before = self.fs.usage()
        job = self.fs.bench([(0, ["small_put", folder, "/rep/small/", "8"])])[0]
        self.measured("rep/small_write", plain, [job], before)["files_per_s"] = [lan.SMALL_FILES / job["s"]]
        before = self.fs.usage()
        job = self.fs.bench([(1, ["ls", "/rep/small"])])[0]
        self.check(job["entries"] == lan.SMALL_FILES, f"{job['entries']} small files listed")
        self.measured("rep/small_list", plain, [job], before)["ms"] = [1e3 * job["s"]]
        before = self.fs.usage()
        step = str(lan.SMALL_FILES // lan.SMALL_READS)
        job = self.fs.bench([(1, ["small_get", "/rep/small", folder, step])])[0]
        self.check(job["wrong"] == 0, f"{job['wrong']} small files differ")
        row = self.measured("rep/small_read", lan.SMALL_READS * lan.SMALL_BYTES, [job], before)
        row["ms"] = [1e3 * t for t in job["times"]]

    def healthy(self) -> bool:
        """whether the lost node is known dead and nothing is under-replicated any more"""
        text = self.fs.hdfs("fsck", "/")
        counts = [line.split(":")[1].split()[0] for line in text.splitlines() if "Under-" in line]
        return self.fs.live() == len(self.fs.nodes) - 1 and bool(counts) and set(counts) == {"0"}

    def lost(self) -> None:
        """a data node dies (no client and no name node on its machine): reads at once, then the
        time until every block has its replicas or its units again, then every file read back"""
        node = self.fs.nodes[-2]
        held = self.fs.usage()["stored"]
        self.fs.finish([self.fs.job(node, {"op": "kill"})])
        killed = time.monotonic()
        for mode in MODES:
            self.read(mode, "degraded")
        self.fs.wait(self.healthy, "the blocks to be whole again")
        seconds = time.monotonic() - killed
        lost = held.get(node, 0) or max(held.values())
        self.rows["repair"] = {"s": [seconds], "lost_bytes": lost, "dead_after_s": DEAD_S}
        for mode in MODES:
            self.read(mode, "after_repair")


def run(args: argparse.Namespace) -> int:
    fs = Hdfs(args)
    cases = Cases(fs)
    try:
        fs.start()
        for mode in MODES:
            cases.large(mode)
            print(f"hdfs: {mode} large files done", file=sys.stderr)
            cases.many(mode)
            print(f"hdfs: {mode} four clients done", file=sys.stderr)
        cases.small()
        print("hdfs: small files done", file=sys.stderr)
        cases.lost()
        print("hdfs: a lost data node done", file=sys.stderr)
    finally:
        fs.close()
        about = {"system": "hdfs", "nodes": len(fs.nodes), "modes": MODES}
        text = json.dumps({**about, "cases": lan.summarised(cases.rows)}, indent=1)
        if args.out:
            Path(args.out).write_text(text + "\n")
        print(text)
    return 0


def main() -> int:
    p = argparse.ArgumentParser(prog="hdfs", description=__doc__)
    p.add_argument("--hosts", nargs="*", default=[])
    p.add_argument("--reach", default=lan.SRUN)
    p.add_argument("--shared", default="")
    p.add_argument("--scratch", default="")
    p.add_argument("--hadoop", default="/opt/hadoop-3.5.0")
    p.add_argument("--port", type=int, default=21000)
    p.add_argument("--out", default="")
    p.add_argument("--job", default="", help=argparse.SUPPRESS)
    args = p.parse_args()
    if args.job:
        job = json.loads(args.job)
        print(json.dumps(_usage(job) if job["op"] == "usage" else _kill(job)))
        return 0
    return run(args)


if __name__ == "__main__":
    sys.exit(main())
