# GuildFS

A distributed filesystem that turns the machines of a group with independent owners (laptops, NAS
devices, rented servers, lab clusters) into one shared, permissioned and self-repairing storage space,
where each file declares whether it is disposable, archived or critical.

It sits between GFS and BitTorrent, for guilds of about 5 to 50 machines where a few stay on. Its
mechanisms come from systems that already work: placement from Ceph's CRUSH, Tahoe-LAFS's order of
encryption before redundancy, leaderless quorum metadata from Dynamo and Garage, content-addressed
units and swarming from BitTorrent, the peer mesh from Syncthing, Tailscale and libp2p. `docs/Architecture.md` §2 maps each mechanism to its source, and
§14 lists what GuildFS does not solve.

Every algorithm sits behind its own interface with a naive baseline, so any one can be replaced or
evaluated alone (`docs/Architecture.md` §3).

- `docs/Architecture.md`: what the system is (source of truth).
- `docs/Roadmap.md`: build phases and exit gates.
- `docs/Instructions.md`: development rules, including the module-boundary rules.
- `docs/decisions.md`: recorded deviations, and what was ported from the predecessor project, Scavenger.

## Status

P0 to P4 are built and their exit gates pass (`gates/`): every interface, delegation chains with
revocation, signed manifests and version vectors, GCRUSH placement and POR source routing with
their simulator, peers that store units on disk and talk over TCP with authenticated sessions,
whole files with versions and history, `guild.toml`, the `guildfs` command, path records
quorum-replicated on keepers, failure detection, repair, deletion with retention and approvals,
revocations, and a multi-node guild on the course's Slurm cluster.

Since then (the structural blockers S1 to S15, and P5): units named by their content and cut
at content-defined boundaries, read by piece from every holder at once and by range; encryption
with convergent keys per layer (XChaCha20-Poly1305 or AEGIS-256), and sessions sealed with
AEGIS-256 under X25519 keys; Reed-Solomon erasure codes; writes chained along the holders; signed
path records; audits of holders; snapshots; cached copies announced in provider records;
`guildfs sync` and a FUSE mount; and the mesh: relays for peers behind NATs, parallel connection
attempts, upgrades to direct paths, rendezvous through signed member records, and joining from a
keeper's address. `tools/gates/p5.py` checks the P5 gates; P5 is closed.

P6 is in progress. Done so far: a background backend, `guildfsd`, with the CLI and the TUI as its
clients; each machine's setup in `guildfs.ini` and the guild in `guild.toml`; every algorithm a
module of its own, chosen in `guildfs.ini`, with the engine as the only place that knows several;
the OS behind `core/file` and `core/net`, so the core, the backend and the command build and pass
on Windows too; founders as several roots of trust, invitations by any member with the right, and
a charter sealed by a majority of the founders (`core/charter/`); the write path, a client shared
by many callers, the record store as a log and hedged fetches, each measured (`docs/decisions.md`);
and a matrix tester that runs one certification suite on 12 configurations (`tools/matrix/`). What is left is in
[docs/Roadmap.md](docs/Roadmap.md).

## Requirements

System: Linux (or WSL), CMake 3.25+, GCC 12+ (with its `gcov`) and Clang 15+ (`clang++` on
`PATH` for the clang, asan, tsan and fuzz presets), `make` and a C compiler (libsodium builds with
its own `configure`), Python 3.10+ with `venv`, `curl`. On Windows, the core, the backend, the
command and their tests also build and run natively with MSYS2's MinGW-w64 (see below). macOS is
out of scope.

Everything else goes into `third_party/` (git-ignored), never system-wide. Run it from Linux or
WSL, where the project is built (on Windows: `wsl -d Ubuntu`, then `cd` to the repository):

```sh
tools/install_third_party.sh
```

which amounts to:

```sh
python3 -m venv third_party/venv
third_party/venv/bin/pip install -r tools/requirements.txt   # clang-format, clang-tidy, mypy, ruff, rich, textual, matplotlib
curl -fsSL -o third_party/deps/doctest/doctest/doctest.h --create-dirs \
  https://cdn.jsdelivr.net/gh/doctest/doctest@v2.4.12/doctest/doctest.h   # sha256 checked by the script
curl -fsSL -o third_party/deps/libsodium-1.0.20.tar.gz   https://github.com/jedisct1/libsodium/releases/download/1.0.20-RELEASE/libsodium-1.0.20.tar.gz
mkdir -p third_party/deps/libsodium
tar xzf third_party/deps/libsodium-1.0.20.tar.gz --strip-components=1 -C third_party/deps/libsodium
```

