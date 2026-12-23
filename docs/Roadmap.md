# GuildFS Roadmap

Twelve weeks, 2026-09-29 to 2026-12-21. This project replaces the final exam; there is no second attempt at the deadline, so the roadmap is written to degrade gracefully rather than fail outright: each phase past P3 states what to freeze and what to cut if it runs late. Every phase builds on the designs listed in Architecture §2; a phase that has to invent a mechanism records why in `decisions.md`.

**Rule:** a phase is complete only when **every** exit gate passes. A gate is binary: it passes or it does not. The next phase does not start until the current one is complete, except where noted.

Each gate is checked by a script in `tools/gates/`, and the result is committed as `gates/P<n>.json`. A gate that cannot be checked by a script must be rewritten until it can.

---

## P0: Foundations (week 1)

**Deliverables**
- CMake project with the module graph as targets; `core/common/` (`Result<T>`, assert and build configs ported from Scavenger; config, clock, vocabulary types). Ring buffers and the MPSC queue arrive with their first user (P3).
- Every interface from `Architecture.md` §3 exists as an `api.hpp` with no logic, plus a conformance suite (empty implementation table for `IControlPlaneBackend` until P4).
- `app/compose.cpp` (since moved to `tests/support/smallest_guild.cpp`) wires the smallest possible guild: `InMemory` storage, `RoundRobin` placement, `GreedyNearest` routing, `ReplicationScheme(1)`, `Raw` codec, `FlatAcl` identity, `InProcess` transport, no control plane; `engine/` holds the node and the segment read/write path.
- The include-path linter (`tools/lint_includes.py`), the budget check, CI on Linux (GCC and Clang) and macOS, doctest, a fuzz target for the one P0 parser (unit references).

**Exit gates**
- [x] CI is green with `-Wall -Wextra -Wpedantic -Werror` on all configured compilers.
- [x] ASan, UBSan and TSan jobs run and pass on the (still nearly empty) test suite.
- [x] Every interface listed in Architecture §3 has an `api.hpp` and a compiling conformance-test stub.
- [x] The smallest-possible guild from `compose.cpp` (now `tests/support/smallest_guild.cpp`) starts, stores one unit, and reads it back.
- [x] The include-path linter fails a deliberately planted cross-module include, then passes once it is reverted.

---

## P1: Identity and manifest (weeks 2 to 3)

**Deliverables**
- `identity/`: `DelegationChain` (certificates after SPKI and UCAN, attenuation, revocations as a grow-only set) and `FlatAcl` (test baseline).
- `manifest/`: version manifests, tombstones, version vectors; unit hashes and the plaintext hash checked on read.
- libsodium, fetched pinned and hash-checked (and honouring `GFS_DEPS_DIR`); a wall clock in `common/` for certificate validity; peers get real Ed25519 keys in place of P0's numbered stand-ins.
- Certificate and manifest fuzz targets.

**Exit gates**
- [x] The `IIdentityBackend` conformance suite passes for both `DelegationChain` and `FlatAcl`.
- [x] Property test: 10⁴ randomly generated delegation chains never grant a capability, layer, or depth the issuer did not itself hold.
- [x] Expired, revoked, and forged certificates are all rejected, by directed test and by fuzzing.
- [x] The certificate and manifest decoders each survive 10 minutes of fuzzing in CI (1 hour before the P4 gate) with no crash or sanitizer finding.
- [x] Chain verification at `MAX_DELEGATION_DEPTH` costs at most 10 µs (median, benchmarked).

---

## P2: Placement and source routing (weeks 4 to 5)

This phase contains the two graded algorithms. It must be complete before the storage engine that depends on them.

**Deliverables**
- `placement/`: GCRUSH and `RoundRobin`, both behind `IPlacementStrategy`.
- `routing/`: POR (the routing rule and P² quantile ported from Scavenger `por/`, re-scoped to peer selection) and `GreedyNearest`, both behind `ISourceRouter`.
- `sim/`: topology- and churn-driven simulator (ported pattern from Scavenger `sim/`).

