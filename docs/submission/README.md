# GuildFS

A distributed file system for machines that no one owns together: a guild of peers stores files
cut into segments, encrypted, erasure coded (4 data and 2 parity units) and placed over
independent failure domains, with no master. Metadata are signed records on a quorum of keeper
peers; lost units are rebuilt by the surviving holders.

This is the submitted configuration: one implementation of each module, the daemon, its clients
and the benchmark. `DESIGN.md` explains the parts in two pages.

## Try it

`bin/` holds what is built already:

| File | What |
|---|---|
| `guildfsd` | the daemon for Linux x86-64; it needs only libc |
| `guildfsd.exe` | the daemon for Windows x86-64, linked statically (MinGW-w64) |
| `guildfs_mount` | the FUSE mount for Linux x86-64; it needs libfuse3 |
| `guildfs-spark.jar` | the Spark connector, for Spark 4 with Hadoop 3 client jars, Java 17 |

On Linux, with Python 3.10 or later:

```sh
./quickstart.sh          # eight keepers and a client on this machine: put, list, read back,
                         # kill a keeper, read again, wait for the repair
```

`proofs/` holds screenshots of every frontend and the course homeworks run on a guild.

## Build

CMake 3.25, GCC 12 or later, make. The build needs libsodium 1.0.20 and LZ4 1.10.0, which
`tools/install_third_party.sh` downloads into `third_party/` (nothing is installed system-wide).

```sh
tools/install_third_party.sh
cmake --preset submission && cmake --build build/submission -j8
# build/submission/deploy/native/guildfsd, and guildfs_mount where libfuse3 is installed
```

## Use

Every machine runs one daemon, `guildfsd`. The `guildfs` command (pure Python, `cli/`) is a client
of the daemon of a state directory:

```sh
export PYTHONPATH=$PWD/cli GUILDFSD=$PWD/bin/guildfsd
python3 -m guildfs --setup guildfs.ini --state STATE start     # this machine's daemon
python3 -m guildfs --state STATE put FILE path/in/guild --class archive
python3 -m guildfs --state STATE get path/in/guild FILE [--offset N --length N]
python3 -m guildfs --state STATE ls [prefix]                   # each file with its health
python3 -m guildfs --state STATE rm|restore|history path
python3 -m guildfs --state STATE mv path other/path
python3 -m guildfs --state STATE snapshot NAME [prefix]
python3 -m guildfs --state STATE sync FOLDER prefix/
python3 -m guildfs --state STATE status                        # which peers answer
python3 -m guildfs --state STATE tui                           # full-screen client (needs Textual)
python3 -m guildfs --state STATE stop
```

Add `--json` to any command for one JSON value instead of a table (tables need Rich).

Two files describe a guild. `guild.toml` lists what every member shares: the peers with their
address, region, owner, capacity and whether they are keepers. `guildfs.ini` is one machine's
setup; the file here lists every key with its default. A file's class says what the guild owes
it: `swarm` (one copy, anywhere), `archive` (4 + 2 units on six keepers), `critical` (4 + 2 units
in six regions, deleted only with approvals).

On Windows the same commands work with `set GUILDFSD=bin\guildfsd.exe` and `set PYTHONPATH=cli`.

Spark reads and writes the guild through the daemon of a state directory:

```sh
spark-submit --jars bin/guildfs-spark.jar \
  --conf spark.hadoop.fs.gfs.impl=guildfs.spark.GuildFileSystem \
  --conf spark.hadoop.fs.gfs.state=STATE \
  spark/jobs/wordcount.py gfs:///books/all.txt gfs:///books/counts
```

The guild as a folder, through the daemon of a state directory:

```sh
bin/guildfs_mount --state STATE /mnt/guild     # then ls, cp, cat under /mnt/guild; fusermount3 -u
```

## Evaluation

Every tool checks the answers it times: the hash of every file read, ranges against their source,
listings, bytes stored, and after a repair more keepers are killed and every file read again.

| What | How |
|---|---|
| One host: 8 machines as network namespaces on one bridge, optionally shaped to 1 Gbit/s | `python3 -m tools.eval.lan --guildfsd bin/guildfsd [--rate 1gbit]` |
| The course cluster: six machines through Slurm, 2 processors each | `sbatch --wait deploy/slurm/lan.sbatch` (kit in `~/gfs`, see the file's header) |
| HDFS on the same machines and limits, 3 replicas and RS-3-2 | `sbatch --wait deploy/slurm/hdfs.sbatch` (Hadoop 3.5 in `/opt`) |
| Two peers behind emulated NATs exchanging a file through a relay | `bash deploy/nat/run.sh bin/guildfsd` (needs `iptables`; `GFS_NAT_MODE=direct\|relayed\|upgrade`) |
| The routing simulator: POR's split between sources of different speeds, under bursts | built with the tree: `build/submission/bench/bench_routing` |

All of them run without root: they use user and network namespaces, and keep data in memory.

## Layout

| Path | What |
|---|---|
| `core/common`, `core/wire` | results, ids, hashes and signatures (libsodium), byte formats |
| `core/<module>/api.hpp` | the interface of a module; its implementation is the folder beside it |
| `core/engine` | segments, files and versions, the peer and client roles, repair wiring |
| `core/registry` | builds one implementation of every module from `guildfs.ini` |
| `app/` | the daemon's local interface, configuration |
| `cli/guildfs` | the command and the terminal UI |
| `deploy/native` | `guildfsd` and the FUSE mount |
| `spark/` | a Hadoop `FileSystem` for `gfs://` paths, so Spark reads and writes the guild |
| `tools/eval`, `deploy/slurm`, `deploy/nat` | the benchmarks, here, on a cluster, behind NATs |
| `bench/sim`, `bench/bench_routing.cpp` | the discrete-event simulator of reads from several sources |