CMake uses `third_party/deps/<name>` (or `$GFS_DEPS_DIR/<name>`) instead of fetching when it
exists, so builds then work offline (`cmake/deps.cmake`).

## Build and test

```sh
cmake --workflow --preset gcc     # also: clang, asan, tsan, fuzz, coverage
build/gcc/tests/gfs_tests         # unit, conformance and integration suites directly
python3 -m tools.coverage         # rebuilds the coverage preset; 100% lines, every function, >= 98% branches
build/gcc/bench/bench_identity    # chain verification at MAX_DELEGATION_DEPTH, warm and cold
```

### The submission

`python3 -m tools.submission` (Linux) copies what is submitted to `build/submission/guildfs/`: the
shared core, the implementation the `[modules]` of `guildfs.ini` names for each module with the one
it is built over, `app/`, the clients, `deploy/native`, `deploy/systemd`, `deploy/slurm`, the build
files and these docs. It then builds that tree with its `submission` preset (gcc, `GFS_BASELINES`
and `GFS_TESTS` off: no baseline, no C++ tests), runs the scenarios of `tests/sim` and the NAT
scenario against the backend it built, and writes the line counts and results to
`eval/submission.md`; it exits non-zero if a step fails. Without the baselines, a `guildfs.ini`
naming anything but the defaults is refused at start.

### On Windows

The `mingw` preset builds `core/`, `app/`, `guildfsd.exe`, the benchmarks and the test binary
natively, with MSYS2's MinGW-w64 toolchain (GCC 15, CMake and Ninja in `C:\msys64\mingw64\bin`), from Git Bash:

```sh
export PATH=/c/msys64/mingw64/bin:$PATH
cmake --workflow --preset mingw   # configure, build, then the whole test binary through ctest
build/mingw/tests/gfs_tests.exe -tc='*tcp_direct*'   # or some cases directly
```

It needs `third_party/deps/doctest` and `third_party/deps/libsodium` as above (or `GFS_DEPS_DIR`).
libsodium's `configure` needs a POSIX shell and `make`, so there `cmake/deps.cmake` compiles the
same release from its C sources with CMake (its portable code, no assembly). Test scratch data
goes under `%TEMP%`, or `GFS_SCRATCH`. The cases only Linux can run (fork, sysfs, raw POSIX
sockets, system calls failing through `--wrap`) are in `tests/**/*_posix.cpp`, which the Windows
build does not compile; checks inside other cases that need permission bits or a failing system
call skip themselves there, saying why. The FUSE mount is Linux only for now.

`guildfsd.exe` is linked statically (`-static`), so it needs no MinGW DLL and runs from anywhere;
the test binary uses MinGW's DLLs, found through the `PATH` above. The command runs on the
Windows Python 3.10+ as on Linux; it finds `build/mingw`'s `guildfsd.exe` by itself, and Rich only
draws its tables (`py -3.10 -m pip install rich==14.2.0`; `--json` needs nothing). Paths in
`guildfs.ini` and on the command line may have drive letters and backslashes. `guildfs start`
detaches the backend (`DETACHED_PROCESS`); stop it with `guildfs stop`, or `Ctrl-C` for `serve`.
A backend that was killed leaves its port file, which the next `start` replaces. From Git Bash:

```sh
export PYTHONPATH=$PWD/cli
py -3.10 -m guildfs start p1 --json
py -3.10 -m guildfs put C:\data\photo.jpg photos/photo.jpg --json
py -3.10 -m guildfs stop --json
py -3.10 -m unittest discover -s tests/python -t .   # also tests/sim, the scenarios
```

The Python tests and the scenarios use `build/mingw` there and scratch under `%TEMP%`; the Slurm
smoke check, a bash script for the cluster, is skipped. The NAT scenario and the mount test are
Linux only (namespaces, FUSE). The certification suite runs there as on Linux
(`python -m tools.matrix --sample 2 --quick`); N4 is skipped, saying why (no SIGSTOP).