**Exit gates**
- [x] The `IPlacementStrategy` conformance suite passes for GCRUSH and `RoundRobin`.
- [x] With `R = 5` and at least 5 failure domains, GCRUSH selects 5 distinct top-level domains in 100% of 10⁵ simulated placements. (`RoundRobin` is not required to pass this: its failure rate here is the baseline the report cites.)
- [x] Adding one average-weight peer remaps at most 2× the ideal `1/N_peers` fraction of existing shard placements, averaged over 20 trials.
- [x] The `ISourceRouter` conformance suite passes for POR and `GreedyNearest`.
- [x] With 2 candidate source peers and stationary simulated bandwidths, POR's long-run fetch split is within 2% of the max-min fair split; a designed scenario exists where `GreedyNearest` is measurably worse, and the gap is reported.
- [x] A routing decision costs at most 5 µs (median) with 10 candidate peers.
- [x] Placement and routing are deterministic: the same seed and topology epoch yield identical decisions and logs.

**If a gate fails:** sweep the routing potential's sharpness parameter first, as Scavenger's P2 did for `ETA_SCALE`. If a gate still fails, record the measured value and the analysis in `decisions.md`, and continue: that becomes a report section, not a blocker.

---

## P3: Local multi-process storage engine (weeks 6 to 7)

**Deliverables**
- `storage/`: `LocalDisk` next to P0's `InMemory`.
- Stubs stay stubs (Architecture §3.1): `Raw` codec, `Plain` cipher.
- `transport/`: `TcpDirect` with the authenticated session handshake (Architecture §12.2; frames stay unencrypted, the v1 stub of §3.1), next to P0's `InProcess`.
- `discovery/`: `StaticAddressBook`.
- `control/`: `LocalStore` (one process, tests only); `common/` bounded queue with its TSan stress tests.
- `guild.toml` read by the composition root; bindings and the `guildfs` CLI (`put`, `get`, `ls`, `rm`, `history`, `status`).
- Several `guildfs` processes on one machine over loopback.

**Exit gates**
- [x] A dataset matrix (small files, one large file, a sparse binary) round-trips byte-identically through `LocalDisk` and `InMemory`.
- [x] Every stored unit is verified by its unit hash on read and on scrub; a flipped byte is detected and the read succeeds from another holder.
- [x] A Critical write blocks until `R` distinct-domain placements acknowledge, checked against topologies with exactly `R` and `R + 1` domains.
- [x] TSan reports zero data races across 100 runs of the dataset matrix.
- [x] **Modularity gate:** swapping `RoundRobin` for GCRUSH, or `GreedyNearest` for POR, in `guild.toml` alone (no source change) still gives a correct, byte-identical round trip.

---

## P4: Metadata, fault tolerance and cluster deployment (weeks 8 to 9)

**Deliverables**
- `control/`: `QuorumStore`: path records as multi-value registers with version vectors, quorum reads and writes on keepers, read repair (Dynamo, Garage; Architecture §13.2); layouts versioned by epoch (Ceph, Garage). Gossip of layouts and peer descriptors is still open (Architecture §3.1): the layout is guild.toml's.
- Liveness by SWIM probes, direct and indirect, each peer keeping its own view; repair driven by each segment's primary after the class's repair delay. Hinted handoff is deferred (Architecture §3.1): a write to an unreachable target goes to the next GCRUSH candidate.
- Tombstones with retention; multiple approvals for Critical deletion.
- `deploy/`: Slurm job scripts for a multi-node guild on the course cluster, and `guildfsd`, a native peer and JSON client for hosts that cannot build the Python module.

**Exit gates**
- [x] The `IControlPlaneBackend` conformance suite passes for `QuorumStore` and `LocalStore`.
- [x] Two clients writing the same path concurrently, under every interleaving the test harness generates, never lose an acknowledged write: both versions are readable as siblings.
- [x] Partitioning the keepers (one side without a quorum) makes writes on that side fail and never corrupts a record; after healing, reading each record repairs every replica of it.
- [x] Killing a keeper that holds units of a Critical file: nothing is repaired before `REPAIR_DELAY_CRITICAL` (scaled down in tests), then the target is restored; the time is measured and reported.
- [x] A guild of at least 4 peers runs across at least 3 Slurm-allocated compute nodes (`intro-new01` to `06`), launched with `srun`, and at least one peer holds no `KEEPER` grant and is provisioned no differently from the others (Architecture §0).
- [x] A deleted file is unreadable at once and freed only after its retention period; it is restorable before that.

**If this phase is not complete by week 9:** freeze `QuorumStore` without read repair (quorum reads still give correct answers; anti-entropy is deferred anyway) and continue. Erasure coding (P8) is cut first.

---

## P5: The mesh (week 10)

The hardest part to get right in practice (Architecture §12). Built from Syncthing, Tailscale, libp2p and Nebula designs rather than invented.

