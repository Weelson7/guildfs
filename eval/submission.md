# Submission

Written by `python -m tools.submission` on 2026-12-14, commit 13cebca.
The tree is `build/submission/guildfs/`, built with the `submission` preset (gcc, GFS_BASELINES and GFS_TESTS off). It ships no C++ tests: they are written against the baselines.

| Module | Implementations | Code lines |
|---|---|---|
| charter | (shared) | 237 |
| chunking | gear | 50 |
| cipher | aead | 110 |
| codec | raw | 37 |
| common | (shared) | 792 |
| control | quorum_store, local_store | 1028 |
| discovery | rendezvous, static_address_book | 199 |
| engine | standard | 3296 |
| fetch | dynamic | 249 |
| file | posix, windows | 192 |
| guild | (shared) | 233 |
| identity | delegation_chain | 675 |
| liveness | swim | 101 |
| manifest | (shared) | 363 |
| net | posix, windows | 192 |
| placement | gcrush | 116 |
| redundancy | erasure, replication | 222 |
| registry | (shared) | 583 |
| repair | selective, standard | 540 |
| routing | por | 257 |
| storage | local_disk | 268 |
| transport | tcp_direct | 975 |
| wire | (shared) | 172 |
| write | chain | 52 |
| **core/ total** | | **10939** |

Apart: app/ 1407 lines, the TUI 1435 Python lines.

## Left out

- tests/ (C++ and Python tests, the scenarios)
- bench/, fuzz/, gates/, eval/
- tools/ but the benchmarks (eval/lan.py, eval/hdfs.py), install_third_party.sh, requirements.txt
- bench/ but the routing simulator and its benchmark; tests/ but the fixtures that benchmark uses
- docs/ but the two pages written for the submission (docs/submission/)
- deploy/demo, deploy/mixed, and of deploy/slurm all but the benchmarks' jobs
- comments, but one line above each function that is not trivial (tools/trim_comments.py)
- core/chunking/fixed
- core/cipher/plain
- core/codec/lz4
- core/fetch/static
- core/identity/flat_acl
- core/liveness/heartbeat
- core/placement/round_robin
- core/repair/full
- core/routing/greedy_nearest
- core/storage/in_memory
- core/transport/in_process
- core/write/direct

## Proof

| Step | Result | Seconds | Note |
|---|---|---|---|
| comments | ok | 0 | 159 files trimmed |
| style | ok | 21 |  |
| ruff | ok | 0 |  |
| python | ok | 0 |  |
| configure | ok | 2 |  |
| build | ok | 58 | guildfsd and guildfs_mount |
| binary | ok | 0 |  |
| mount binary | ok | 0 |  |
| simulator | ok | 0 |  |
| spark jar | ok | 1 |  |
| windows binary | ok | 0 | bin/guildfsd.exe |
| benchmark | ok | 37 |  |
| quickstart | ok | 10 |  |
| refuses a baseline | ok | 0 | {"error": "/home/weel/gfs-final/build/submission/baseline.ini: this build holds no baseline of placement"} |
| scenarios | ok | 84 |  |
| nat | ok | 6 |  |