A mixed guild on one machine, peer p1 on Linux in WSL and p2 on Windows, with a file written
through each backend read through the other: `deploy/mixed/run.sh <WSL path of a Linux guildfsd>
[python.exe]`, from Git Bash. WSL 2 forwards a Windows connect to 127.0.0.1 into WSL but not the
other way, so p2 is reached through p1 as its relay, as a peer behind a NAT is. The matrix's form
of it (P2), three Linux peers and two Windows peers in one keyed guild checked for D1, F1, V1 and
T2 across the two systems: `MSYS_NO_PATHCONV=1 python -m tools.matrix.mixed --linux <WSL path of
a Linux guildfsd>` (the default is the repository's `build/gcc` as WSL sees it).

## The backend and the guildfs command (P3)

Each machine runs one backend, `guildfsd`, in the background: the peer its setup names, if any,
and the client of the member it acts for. The `guildfs` command, the TUI and the Spark connector
([spark/README.md](spark/README.md)) are clients of it: they connect only when the user wants, over a local interface on
127.0.0.1 that only the user's token opens ([docs/LocalInterface.md](docs/LocalInterface.md)).
The command is pure Python, in `cli/`; it needs Rich for its tables, and only the standard library
with `--json`. It finds `guildfsd` through `$GUILDFSD`, then the `PATH`, then `build/gcc` (on
Windows `build/mingw`):

```sh
cmake --workflow --preset gcc
export PATH=$PWD/third_party/venv/bin:$PATH
export PYTHONPATH=$PWD/cli
python -m guildfs start [peer] --data <dir>     # the backend, in the background
python -m guildfs serve [peer] --data <dir>     # or in the foreground, until Ctrl-C
python -m guildfs put <local-path> <path> [--class swarm|archive|critical]
python -m guildfs get <path> <local-path>
python -m guildfs ls [prefix]                   # with each file's health
python -m guildfs rm <path>
python -m guildfs history <path>
python -m guildfs status                        # whether it runs, and which peers answer
python -m guildfs graph [prefix] [--dot]        # what this machine knows of the guild: JSON, Graphviz
python -m guildfs tui                           # the full-screen client below
python -m guildfs stop                          # transfers in flight fail cleanly
```

The whole list, from `cli/guildfs/__main__.py`: `start`, `serve`, `stop`, `status`, `put`, `get`
(`--offset`, `--length`), `ls`, `rm`, `restore`, `history`, `snapshot`, `cache`, `sync`, `revoke`,
`graph`, `events`, `tui`, and `init`, `invite` and `seal`, which need no backend (below).

A path is parts between single slashes: no part is empty, `.` or `..`, so none starts or ends with
a slash, and it holds no control character; anything else may be in a name. A backend serves 32
commands at once and closes the connection of one more. It needs about 0.5 GB of memory while it
writes a file and 0.2 GB while it reads one, whatever the file's size.

`deploy/systemd/guildfsd.service` runs the backend as a systemd user service instead.

Two files describe a guild. `guild.toml` holds what every member shares: the peers, the users,
their keys, the root key, the relays and, in a guild with founders, its charter. `guildfs.ini`
holds this machine's whole setup: the implementation of each module, every setting (except those
a charter fixes, below), and what is the machine's own (which peer it runs,
its data and state directories, its identity files, the guild file's path). The reference
[guildfs.ini](guildfs.ini) lists every section and key with its default and what it does; a
missing guildfs.ini is all defaults. `start` and `serve` read `--setup` (default
`guildfs.ini`), then the guild file its `[machine] guild` names (default `guild.toml` next to
it); `--guild`, `--state`, `--as`, `--identity` and `--data` replace the `[machine]` keys of the
same meaning, and their peer replaces `[machine] peer`. Every other command talks to the backend
of the state directory (`--state`, else `[machine] state`), and says how to start one when none
runs. Every command also takes `--json` and then prints one JSON value instead of tables. The
backend keeps its client's state in its state directory (default `.guildfs/` next to
guildfs.ini): its path records under `local_store`, its writer id and counter under
`quorum_store`, and the port and token of the local interface. One backend per state directory.