**Deliverables**
- `discovery/`: `Rendezvous` (signed address records registered with keepers that have a public address).
- `transport/`: `MeshTransport`: parallel attempts over direct and relayed paths, keeping the first handshake that completes; `RELAY` peers forwarding authenticated sessions; upgrade from relayed to direct while connected.
- `deploy/nat/`: network-namespace scenarios with `iptables` masquerading (endpoint-independent and symmetric NAT) and `tc netem`.

**Exit gates**
- [x] The `IPeerDiscovery` conformance suite passes for `StaticAddressBook` and `Rendezvous`; the `ITransport` suite passes for `MeshTransport` (built as `TcpDirect` with relays, `decisions.md`).
- [x] Two peers behind two different emulated NATs, symmetric included, exchange a segment through a relay with no configuration beyond the rendezvous keeper's address (`GFS_NAT_MODE=join`: each lists the keeper and itself, reads the member records and picks its relay).
- [x] A relay cannot impersonate either end: a session whose handshake signature does not match the expected peer key is refused.
- [x] When a direct path becomes available, a relayed session moves to it without failing an in-flight read.
- [x] Relayed transfers load the relay's uplink in POR's resource model, and a read with a direct and a relayed source prefers the direct one when their capacities are equal.

**If this phase is not complete by week 10:** ship `TcpDirect` with `StaticAddressBook`, which runs unchanged over an existing overlay (WireGuard, Tailscale, Nebula; Architecture §12.6), and report the mesh as partial.

---

## P6: Performance and evaluation (week 11)

Review, profiling and improvement loops, in the data center and over the WAN alike (`decisions.md`, 2026-11-23): measure, find what costs the most, change it, measure again in both settings, keep the change only if one improves and the other does not get worse. Everything is tested locally before any run on the course cluster.

**Deliverables**
- Measurement: `bench/bench_guild` for the data center (many concurrent clients, multi-GB files) and the namespace scenarios for the WAN (`deploy/nat/`, `tools/eval/uplinks.sh`), each profiled.
- The Windows port: one shared core, with sockets and poll, durable writes and file locks behind small interfaces, one implementation per OS chosen by the build; built and tested natively with MinGW.
- The optimisations the measurements point to, each with its before and after in both settings.
- A Spark connector (a Hadoop `FileSystem`, reporting block locations) and the TUI (Textual, within its 2,000 lines).
- `tools/eval/run_all.sh`: regenerates every figure and table.
- Figures and tables for the report, run locally, on the emulated NAT networks and, once everything passes locally, on the cluster, Spark on GuildFS against HDFS.

**Done (2026-11-24; numbers in `decisions.md`)**
- [x] Structure: `guildfs.ini` for a machine and `guild.toml` for the guild; a background backend, `guildfsd`, with a local interface (`docs/LocalInterface.md`); the CLI and the TUI as pure Python clients of it.
- [x] Modules: no module includes another (lint and CMake); `chunking`, `liveness`, `write`, `fetch` and `repair` are modules with a baseline each; the engine orchestrates behind `engine/api.hpp` and `engine/roles.hpp`; `core/registry/` is the one place that names implementations; `app/` is a bridge of 1,262 lines.
- [x] The Windows port: `core/file` and `core/net` with `posix/` and `windows/` implementations; the core, the backend and the command build and pass natively with MinGW; a guild of one Linux and one Windows peer exchanges files (`deploy/mixed/run.sh`).
- [x] Measurement and optimisation in the data center (`bench_guild` on distinct data): writes from 54 to 131 MB/s for one client and from 15 to 508 for eight; OpenMP on the loops that only compute; one client shared by many callers; the record store as a log; hedged fetches (`fetch/dynamic`) as the default; sessions sealed with AEGIS-256 and a third cipher, `aegis`.
- [x] The TUI (five screens, 19 tests) and the guild as a graph (`guildfs graph --json|--dot`, a PNG through `tools.eval.guild_graph`) with the course's graph methods.
- [x] The concept of Architecture §0.1: founders as several roots of trust; invitations by any member with the right, never giving more than they hold; keepers and deciders counted only when the guild names them; the charter (`core/charter/`) read from `guild.toml`, with `guildfs seal` and `guildfs invite --role founder`.
- [x] The matrix tester (`python -m tools.matrix`), on the configurations and properties of `tools/matrix/properties.md`.

**Done on the night of 2026-11-24 (decisions.md has each with its numbers)**
- [x] The ceiling is 11,000 lines for a configuration's `core/` code (the user); the submitted configuration and the largest are under it.
- [x] The WAN side: the NAT and uplink scenarios with numbers, `eval/results.md`; a 4 s stall of a second session through a relay found and fixed.
- [x] The charter kept in the state directory and taken only if it `succeeds`; revocation by any founder.
- [x] Selective repair, a conformance suite for both scans, the include rule for the shared formats applied to every interface.
- [x] The graph's accessors (path, rate and delay, liveness, bytes held), `guildfs events`.
- [x] Matrix: S3, S5, P1 (the suite natively on Windows), P2 (a mixed guild), the NAT runner taking a configuration, a sampled matrix inside the full check.
- [x] A `[tuning]` section in `guildfs.ini` (13 keys); members whose settings disagree are warned of in a guild without a charter; long-running clients read the member records again.
- [x] The data path: a keyed hash that streams, the segment key from piece hashes on several cores, a put that prepares the next segment while it stores one, copies removed, acknowledgements that travel back along a chained put.
- [x] The submission profile and its script (`python -m tools.submission`).
- [x] The evaluation as one command with its models: scaling (Amdahl, Gustafson), COST, concurrency over the WAN, declustered recovery, the repair window against MTBF, the tuning keys.

**Left**
- [x] The charter published on the keepers; a joiner learning the other keepers' addresses; a machine whose `guildfs.ini` sets a rule the charter fixes to another value refused at start (2026-11-25).
- [ ] Spark: the `spark/` connector, Spark through the mount, WordCount and PageRank against HDFS (needs the Spark archive).
- [ ] The codec's advanced implementation (needs the LZ4 sources in `third_party/deps`).
- [ ] Windows: the TUI (needs Rich and Textual in the Windows Python), a WinFsp mount.
- [x] N2 done (2026-11-25, the `upgrade` mode of `python -m tools.matrix.network`); S4 waits for Spark. The original item: Matrix: N2 (a relayed session moving to a direct path during a read), S4 (with Spark).
- [ ] The mount as a client of the backend.

**Exit gates**
- [x] One command regenerates every table from scratch (`python -m tools.eval.run_all`); the figures are the user's, from `eval/results.json`.
- [x] Every result reports the median and spread of at least 5 runs.
- [x] Every ablation (placement strategy, routing strategy, redundancy scheme if P8 landed, repair delay, relayed versus direct) has a result, positive or negative.
- [x] Repair time is measured with uplinks limited to home values (`tc`), and the result is compared with Architecture §14's estimate (`eval/results.md`).

---

## P7: Report and demo (week 12)

**Exit gates**
- [ ] The report cites, for every mechanism, the system it comes from (Architecture §2), and states which claims are proven, which are measured and which are assumptions (independent failures behind `P(loss)`; the bound of Aspnes et al., which assumes known costs).
- [ ] A clean clone, following only the README, builds and runs a demo guild locally and through the provided Slurm scripts.
- [x] Run on 2026-11-25 (`deploy/demo/run.sh`, three rounds): every file read back intact. The original item: The demo mixes heterogeneous peers, including a deliberately unreliable one (throttled, disconnected at intervals) and one behind an emulated NAT, with no special provisioning beyond capability grants, and stays correct.
- [ ] Every open issue is closed or listed under the known limitations of Architecture §14.

---

## P8: Stretch (parallel with P5 to P6, cut first)

Stubs and deferred features of Architecture §3.1 are replaced here, only once P4 is complete: erasure coding first, then the real cipher and session encryption, then compression, rarest-first and anti-entropy.

Built: erasure coding (S11), the cipher (`xchacha` and `aegis`, S10 and 2026-11-24) and session encryption (AEGIS-256, session version 4). Not built: compression (the codec is still `raw`), rarest-first, anti-entropy.

### Erasure coding

Starts only once P4 is complete.

**Deliverables**
- [x] `redundancy/erasure/`: systematic Reed Solomon over GF(256) behind the existing `IRedundancyScheme`, no change to any caller.

**Exit gates** (no script in `tools/gates/` checks them yet)
- [ ] `decode(encode(x)) == x` for the dataset matrix, for every subset of `k` surviving units out of `k + m` (exhaustive for `RS_K = 4, RS_M = 2`, sampled for larger).
- [ ] Files written with `ErasureScheme` and with `ReplicationScheme` both read back through the unmodified read path.
- [ ] Storage overhead and repair traffic against `P(loss)` are reported for both schemes at a matched durability target.