### Keys

A guild whose `[guild]` in guild.toml names a `root` key keeps every secret key in its owner's
identity file. `init` makes the root; any member who holds the right to invite then invites
others, with no more rights than their own (`docs/Architecture.md` §6.4); guild.toml lists only
public keys, and each process runs with its own file:

```sh
python -m guildfs init root.id                                     # prints the root key
python -m guildfs invite nas.id --by root.id --role keeper       # prints nas's key
python -m guildfs invite alice.id --by root.id --role member     # alice may invite in turn
python -m guildfs invite bob.id --by alice.id --role user        # one delegation less than alice
python -m guildfs --identity nas.id --data /srv/nas --state /srv/nas-state start nas
python -m guildfs --identity alice.id --state ~/.guildfs-alice start
python -m guildfs --state ~/.guildfs-alice put report.pdf docs/report.pdf
python -m guildfs --identity root.id --state ~/.guildfs-root start
python -m guildfs --state ~/.guildfs-root revoke alice
```

The roles: `member` (read, write, invite, store), `user` (read, write), `peer` (store), `relay`
(store, relay), and, from a founder only, `keeper` (which may relay too), `approver` and `founder`. Put the root key in `[guild]` as
`root = "<key>"` and each member's as `key = "<key>"` in its `[[peer]]` or `[[user]]`.
Certificates last 90 days; running `invite` again on a member's file renews it with the same key.
A founder's own chain never expires. Keep root.id offline: whoever holds it can admit anyone.
Only a founder revokes, and any founder revokes any member, whoever invited it, which cuts off
everyone that member invited too. Each machine can name its files in guildfs.ini
instead (`[machine] peer_identity` for its peer, `identity` for its client). A guild without
`root` derives every key from guildfs.ini's `[identity] seed` and a member's name instead, for
tests and demos, and then whoever knows the seed can act as any member.

### Founders and the charter

A guild may have several founders, each a root of trust, so it does not depend on one key. Their
agreement is the charter, kept in guild.toml and sealed by a majority of them: the copies of each
class, the erasure units, the approvals a Critical deletion needs, the repair delays, the formats
every member shares, and who the founders, keepers and deciders are. Its rules replace the ones
of guildfs.ini: leave them out there, since a machine whose guildfs.ini sets one of them to another
value than the charter's is refused at start, with the key's name.

```toml
# guild.toml
[guild]
root = "<root key>"         # the key the guild is named after

[charter]
version = 1
quorum = 2                  # founders who seal the next charter: a majority
erasure_data = 2            # with erasure_parity: sound only with as many keepers of
erasure_parity = 1          # distinct owners as their sum
critical_approvals = 1
cipher = "aegis"            # also redundancy, codec, chunking, placement, identity, control

[[founder]]
key = "<root key>"          # the root acts only if it is a founder
[[founder]]
key = "<second founder>"
[[founder]]
key = "<third founder>"

# the [[peer]] tables with keeper = true are the charter's keepers, each with owner and region;
# the [[user]] tables with approver = true and the founders are its deciders
```

```sh
python -m guildfs invite f2.id --by root.id --role founder   # a second founder's key
python -m guildfs seal guild.toml --by root.id               # appends root's [[seal]]
python -m guildfs seal guild.toml --by f2.id                 # a quorum: the file now loads
```

A seal covers the charter as the file states it, keepers and deciders included, so any change to
them needs new seals.

A backend refuses a guild file whose charter promises more copies than it has keepers of distinct
owners, needs fewer than a majority of founders to seal the next one, or lacks a quorum of seals.
Approvals of a Critical deletion count only from the deciders it names, and a member record never
adds a keeper, so a member's guild.toml lists every keeper. A member keeps the charter it accepted
in its state directory and takes only the next version, sealed by a quorum of the kept one's
founders; keepers publish the charter they run, and a member that reads a newer one there says so
and takes it at its restart, from its own guild.toml. A member that reads another charter of its
own version, which only a founder sealing twice can make, says that too.

### The TUI

`guildfs tui` is the second client of the backend: a full-screen, keyboard-only view of the guild
on Textual 8.2.8 (`pip install textual==8.2.8`; not yet run on Windows), for a member who would rather
see than type. It finds the backend as the command does (`--setup`, `--state`); when none runs,
its header says so and `S` starts one. It works at 80x24 and follows the terminal's size.
Screenshots of each screen are in [docs/tui/](docs/tui/).

| Key | Screen | Does |
|---|---|---|
| `1` | Guild | the peers (seen now or when last, role, address, region, owner, capacity), the users, this machine's role and its guildfs.ini; `p` `u` `m` pick the tab |
| `2` | Files | files under a prefix (`/`) with version, class, size and health (holders against the class's target); `enter` or `i` a file's history and holders, `p` put, `d` get, `x` delete (asks first), `u` restore |
| `3` | Transfers | the puts and gets started here, live: bytes, rate over the last 5 s, time left; `c` cancels one, `x` clears the finished |
| `4` | Graph | what this machine knows as a graph, drawn or listed (`v`); `f` adds the files and their holders; `m` shows or hides the course's graph methods beside it |
| `?` | Keys | every key |

`r` asks the backend again on any screen, `q` quits (asking first if transfers are in flight).
The Guild screen polls the backend every 5 s while shown (a graph without files, which pings each
peer and waits for no transfer); Files lists when shown, on `r` and after each action; Transfers
asks the backend nothing and samples each transfer every 0.5 s; Graph reads when shown and on
`r`. What this machine does not know shows as `unknown`: the bytes each peer stores, and liveness
as SWIM sees it (`docs/LocalInterface.md`, "Not yet").

The graph and its methods also go into the report: `guildfs graph "" --json > guild.json`, then
`python -m tools.eval.guild_graph guild.json guild.png` draws it with matplotlib and prints the
methods; `guildfs graph "" --dot | dot -Tpng -o guild.png` draws it with Graphviz.

## A local guild of processes (P3)

```ini
# guildfs.ini, the same on every machine here
[redundancy]
# Archive and Critical segments are erasure coded: by default 4 data and 2 parity units, each on a
# keeper of its own (for Critical, in a region of its own), any 4 of which rebuild the segment.
# This guild has three keepers: 2 data units and 1 parity unit, a unit on each.
erasure_data = 2
erasure_parity = 1

[modules]
# path records in this client's state directory; then no member records either
control = local_store
discovery = static_address_book
```

```toml
# guild.toml
[[peer]]
name = "p1"                 # the peer's key derives from its name
host = "127.0.0.1"
port = 7101
region = 1                  # failure domains: region, then owner, then host
owner = 1
capacity = 1073741824
keeper = true               # only keepers hold Archive and Critical units

# ... one [[peer]] table per peer
```

Start one backend per peer with its own `--data` and `--state` (or a guildfs.ini of its own
naming `[machine] peer`, `data` and `state`), and one for the client with `guildfs start`, then
use the other commands from one working directory. `tests/python/test_cli.py` does exactly this
with three peers.

## Path records on the keepers (P4)

With `control = quorum_store` in guildfs.ini's `[modules]`, the default, path records live on
the keepers, quorum-replicated, so every client sees every file; keepers also detect dead peers,
repair lost units after the class's delay, and free deleted files' units once their retention
ends. Every peer checks the units it stores once a day (`[repair] scrub_seconds`), and a damaged
one is rewritten from the other holders. A `get` or `ls` that could not reach a quorum
of a file's keepers still answers, and says that it may be out of date.

```sh
python -m guildfs restore <path>              # undo a deletion within its retention
python -m guildfs rm <path>                    # a Critical file needs 2 approvers (--as at start)
python -m guildfs revoke <name|key>            # a founder revokes a member, from now on
python -m guildfs revoke <peer> --at +2h      # retire a peer: emptied first, out in two hours
python -m guildfs revoke <name> --at start    # a stolen key: nothing it signed is trusted
```

Approvers are `[[user]]` tables in guild.toml (`name`, `approver = true`). Readers check every
manifest's author and approvers against their certificate chains, which the manifest carries.
A revocation is stored on the keepers and read by every peer within a repair scan. From its time
on the member's calls are refused, with the reason, and what it signs is not trusted; what it
wrote before stays, so revoking loses no file. No unit goes to a revoked peer and the keepers
store again what it holds: with a time ahead (`--at +2h`, `+3d`) the peer serves until then, so
it is emptied before it leaves. `--at` with a past date, or `start`, also distrusts what the key
signed since.
Removing a member from guild.toml does not revoke it: its certificate stays valid until it
expires. Revoke it by name first, or by its key afterwards.

## Snapshots, caches, sync and a mount

```sh
python -m guildfs snapshot monday docs/          # every current version under docs/
python -m guildfs snapshot monday --restore      # makes them current again
python -m guildfs snapshot monday --drop         # lets the purge free them
python -m guildfs cache docs/report.pdf laptop   # a copy on a nearby peer
python -m guildfs sync ~/Documents docs/ --watch # two-way, every 5 s
```

`sync` carries regular files. A link to a file is followed and its content synced; a link to a
folder is not followed; a name ending in `.part` is a download in flight and is left alone. A
folder that is missing is an error, and one that is empty where files were synced before is too,
since a folder that is not mounted looks the same: `--emptied` says it was emptied on purpose.

With libfuse 3 found by pkg-config, `cmake --workflow --preset gcc` also builds
`build/gcc/deploy/native/guildfs_mount`, which mounts a guild's files. It is a client of the
backend of `--state` (`.guildfs` by default), over the local interface, so start the backend first:

```sh
build/gcc/deploy/native/guildfs_mount --state .guildfs --class archive /mnt/guild &
fusermount3 -u /mnt/guild
```

A file is written in `--class` (swarm by default) each time it is closed. While it is open for
writing its bytes are in a spool file on disk, in `--spool DIR` (the state directory's `spool/` by
default), never whole in memory, so a file may be larger than the machine's memory; give the spool
a disk with room for the largest file written. A file open for reading is read 4 MiB ahead. The
mount runs on several threads, each call on a connection of its own to the backend; a call while
the backend is stopped fails with an I/O error. A guild keeps no
mode or owner of a file: the mount shows its own and takes a change of them without keeping it, so
`cp -p` works. A file's time is when its version was written, so `rsync -a` into the mount sends
every file again each run (each a new version): give it `--checksum` or `--size-only`. A folder is
a prefix of paths, so one that holds files is moved file by file (`mv` does it by itself); a
file is renamed by the backend with no byte moved (`guildfs mv` does the same), since the new
path names the units the old one named. The
mount makes no hard link and no symbolic link (`ln` and `ln -s` fail with "Function not
implemented"): a guild holds files, not names for other files.

## Encryption, erasure and the mesh (S10, S11, P5)

```ini
# guildfs.ini
[modules]
# aegis by default (AEGIS-256, fast with AES in the processor); xchacha (XChaCha20-Poly1305) or
# plain, which stores units in the clear; in a guild with founders the charter sets it
cipher = xchacha
# erasure by default: Archive and Critical write [redundancy] erasure_data + erasure_parity units
# (4 and 2), 1.5 bytes stored per byte and any two keepers lost survived. replication writes whole
# copies instead ([redundancy] archive_replicas and critical_replicas, 3 and 5): the baseline.
redundancy = erasure
```

```toml
# guild.toml
[[peer]]
name = "home"               # behind a NAT: reached through the relay named here
relay = "vps"

[[peer]]
name = "vps"                # a peer with a public address
relays = true
```

A peer behind a relay parks connections at it and is reached through them; once a direct path
answers, the session moves to it. Peers announce their addresses in signed member records on
the keepers, so a peer missing from someone's guild.toml is still found. A new member's
guild.toml may list only the keepers and, for a peer, its own entry: it reads the other members
from the keepers (a record never adds a keeper), and a peer with `reachable = false` and no
`relay` picks the first member in key order that relays (`relays = true`, or `--role relay`) and
answers. Sessions are sealed with AEGIS-256 whatever the cipher of the units. The NAT scenario runs
unprivileged, in namespaces, with the system's iptables or the one `GFS_IPTABLES` names;
`GFS_NAT_MODE=join` gives the peers and the client the keeper's address alone:

```sh
GFS_NAT_MODE=join deploy/nat/run.sh build/gcc/deploy/native/guildfsd
```

## Demo (P7)

Five peers on one machine, each in a network namespace of its own: three keepers with public
addresses (one relays), a storage peer on a 2 Mbit link that drops off for a while every round,
and a keeper behind an emulated NAT, reached only through the relay. A client writes a file of
each class, encrypted, and reads every one back each round. It needs the gcc preset, the venv's
Python (for Rich) and, as the NAT scenario, iptables:

```sh
cmake --workflow --preset gcc
GFS_IPTABLES=<iptables-nft> GFS_PYTHON=$PWD/third_party/venv/bin/python3   deploy/demo/run.sh build/gcc/deploy/native/guildfsd cli 3
```

## Evaluation (P6)

```sh
tools/eval/run_all.sh                  # builds gcc, then writes eval/results.{json,md}
python -m tools.eval.run_all --runs 1 --only benches throughput   # a quick subset
```

Each measure is the median and range of 5 runs: placement and routing ablations (the bench
programs), throughput and stored bytes per redundancy scheme and cipher, the time to protect a
lost holder's files again per repair delay, relayed against direct transfers through two
emulated NATs, and repair over 20 Mbit uplinks against Architecture §14's estimate.

## Cluster deployment on the course Slurm cluster (P4)

The cluster has no CMake, so it runs `guildfsd`, built here and copied over with the scripts
(`deploy/slurm/`, `tools/make_guild.py`), at the copy's root; the guildfs command runs there with
`--json` on the system's Python, which lacks Rich:

```sh
deploy/slurm/launch_guild.sh --peers 6 --nodes 3 --non-keepers 1 --time 00:05:00
cat ~/guildfs-run/<job>/report.json
```

## Checks

```sh
export PATH=$PWD/third_party/venv/bin:$PATH
python -m tools.style --check
cmake --preset clang && cmake --build build/clang --target libsodium_build
git ls-files '*.cpp' | grep -v '^fuzz/' | xargs clang-tidy -p build/clang --quiet
ruff check . && ruff format --check . && mypy tools tests/python tests/sim cli/guildfs
python -m unittest discover -s tests/python -t .
python -m tools.check_budget
python -m tools.lint_includes            # module-boundary linter
python -m tools.gates.p0                 # writes gates/P0.json
python -m tools.gates.p1                 # writes gates/P1.json; fuzzes two decoders for 10 minutes
python -m tools.gates.p2                 # writes gates/P2.json
python -m tools.gates.p3                 # writes gates/P3.json; 100 TSan runs of the dataset matrix
python -m tools.gates.p4                 # writes gates/P4.json; fuzzes three decoders for an hour
python -m tools.gates.p5                 # writes gates/P5.json; runs the NAT scenario
python -m unittest discover -s tests/sim -t .   # use-case scenarios through the guildfs command
python -m tools.matrix [--sample N] [--quick] [--only IDS] [--jobs N]   # build/matrix/report.md
python -m tools.matrix.network           # the NAT modes of the matrix (Linux)
```

`tools/matrix/properties.md` lists what the matrix certifies and on which configurations.

## Repository layout

```
core/          the C++ core: common/, wire/, manifest/; one directory per module, each an api.hpp
               with its implementations below (placement, routing, redundancy, codec, cipher,
               identity, control, storage, transport, discovery, chunking, write, fetch, liveness,
               repair); file/ and net/ for the OS; charter/, guild/; engine/ (the orchestration);
               registry/ (the one place that names implementations)
app/           the backend's bridge: guildfs.ini, guild.toml, the local interface
cli/guildfs/   the guildfs command, and tui/, the TUI (pure Python clients of the backend)
deploy/        native/ (guildfsd, the FUSE mount), systemd/, slurm/, nat/, demo/, mixed/
tests/         unit, conformance, integration, python, sim (scenarios), support
bench/         microbenchmarks, bench_guild, sim/ (the routing simulator)
fuzz/          one target per decoder of network bytes
tools/         check_budget, coverage, lint_includes, gates/, eval/, matrix/, make_guild
docs/          Architecture, Roadmap, Instructions, decisions, LocalInterface, tui/ screenshots
gates/ eval/   gate reports and evaluation results
guildfs.ini    the reference setup, every key with its default
```
