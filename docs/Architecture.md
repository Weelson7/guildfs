# GuildFS Architecture

Version 2. This document is the reference for what the system is. `Roadmap.md` says in which order it is built, `Instructions.md` says how, and `decisions.md` records every deviation and every design adopted from another system. References in brackets, like [GFS], are listed at the end.

**Guiding rule: take what already works.** Almost every mechanism below comes from a system that has run in production or has been published and measured. §2 lists each one, what GuildFS takes from it, and where. A mechanism invented here has to say why nothing existing fits.

---

## 0. Positioning

GFS [GFS] and HDFS [HDFS] give one organisation one filesystem across thousands of machines: files cut into chunks, replicated across machines, located by a small coordinating service, repaired when a machine fails. They assume one owner, one datacenter, uniform hardware, a trusted internal network and an operations team. BitTorrent [BT] needs none of that, but it has no permissions, no versions and no durability: a file lives only while people keep sharing it.

GuildFS sits between the two, for a specific scale: a **guild** of about 5 to 50 machines with independent owners but one social or organisational bond (a lab, a studio, a club, a small company), where at least a few machines stay on (a NAS, a VPS, a lab server). The desktops and laptops add cache and bandwidth; the always-on **keepers** carry durability. It does not aim at internet scale, like BitTorrent, or datacenter scale, like GFS.

| GFS/HDFS assumes | GuildFS assumes instead |
|---|---|
| One owner for every machine | Independently owned machines, admitted by cryptographic delegation (§6) |
| Trust from being inside the network | No trusted network: every request carries a verifiable capability [ZT] |
| Uniform, always-on hardware | Heterogeneous peers with capacity weights; durability counts on keepers only (§8) |
| A dedicated master | No leader at all: metadata is quorum-replicated on keepers (§13) |
| Direct IP reachability | Peers behind NAT, reached through a mesh of discovery and relays (§12) |
| An operations team | Repair and rebalancing are automatic; keepers are a granted role, not provisioned hardware |

The closest existing systems are Tahoe-LAFS [Tahoe] (erasure-coded storage over friends' machines) and Garage [Garage] (geo-distributed storage for self-hosters). GuildFS adds per-file storage contracts (§8), layered delegated permissions (§6), and an explicit peer-to-peer mesh (§12), and it takes most of its mechanics from them.

## 0.1 The concept

Everything below derives from this section. A design choice that contradicts it is wrong, or this section is.

Status on 2026-11-25: built are the founders as several roots of trust, invitations by any member, the collective roles counted only when the guild names them, the charter read from `guild.toml`, sealed and enforced at start, a member keeping the charter it accepted and taking a newer one only from a quorum of the old one's founders, revocation of any member by any founder, from a time the founder signs, and the charter published on the keepers, from which every member learns that a newer one was sealed (§6.5). Not built: a running member taking that charter; it does so at its restart, from its own `guild.toml` (§14).

### What a guild is

A guild is a group of people bound by trust who pool their machines to keep each other's files. Nobody owns it, and nobody operates it.

- **Membership is by invitation.** Any member may invite another, with rights no greater than their own. The chain of invitations is the membership (§6).
- **A member is a person, and machines are their devices.** A person's key enrols their machines, so what one person owns is known from who enrolled it.
- **The rules belong to the guild.** What an Archive is, who keeps the guild's data, who decides: no member sets these alone. They are written in the charter.

### What a filesystem promises

Four promises, and each must hold without trusting any one machine:

| Promise | Meaning | How a guild keeps it |
|---|---|---|
| Naming | A path leads to one file, and a listing shows what exists | Path records on a quorum of keepers (§13); a read of a path with concurrent versions returns the newest and says there were others |
| Integrity | A read returns what was written, or an error, never wrong bytes | Content named by its hash, manifests signed by their writer (§5) |
| Durability | What was acknowledged stays, through the failures the class claims to survive | Copies on keepers of distinct owners, repaired after a delay (§8, §13.5) |
| Access | Only those allowed read, write or delete | Rights carried by the invitation chain, checked by every peer (§6) |

GuildFS stores whole versions of files under paths. It is not POSIX: there is no write in place, no lock, and a rename is a new record over the same units and a tombstone, not one step. §14 lists what follows from that.

### The charter is the cluster map

A distributed store must agree on a few things: which machines carry the data, how many copies a file gets, who may change either. GFS and HDFS give that to a master; Ceph to monitors that run Paxos over a cluster map [Ceph]. A guild has neither a master nor an operations team. It has founders.

The things that need agreement change at human speed: a keeper joins or leaves a few times a year, a rule perhaps never. So GuildFS does not run a consensus protocol. The agreement is a document, the **charter**, signed by a quorum of the guild's founders:

- the rules: the copies of each storage class, the erasure parameters, the delay before repair, the approvals a Critical deletion needs (the retention of deleted files is still a constant, not a rule of the charter);
- the formats every member must share: cipher, redundancy, codec, chunking, placement, identity, control;
- the collective roles, by key: the **founders** and how many of them must sign, the **keepers** with the owner and region each belongs to, the **deciders**;
- a version number: a charter replaces the one before it when a quorum of that one's founders signed it. Each member keeps the charter it accepted and applies this check (`succeeds`) to the next one its `guild.toml` holds; the keepers publish the newest one, so a member learns it was sealed (§6.5).

The charter is the cluster map. Every member holds the same one, and it is small. From it and a path, any member computes where a file's units and its record live (§7), with no lookup and no server to ask. Its version is meant to be the epoch that layouts carry (§13.4); today that epoch is still the guild file's own.

What this buys, on every operation:

- **No coordination on the data path.** A read or a write never waits for a leader, an election or a membership service. Agreement was reached before, by signatures, and is checked by arithmetic.
- **No vote can be forged by inviting.** A quorum of keepers, a count of approvals and a spread over owners are counts of keys. If a right that is a vote could be delegated, one member could mint the keys to win it. So rights are of two kinds (below), and votes are counted only over keys the charter names.
- **A guild outlives its founder.** Founders are several keys, each a root of invitation chains. A quorum of them replaces a lost or stolen one by signing the next charter; one stolen key signs nothing alone.

### Core and edge

The charter splits a guild's machines in two tiers, and each is built for what it is.

- **The core: the keepers.** A few machines that stay on, vouched by the founders, with known owners and regions. They carry every durable copy and every path record. Among themselves they are a small data center: a fixed set, direct paths, placement by computation, writes in a chain, and the performance work of §10 and §13 applies to them as it would to HDFS.
- **The edge: everyone's devices.** Laptops, desktops, machines behind a NAT. They join by invitation alone, with no change to the charter. They read, write, cache and relay, over whatever path reaches them (§12), and nothing durable depends on them.

So a guild is a small data center owned by nobody, with an edge. Durability and metadata never wait for the edge; the edge never needs the core's permission to come and go.

### Rights and roles

| Kind | Which | How it is held |
|---|---|---|
| Personal rights | read, write, invite, store | By certificate. Any holder with invite passes on what they hold or less (§6.2). Exercised alone, so delegation harms nobody else. |
| Collective roles | founder, keeper, decider | By name in the charter. Changed only by a quorum of founders. Each is a vote: on the charter, on a record's quorum, on a Critical deletion. |

A storing device that is not a keeper holds copies as a cache or as swarm content (§8): it adds speed, and no promise rests on it. Storing is a contribution, not an obligation: an audit (§13.5) finds a holder that stopped holding, and repair moves its units.

### What every setting belongs to

| Level | Decides | Where |
|---|---|---|
| The guild | What is promised, and what all must share | The charter, in `guild.toml` |
| The member | What they do with their rights | Their commands |
| The machine | How it serves, never what is promised | Its `guildfs.ini` |

### Performance rules that follow

1. Anything on the path of a read or a write is computed locally or costs one round trip to a machine that holds the bytes.
2. Agreement happens before the data path, by signature, never on it.
3. A check that repeats is made once and remembered: a chain is verified on its first request and cached (§6.2), a session is authenticated once (§12.2).
4. The core is sized and measured as a data center; the edge is measured over the WAN. A change must gain in one and not lose in the other.

## 1. Objective

Keep each file's declared durability at the lowest repair traffic, and serve reads from the fastest live source.

For an object stored as `n` units, of which `k` reconstruct it (`k = 1` for replication), placed in `n` distinct failure domains that are each lost with probability `p` within a repair window, if domains fail independently:

```
P(loss) = Σ_{i=0}^{k-1} C(n, i) · (1−p)^i · p^(n−i)
```

This is a lower bound, not a prediction. Measured storage systems lose data mostly through **correlated** failures [Nath] [Ford]: machines of one owner leave together, one ISP goes down, a whole time zone sleeps. GuildFS therefore makes the correlated causes explicit failure domains (§7.1: region, owner, host) and places units across them, so that `p` applies to domains that really are close to independent. The formula is used to compare configurations, and the report states its independence assumption.

Four levers:

1. Spread units across domains whose failures are as independent as possible.
2. Repair before losses accumulate, without repairing mere temporary absences (§13.5).
3. Read from the fastest live holder, and move away from slow or vanished ones (§10).
4. Move as little data as possible when membership changes (§7.4).

## 2. Prior art, and what GuildFS takes from it

| System | What GuildFS takes | Where |
|---|---|---|
| GFS [GFS], HDFS [HDFS] | Large fixed segments (64 MiB), replicas on distinct failure domains, re-replication priority by how many replicas remain | §5.3, §7, §13.5 |
| Ceph / CRUSH [CRUSH] [Ceph] | Placement computed from a small weighted map of failure domains, no lookup table; straw2 weighted choice; epochs of that map; the primary replica drives recovery | §7, §13.4, §13.5 |
| Tahoe-LAFS [Tahoe] | Encrypt before erasure coding, so storage peers and repairers never read plaintext; capabilities as the access model; "servers of happiness": a write succeeds only if units land on enough distinct servers | §5.4, §6, §8 |
| Garage [Garage] | Zones as failure domains for self-hosted peers; no consensus protocol, metadata replicated with quorums; old and new layouts both readable during a layout change | §7, §13 |
| Dynamo [Dynamo], Riak, CRDTs [CRDT] | Quorum reads and writes, version vectors, concurrent writes kept as siblings, hinted handoff, read repair and Merkle anti-entropy | §11, §13 |
| SWIM [SWIM] | Failure detection by gossip with indirect probes, so one bad link does not declare a peer dead | §13.3 |
| Google availability study [Ford], correlated failures [Nath], copysets [Copysets] | Wait before repairing (most unavailability is transient); count correlated failures; copysets as an alternative placement | §1, §13.5, §14 |
| BitTorrent [BT] [BEP5] [BEP52] | Content verification by hash; rarest-first fetching for swarm content; peers identified independently of addresses | §8, §10.3 |
| Storj [Storj] | Repair only when available units fall to a threshold, not at the first loss | §13.5 |
| Syncthing [Syncthing] | Peer identity is a public key; local discovery by LAN broadcast; global discovery servers; relays when no direct path exists | §12 |
| Tailscale [TSNAT], WireGuard [WG], ICE [ICE] | Try every path in parallel and keep the best; always-available relays (DERP) with upgrade to direct; key-based peer identity | §12.4 |
| libp2p [libp2p] | Circuit relay and direct connection upgrade; peer ids from keys; the mesh as a swappable layer | §12 |
| Nebula [Nebula] | Certificate-based overlay with "lighthouse" rendezvous peers; groups in certificates, like GuildFS layers | §6, §12.3 |
| SPKI [SPKI], macaroons [Macaroons], UCAN [UCAN] | Delegation chains in which each link can only narrow the authority it received | §6 |
| Zero Trust [ZT] | No network location is trusted; every request is authenticated and authorised | §6, §12 |
| MapReduce [MapReduce] | Workers pull the next task when free; backup tasks for the stragglers at a job's end, the first copy to finish winning | §10.1 |
| Storm [Storm] | Completion tracked by acknowledgements that travel back to the source, not by asking each worker | §11.2 |
| Aspnes et al. [Aspnes] | The exponential-potential rule behind POR source routing | §10.2 |
| Efraimidis and Spirakis [ES] | Weighted random sampling used by GCRUSH's straw2 choice | §7.2 |
| libsodium | Signatures, key exchange, authenticated encryption; no hand-rolled cryptography | §5.4, §6, §12.2 |

**Considered and not taken, with the reason:**

- Raft or Paxos for metadata [Raft]. Garage and Dynamo show that a file store does not need a leader; a leader-based log is also what makes partitions dangerous for a guild whose links are home connections. §13 replaces it with quorums and CRDTs.
- A Kademlia DHT [Kademlia] for discovery. At 5 to 50 peers, a rendezvous at the keepers (Syncthing, Nebula) is simpler and faster. A DHT stays a later alternative behind the same interface.
- Economic incentives (Storj, Filecoin). A guild relies on its members' bond, like Tahoe's friendnets. §14 states this as a limitation.
- Building a custom reliable UDP transport now. UDP is what NAT hole punching needs (§12.5), but v1 gets full connectivity from relays over TCP first.

## 3. Module boundaries and interfaces

**This is a hard requirement.** Every module that embodies an algorithm or a policy is defined by an abstract interface (`api.hpp`, no logic) and has at least one implementation behind it. A module never includes another, not even its interface: an implementation sees its own `api.hpp` and what lies below every module (`common/`, `wire/`, `manifest/`, and the OS modules `file/` and `net/`), and what it needs from another module is handed to it as small functions it declares itself, by the registry: a `QuorumStore` gets a function that calls a keeper and one that places a key's replicas, a `RecordReplica` and `Rendezvous` one that asks the identity backend, `Rendezvous` the member records' keys, reads and writes, and `TcpDirect` a peer's addresses. The fixed pipeline (`engine/`) is the orchestration layer: it sees interfaces only, is the one place that knows several modules, and hands each the functions it needs from the others (a writer gets the transport's call and the signed chained put, a piece scheduler a function that makes one call to one holder, a liveness view the call it probes through). Its public surface is `engine/api.hpp` and `engine/roles.hpp`, the only engine headers `app/` includes; today's engine is `engine/standard/` below it, where a second one (`multimodule`) will sit beside it. The engine keeps the file layer (`versions.*`), snapshots and the node, which orchestrate several modules each, and the two roles, `Client` and `RunningPeer`; the repair pass, its audits and the purge are the `repair` module's, handed the file layer, the liveness view and the transport as the functions of `RepairInputs`. Each role is handed an `IRegistry` (`engine/roles.hpp`): its trust (the root, the revocations, the clock), its discovery, and the modules it builds on demand, its transport, stores, identity backend, liveness view and algorithms. The registry (`core/registry/`) is the only production code that names concrete classes, chosen by name from a `GuildConfig`; it implements `IRegistry` and opens the roles (`open_client`, `start_peer`). The layers talk in one direction: the clients (`guildfs`, the TUI) talk to the backend only, over the local interface; the backend, in `app/`, talks to the engine and the registry only; the engine orchestrates through interfaces. Tests wire their own guilds (`tests/support/smallest_guild.cpp` the smallest). `tools/lint_includes.py` checks the include graph, and CMake enforces it at link time (Instructions §1).

| # | Interface | Decides | Default (the target; guildfs.ini picks) | Baseline |
|---|---|---|---|---|
| 1 | `IPlacementStrategy` | Where each unit is stored | GCRUSH (§7) | `RoundRobin` |
| 2 | `ISourceRouter` | Which live peer the next transfer goes through | POR (§10.2) | `GreedyNearest` |
| 3 | `IRedundancyScheme` | Segment to units and back | `ReplicationScheme(R)` | `ErasureScheme(k, m)`, Reed Solomon (§9) |
| 4 | `ICodec` | Compression of a segment | `Raw`, or `Lz4Codec`: the plain size, then one LZ4 block | |
| 4b | `ICipher` | Encryption of a segment | `AeadCipher`, as `xchacha` or `aegis` (§5.4) | `Plain` (units in clear) |
| 5 | `IIdentityBackend` | Whether a credential grants a capability in a layer | `DelegationChain` (§6) | `FlatAcl` (tests) |
| 6 | `IControlPlaneBackend` | Current layout, and the replicated per-path records | `QuorumStore` (§13) | `LocalStore` (one process, tests) |
| 7 | `IStorageBackend` | Persisting units on one peer | `LocalDisk` | `InMemory` |
| 8 | `ITransport` | Moving authenticated frames between two peers | `MeshTransport` (§12) | `InProcess`; `TcpDirect` (known addresses, no relay) |
| 9 | `IPeerDiscovery` | Where a peer can be reached | `Rendezvous` (§12.3) | `StaticAddressBook` |
| 10 | `IChunker` | Where a file is cut into segments | `GearChunker`, content-defined (§5.3) | `FixedChunker` (every `SEGMENT_SIZE` bytes) |
| 11 | `IUnitWriter` | How a replicated unit reaches its holders | `ChainWriter` (§11.2) | `DirectWriter` (the writer sends each replica) |
| 12 | `IPieceScheduler` | Which holder serves which call of a read | `DynamicScheduler` (pulled by free holders, late calls hedged; §10.1) | `StaticScheduler` (round robin, then retries) |
| 13 | `ILiveness` | Who is alive | `Swim` (§13.3) | `Heartbeat` (direct pings only, GFS style) |
| 14 | `IRepairScan`, `IRepair` | Which files a repair pass visits, in what order; the pass, its audits and the purge | `FullScan`, `StandardRepair` (§13.5) | |

Every interface has a conformance suite that every implementation passes unmodified. Alternatives that the literature suggests are planned as further implementations rather than rewrites: copyset placement [Copysets] behind `IPlacementStrategy`, a Kademlia discovery behind `IPeerDiscovery`, a QUIC transport with hole punching behind `ITransport`.

Interfaces exchange only vocabulary types from `common/` and types their own header defines. A type two modules both speak lives in `common/`, one header per concern: `call.hpp` (`Call`, `FrameType`), `capability.hpp` (`Capability`), `address.hpp` (`PeerAddress`, `PathKind`).

What each OS does its own way sits below an **OS module**: an `api.hpp` with one implementation per OS, which the build chooses (CMake picks `posix/` on Linux and `windows/` on Windows), never `guild.toml`. `file/` holds whole-file reads, crash-safe replacement, directory flushes and file locks, for `LocalDisk`, `LocalStore` and the composition root. `net/` holds TCP stream sockets for `TcpDirect`, as a small `Socket` handle: listen, accept, connect by name with a deadline, readiness waits, non-blocking sends and receives, shutdown and close.

The two implementations keep the same semantics, with what Win32 makes different: `windows/file` writes with `WriteFile`, `FlushFileBuffers` and `MoveFileExW(MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)`, flushes a directory through a handle opened for writing (NTFS allows it), locks with `LockFileEx` (like `flock`, a second handle is refused even in the same process), and, having no mode bits, gives a file written with a mode that leaves group and others out (a key file) a protected access list that allows the current user alone, while any other file takes its directory's access list; every handle shares reading, writing and deletion, so a reader never blocks a rename over its file. `windows/net` uses Winsock 2, started once, with `WSAPoll` for the waits, `SO_EXCLUSIVEADDRUSE` where Linux uses `SO_REUSEADDR`, and sockets that child processes do not inherit. A connect keeps Windows's SYN retransmission, so a SYN lost on a lossy link is resent; the cost is that Windows also resends a SYN a refusal answered, for about two seconds, and reports nothing before, so a refused connect fails then or at the attempt's deadline where Linux fails at once (the other paths to the peer are tried meanwhile). One Winsock habit is undone to keep Linux's answers: `WSAPoll` never reports a socket shut down on this side, so a read wait also peeks at the socket, and a shutdown both ways cancels the socket's pending wait. Errors carry the system's own message, as UTF-8.

### 3.1 Scope of v1: implemented, stubbed, deferred

A **stub** is a real implementation behind the real interface that does the trivial thing, so callers, tests and the composition root already treat the feature as present, and replacing the stub touches no other module.

| Feature | v1 | Stub behaviour |
|---|---|---|
| Compression | Implemented: `ICodec` with `Raw` and `Lz4Codec` | |
| Rarest-first for Default files (§10.3) | Deferred | Default reads go through the configured router like any other class |
| Merkle anti-entropy (§13.2) | Deferred | Read repair alone makes replicas converge; a record nobody reads stays stale on a replica that missed a write, which quorum reads tolerate |
| Reading both layouts during a layout change (§13.4) | Not yet | Layouts change only by editing guild.toml and restarting, so QuorumStore and readers use the one current layout |
| LAN discovery, UDP hole punching, hinted handoff | Deferred | Not in v1: rendezvous and relays give connectivity; an unreachable target fails the write over to the next GCRUSH candidate |
| Default placement (§7.3, §8) | Simplified | A Default write places `R_DEFAULT_SWARM` (1) unit with the same placement over every peer, instead of not being placed, until rarest-first caching exists |
| Storage capabilities checked by the storing peer (§6, §8) | Not yet | A peer stores a unit for any member with `WRITE`; the writer sends Archive and Critical units only to peers its guild.toml marks as keepers. Units do not say their class, so the peer cannot check `KEEPER` itself until layouts come from keepers (§13.4) |
| Mesh transport (§12.3) | Simplified | Member records do not expire and carry no observed public address |
| Membership and layouts (§13.3, §13.4) | Simplified | Members announced since guild.toml join the layout in a new epoch, and records are read from both layouts during the change; a member that leaves is only suspected by liveness, and its records stay |
| Revocations by issuers other than a founder (§6.3) | Simplified | Any founder revokes any member, and the stored record keeps every founder's entries; revocation by an inviter who is no founder is not built |
| The charter as a record (§6.5) | Simplified | Each member keeps the charter it accepted and takes the next from its own `guild.toml` at a restart; the keepers publish the newest sealed one, and a running member only says that it exists |

Everything else in this document is implemented in v1, within the limits §14 lists.

## 4. System overview

```mermaid
flowchart LR
  CLI[guildfs CLI, TUI, Spark connector] -->|local interface, loopback and token| BACKEND
  subgraph BACKEND[Backend: guildfsd, one per machine]
    APP[Client, and the peer if the machine runs one] --> ENG[engine: write / read / repair]
    ENG --> CODEC[ICodec] --> SEAL[ICipher] --> RS[IRedundancyScheme]
    ENG --> PLC[IPlacementStrategy]
    ENG --> SRC[ISourceRouter]
    ENG --> CP[IControlPlaneBackend]
  end
  RS --> TX[ITransport]
  TX --> DISC[IPeerDiscovery]
  TX <-->|direct or relayed, authenticated| PEER[Peer: node + IStorageBackend]
  CP <-->|quorum reads and writes| KEEPERS[Keeper peers]
  PEER -->|gossip: liveness, capacity| KEEPERS
```

Each implementation owns its state. Modules coordinate only through interface calls and the published layout epoch.

Each machine runs one backend, `guildfsd` (`app/backend.hpp`), as a service: the peer its `guildfs.ini` names, if any, and a `Client` for the member it acts as. The clients run only when the user wants and reach it over the local interface (`docs/LocalInterface.md`): TCP on 127.0.0.1, opened with a token only the user can read, in frames of flat key and value headers and raw data in chunks of at most 1 MiB, so no client holds a whole file. The `Client` serves one request at a time, since its record stores have one owner thread; `status` alone runs beside the others, since it reads no record: it lists the peers of `guild.toml` and the members the client learnt from their records when it opened. The backend builds and runs on Linux and Windows; it waits for Ctrl-C, SIGTERM or a client's `stop`, the only way to stop a detached backend on Windows.

## 5. Data model

### 5.1 Guild, layer, peer

- A **guild** is identified by its root public key.
- A **layer** is a named permission scope. A path belongs to exactly one layer. Gateways between layers are out of scope for v1.
- A **peer** is identified by its Ed25519 public key, never by an address (Syncthing, WireGuard, libp2p all do the same). It holds certificates granting capabilities per layer, and gossips a signed descriptor: failure domains, capacity, reachable addresses (§12).

### 5.2 Path, version, manifest

A path maps to a **record** in the replicated store (§13.2). Each value in the record is a signed, immutable **version manifest**:

| Field | Encoding |
|---|---|
| format | 1 byte, `MANIFEST_FORMAT` (5) |
| kind | 1 byte: file or tombstone |
| layer | u32: the layer the manifest belongs to, so it cannot be replayed in another |
| path | UTF-8 string |
| version | uint64, one more than the highest version the writer saw |
| storage_class | 1 byte: Default, Archive, Critical |
| redundancy_scheme | scheme id and parameters (`replication:3`, `erasure:4+2`) |
| codec_id | 1 byte |
| segments | ordered segment records (§5.3) |
| retention | varint seconds; 0 for a file |
| author, author's chain, timestamp, signature | Ed25519 over all preceding fields; the chain proves the author's grants (§6) |
| approvals | (approver, timestamp, approver's chain, signature) for a Critical tombstone; the signature covers the author's fields, the approval's timestamp and its chain; one per approver, in key order |

A tombstone is a manifest with no segments and a retention period (§11.3). Approvals sit outside what the author signs, so approvers can sign after the author without invalidating the author's signature; each approval signs the same body, its own timestamp and its chain under its own domain tag. A reader trusts a manifest only if it names the layer and path it is read under, its author's chain granted `WRITE` in the layer at the manifest's timestamp, a tombstone carries its class's retention, and a current Critical tombstone only if `critical_approvals` distinct approvers' chains granted `APPROVE_CRITICAL_DELETE` at their approvals' timestamps. Chains are judged at the time they signed, not at the time of reading, so files outlive the certificates that wrote them; a revocation counts from the time it names, and what its member signed before still holds (§6.3). The encoding is canonical: a decoder accepts only what an encoder could have produced (segment indexes in order, a unit hash for every unit the redundancy spec implies), so every accepted manifest re-encodes to the same bytes.

### 5.3 Segment and unit

- A file is cut into **segments** where its content says, as LBFS and FastCDC do [LBFS] [FastCDC]: a gear hash over the bytes picks a boundary at least `SEGMENT_MIN_SIZE` (16 MiB) in, about 32 MiB on average, at most `SEGMENT_SIZE` (64 MiB, the GFS chunk size [GFS]). An insertion or deletion moves only the boundaries next to it, so the segments after it are the same bytes as before. Each segment is read and written independently.
- A segment is compressed (`ICodec`), sealed piece by piece (§5.4), then split into **units** by `IRedundancyScheme`.
- A unit is named by its content, as in Venti, IPFS and restic [Venti]: its **id** is the BLAKE2b-256 hash, under the `guildfs unit` domain, of its size and the hashes of its `PIECE_SIZE` (1 MiB) **pieces**, as BitTorrent v2 names files by piece hashes [BEP52]. Replicas are the same bytes and so the same unit; every version and file of a layer that holds the same segment shares its units, which are stored once per holder; and since placement is seeded by the unit id, the same bytes land on the same peers whoever writes them. A holder keeps a unit's piece hashes beside it; a reader checks the list against the id, then each piece against the list, so it can fetch pieces from several holders at once, resume, and read a range without the rest. Any storage peer scrubs its units and any repairer verifies one without the key (as Tahoe does).
- The segment's **content hash** is built the same way over its plaintext, under the `guildfs content` domain: the hash of its size and of its 1 MiB pieces' hashes, which are computed on several cores and give the same result on any number of them. The **plaintext hash** the manifest records is derived from it and checked by readers end to end after a whole read; under encryption it is keyed by the layer's secret, so it tells nothing to whoever lacks it; under `plain` it is the content hash itself.

| Field | Encoding |
|---|---|
| segment_index | varint |
| plain_bytes, stored_bytes | varint, before and after codec and encryption |
| plaintext_hash | 32 bytes |
| key | blob: the segment's key, wrapped under the layer's secret (§5.4); empty when not sealed |
| unit_ids | 32 bytes per unit, equal for replicas |
| holders | the key of the peer that stored each unit, 32 bytes per unit |

Readers fetch units from the recorded holders. Recomputing placement instead would break as soon as free space or liveness changed between the write and the read, or a durable write had to replace a refusing target (§11.2). A repair does not rewrite the manifest: it stores the lost unit again and announces its new holder in the unit's provider record (§11.4, §13.5), which a reader consults only once the recorded holders fail.

### 5.4 Encryption (`ICipher`: `AeadCipher`)

Three cipher names: `plain` (`PlainCipher`, units in clear), `xchacha` and `aegis`. The last two are one class, `AeadCipher` (`core/cipher/aead/`), which differ only by the primitive that seals a piece: XChaCha20-Poly1305 with a 16-byte tag, or AEGIS-256 with a 32-byte tag, several times faster on a processor with AES (11.8 against 1.9 GB/s on one core here). Both come from libsodium.

Encrypt after the codec and before redundancy, piece by piece, so a range read opens only the pieces it covers. Each layer has a 32-byte secret. A segment's key is the keyed BLAKE2b hash, under the layer secret, of its content hash (§5.3) followed by the id of the codec whose output is sealed and the cipher's primitive (convergent encryption, as Tahoe-LAFS offers; manifest format 5, since a key derived by format 4 hashed the content alone, so one key sealed two byte streams once a guild changed its codec or cipher): the same bytes written the same way seal the same way within a layer, so their units are shared, while whoever lacks the secret cannot tell what a unit holds or confirm a guess. Each piece of at most `PIECE_SIZE` minus the tag plain bytes is sealed under that key with its index as the nonce (for AEGIS-256, the index followed by zeros), into at most `PIECE_SIZE` bytes; a key seals one byte stream under one primitive only, so no nonce repeats under it. The manifest keeps the segment key sealed under the layer secret with XChaCha20-Poly1305 and a random nonce (72 bytes) under both names, and its plaintext hash is the hash of the key. The manifest records whether a segment is sealed, not with which primitive, so every member must use the same cipher: it is one of the formats a charter fixes (§6.5). `guildfs init` makes the secret with the guild's root key, and `guildfs invite` writes it into the identity file of each member, user, approver and founder, never of a peer, relay or keeper; a guild of seed-derived keys derives it from the seed. `plain` stays for guilds that want units in clear. Consequences:

- Storage peers, keepers and relays hold ciphertext only. Peers are granted `STORE_PLAINTEXT`, which covers every cipher; a grant of `STORE_ENCRYPTED` alone is not used yet.
- Members of one layer can tell that they stored the same bytes, which convergent encryption cannot avoid; nobody else can.
- The secret is not rotated yet: removing READ from a member protects nothing it could already open, and a new secret means a new layer.
- Repair re-encodes from any `k` units without the key.
- Revoking READ protects future versions, not bytes a peer already read (§14).

## 6. Identity and permissions (`IIdentityBackend`: `DelegationChain`)

The model is SPKI's [SPKI] and UCAN's [UCAN]: authority is a chain of signed delegations from a founder, and each link can only narrow what it received (macaroons' attenuation [Macaroons]). Nebula [Nebula] shows the same pattern working for a network overlay.

A guild has one founder or several, and each is a root of trust. `DelegationChain` is built with `GuildRoots{guild, founders}`, the guild's name and the founders' keys, and a chain that ends at the self-signed certificate of any of them is a root chain. Members invited by one founder therefore keep their chains when another founder's key is lost.

Rights are of two kinds (§0.1). Personal rights (read, write, invite, store) are held by certificate and passed on by invitation (§6.1 to §6.4). Collective roles (founder, keeper, decider) are votes, counted only over the keys the guild names, and written in the charter (§6.5).

### 6.1 Certificate

```
Certificate {
  subject, issuer:       Ed25519 public keys
  guild_id:              the guild's name: the hash of the key [guild] root names
  grants:                list of (layer_id, capability_bits, max_depth)
  not_before, not_after: timestamps
  serial:                uint64
  signature:             by issuer over the above
}
```

Encoding: a format byte, the fields in the order above (integers little-endian), at most 16 grants. A chain is the leaf first, then the certificates its verification needs, at most `MAX_DELEGATION_DEPTH + 1`; decoding accepts only canonical input and consumes it exactly. Every signature in GuildFS is made over a domain tag, its length first, then the message: `guildfs certificate`, `guildfs revocation`, `guildfs manifest`, `guildfs approval`, `guildfs charter`. A signature made for one format can therefore never be replayed as another.

Keys: in a guild whose guild.toml names a root key (`[guild] root`), each member generates its key and holds it, with the chain its inviter issued it, in an identity file (format 2: the key's seed, the chain, and the layer secret for one who reads), and guild.toml lists only public keys. `guildfs init` makes the root's identity file: a fresh key, its self-signed certificate and a fresh layer secret. A founder's identity file holds its key and its own certificate; whenever a founder acts, its certificate is issued afresh, so a founder's chain never expires. A client opens only as a key its guild.toml lists or as a founder. A guild without a root key derives every key from its seed and each member's name, has the derived root as its only founder, and issues each member's chain at run time; tests and demos use it for reproducible guilds.

Capabilities: `READ`, `WRITE`, `DELETE` (`remove` in code), `STORE_PLAINTEXT`, `STORE_ENCRYPTED`, `ADVERTISE`, `APPROVE_CRITICAL_DELETE`, `KEEPER` (holds metadata replicas and counts towards durability, §13), `ADMIN` (may delegate), `RELAY` (forwards other peers' sessions, §12.4). Byte values are append only. The concept's rights map onto them: read is `READ`, write is `WRITE`, invite is `ADMIN`, store is `STORE_PLAINTEXT` with `RELAY` and `KEEPER` (and the `DELETE` a keeper's purge uses) as kinds of storing, and decide is `APPROVE_CRITICAL_DELETE`. `KEEPER` and `APPROVE_CRITICAL_DELETE` are votes: a certificate that grants them is needed, but the vote counts only from a key the guild names (§6.5).

### 6.2 Attenuation and verification

A certificate is valid only if its issuer's certificate grants, in each layer, `ADMIN` and a superset of its bits with a strictly greater `max_depth`. A founder's certificate is self-signed, with every capability and `MAX_DELEGATION_DEPTH`; what caps a chain at `MAX_DELEGATION_DEPTH` delegations is its length bound, `MAX_DELEGATION_DEPTH + 1` certificates. A self-signed certificate ends a chain only if its key is one of the founders `GuildRoots` holds; any other is refused, since a certificate cannot hold a strictly greater `max_depth` than itself.

```
verify(leaf, chain, required = (layer, capability)) -> bool:
    cert, depth = leaf, 0
    loop:
        if not signature_valid(cert)                         -> false
        if cert.guild_id is not this guild's name            -> false
        if now not in [cert.not_before, cert.not_after]      -> false
        if now >= revoked_from(cert)                          -> false   # §6.3
        if required not in cert.grants                       -> false
        if cert is self-signed by one of the founders        -> true
        depth += 1; if depth > MAX_DELEGATION_DEPTH          -> false
        parent = chain.find(cert.issuer); if none            -> false
        if not attenuates(parent.grants, cert.grants)        -> false
        cert = parent
```

The implementation verifies in three passes. It walks from the leaf to its founder with every check but the signatures; since `max_depth` strictly grows towards the founder, no certificate is visited twice. It then requires the chain to hold nothing but that path, so no unverified certificate rides along in the bytes that are cached. Last it checks the signatures from the founder down, so a forged or altered link fails at the first signature below the last genuine one; a genuine chain whose leaf was swapped costs one verification per link, at most `MAX_CHAIN_CERTIFICATES`, and the cheap checks of the first pass refuse most forgeries before any signature is checked. A chain's first request is a full verification: for 8 delegations, 9 Ed25519 verifications, about 300 µs. A chain that verifies is remembered by its exact bytes, up to `CHAIN_CACHE_ENTRIES`, reduced to what a later request must still check: the time against the intersection of the links' validity windows, the requested grant on every link, and the earliest time from which a link is revoked, read again only when the revocation set has grown since. A peer that presents the same chain again pays about 70 ns (`bench/bench_identity`). Any refusal is explained by a full verification, so error messages stay specific.

The caller sends its chain with the request (UCAN style), so a verifier needs no registry. Membership is therefore not a list anyone maintains: a peer is a member if it holds a valid chain from a founder. Votes are the exception: they are counted over named keys (§6.5).

### 6.3 Revocation

Revocations are signed `(issuer, serial, since)` entries in a grow-only set, a CRDT [CRDT]: joined by union, never removed, and of two entries for one certificate the earlier time stays, so a revocation is never loosened and every member ends with the same set whatever order the entries reach it in. An entry revokes a certificate from the time `since` on (microseconds since the Unix epoch). §6.2 checks every link of a chain against the set at the time the chain is judged, so revoking a certificate also cuts off every chain below it: the members its holder invited, and theirs. In v1 the entries are stored with the path records on the keepers as one record, the encoded set itself (concurrent additions become siblings, joined by the next one), so reading them all is one quorum read: every peer reads it each `repair_scan`, and every client before its first file operation, each keeping what it read in its state directory, so a restart forgets none and a client that cannot reach the keepers still applies the revocations it saw last. Anyone with `WRITE` can store the record; only the signature makes an entry count, a publish keeps only the founders' verified entries, and a keeper puts back any entry the record lost. Certificates also expire (`not_after`), which bounds the damage of a revocation that has not propagated yet. Callers of one client that find the read due at the same moment each read the record: the read is idempotent, and no lock is held over a call to the keepers.

Who revokes, as built: any founder the charter names (in a guild without a charter, the root alone; in a seed guild, the derived root), and any member, whoever invited it. `guildfs revoke <name|key> [--at WHEN]` runs on a backend opened with a founder's identity file and signs `(founder, serial, since)`, where the serial is the one a member's certificate carries (taken from the member's key) and `since` is now unless `--at` says otherwise. A certificate is revoked from the earliest time said by its issuer or, for a member's, by any founder: a guild whose first founder left still removes the members that founder invited. It shuts out the member with everyone below it. A founder cannot be revoked, and another founder's entry never touches a founder's own certificate; a founder is left out of the next charter (§6.5). The revoked set (`RevocationSet`) admits every founder's entries beyond the bound `MAX_REVOCATIONS`, which bounds every other issuer, so a flood of self-signed revocations cannot block a founder's, and the stored record keeps every founder's entries and no one else's. Revocation by an inviter who is no founder, or admitting another issuer's revocation with its chain as proof of its `ADMIN` grant, is not built (§3.1).

**What a revocation does, and when.** A revocation loses no file. From its time on, the member's calls are refused and what it signs is not trusted. What it signed before, the versions it wrote, its approvals and the versions its repairs committed, is judged at the time it was signed (§5.2) and still holds. The time is the founder's choice, and it covers the three cases there are:

- **Now** (the default): the member is out at once. For a storage peer, the other holders of its units are what the guild reads from, and the keepers store its units again without waiting for the repair delay.
- **A time ahead** (`--at +2h`): retirement, as a data node is decommissioned in HDFS [HDFS]. From the moment the entry is known, no new unit goes to the peer and the keepers store again what it holds, on other keepers. Until its time it is a member like any other and serves reads. A second entry with an earlier time ends the wait once nothing counts on it; no entry extends it.
- **A past time, or `start`**: for a key that was stolen. What it signed since then is not trusted either: versions fall back to the newest trusted one in the history, and `start` hides everything it ever wrote until a member with `WRITE` writes it again.

The time a manifest is judged at is the one its signer wrote, so the rule rests on where records enter: a keeper checks the caller's chain as of its own clock before it stores a record, so once a member is revoked it can no longer store a record, backdated or not. A member can backdate only while it is still admitted, that is before the revocation reached the keeper it writes to, which is the window every revocation has. A writer whose clock ran ahead of the founder's by more than the time between its last write and the revocation has that write distrusted.

### 6.4 Invitations

`guildfs invite FILE --by INVITER --role ROLE` writes the identity file of a member of that role, issued by the identity in `INVITER`. A `FILE` that exists keeps its key and gets a fresh chain, which renews it; nobody invites their own key. The new key goes into guild.toml as the `key` of its `[[peer]]` or `[[user]]`.

| Role | Grants | Issued by | Layer secret |
|---|---|---|---|
| `member` | read, write, invite, store, relay | anyone holding them | yes |
| `user` | read, write | anyone holding them | yes |
| `peer` | read, store | anyone holding them | no |
| `relay` | read, store, relay | anyone holding them | no |
| `keeper` | read, store, keeper, delete, relay | a founder | no |
| `approver` | read, write, approve | a founder | yes |
| `founder` | its own self-signed certificate in the same guild | a founder | yes |

Any member holding invite (`ADMIN`) with a remaining `max_depth` above zero invites, and gives no more than they hold: `invite` refuses a role whose bits the inviter lacks, and §6.2's attenuation refuses such a link anyway. A grant that includes invite gets one delegation less than the inviter's, any other gets `max_depth` 0, so a line of invitations ends by itself after `MAX_DELEGATION_DEPTH` (8) steps. Certificates last `CERTIFICATE_LIFETIME` (90 days). A founder's invitation is two certificates, the new one and the founder's own issued afresh; any other inviter's is the new certificate in front of the inviter's own chain, so it expires no later than the inviter's does and is renewed by an inviter whose chain is current.

A keeper and an approver are votes, so only a founder issues them, and the vote counts only once the guild names the key (§6.5); a member, holding neither bit, cannot pass them on. A relay is a peer that also forwards sessions: it holds neither `KEEPER` nor `DELETE`, so a member enrols one. A new founder is a key with its own self-signed certificate, carrying the guild's name; it is a root of trust only once a sealed charter lists it.

### 6.5 Collective roles and the charter

Founders, keepers and deciders are votes: on the charter, on a record's quorum and a class's spread, on a Critical deletion. If a certificate alone made one, a member could invite the votes it needs. So each is counted over keys the guild names:

- **Founders** are the roots of trust (`GuildRoots`): the charter's `[[founder]]` keys, or, in a guild without a charter, the root alone.
- **Keepers** are the peers guild.toml marks `keeper = true`, each with its owner and region. The layouts take their keepers from there only: a member record that says it keeps is admitted as a member but never added as a keeper (§12.3), so a member's guild file lists every keeper. A keeper's powers count only for them: the registry's `NamedVotes` refuses `KEEPER` and `DELETE` to any other key, whatever its certificate grants, so a relay, or a keeper the charter dropped while its certificate lasts, stores no path record, signs no manifest readers trust and frees no unit.
- **Deciders** are the founders and the `[[user]]` tables with `approver = true`. `NamedVotes` refuses `APPROVE_CRITICAL_DELETE` to any other key, whatever its certificate grants, so an approval (§11.3) counts only from a named decider.

The **charter** (`core/charter/`) writes these roles down with the guild's rules. A `Charter` holds a version, the guild's name, the quorum of founders that seals the next charter, the founders, the keepers with their owner and region, the deciders, the replicas of each class, the erasure data and parity units, the approvals a Critical deletion needs, the Archive and Critical repair delays, and the formats every member shares, as `module=implementation` for cipher, redundancy, codec, chunking, placement, identity and control.

- **Encoding.** Canonical: `CHARTER_FORMAT` (1), then the fields in order, each list as a one-byte count and its entries sorted, so every member encodes the same charter to the same bytes. `decode_charter` accepts only what the encoder writes. A member stores a charter with its seals (`encode_sealed`): the encoding as a blob, then each seal as its founder and signature.
- **Seal.** A founder's Ed25519 signature over the encoding, under the `guildfs charter` domain.
- **Soundness** (`sound`). At least one founder and at most 255 of a kind; no key twice in one role; a quorum that is a majority of the founders and no more than all of them, so two charters can never both follow one; as many keepers of distinct owners as the larger of the Archive and Critical copies; no more approvals than deciders.
- **Sealed** (`sealed`): a quorum of a given charter's founders signed it. **Succession** (`succeeds`): the next charter names the same guild and the next version, is sound, and is sealed by a quorum of the current charter's founders. Replacing a founder, a keeper or a decider is a new charter; one founder alone replaces nobody, and a guild of two founders needs both.

A guild that names founders keeps its charter in guild.toml: `[charter]` (`version`, `quorum`, `swarm_replicas`, `archive_replicas`, `critical_replicas`, `erasure_data`, `erasure_parity`, `critical_approvals`, `archive_delay_seconds`, `critical_delay_seconds`, and the seven formats by module name), one `[[founder]]` per founder (`key`), and one `[[seal]]` per seal (`founder`, `signature`); the keepers and deciders are read from the `[[peer]]` and `[[user]]` tables as above. Such a file needs `[guild] root`, the key the guild is named after, and is refused unless its charter is sound and sealed by a quorum of its founders. Its rules and formats replace what `guildfs.ini` says of them: a key left out of `[charter]` takes the built-in default, not the machine's value. The repair scan and scrub intervals stay the machine's. `guildfs seal GUILD --by FOUNDER` computes the charter of the guild file as it stands, signs it with the founder's identity file, and appends the `[[seal]]` to the file; the founders pass the file on until a quorum has sealed it. A guild without founders (tests, demos) takes its rules and formats from `guildfs.ini`.

**The charter a member keeps.** When a client or a peer opens with a charter, it keeps that charter and its seals under the key `charter` in its own store: the client's state directory, the peer's data directory (`keep_charter`). At the next start a member with no kept charter accepts the file's, as before. One of the same version must be the same charter, though it may carry more seals. A newer one is taken only if it `succeeds` the kept one, and then replaces it; an older or different one is refused with an error that names both versions (`takes`). A member that missed a version is refused too, since `succeeds` asks for the next version: it is handed each charter in turn. So whoever can replace a member's guild.toml can no longer give it another guild's rules, unless a quorum of the kept charter's founders sealed them.

**The charter on the keepers.** A keeper stores the sealed charter it runs with (`encode_sealed`) in the control plane under the key `charter`, at each repair scan (`publish_charter`). The record keeps one value: the newest charter the keeper can vouch for, the same as its own or the one after it, sealed by a quorum of its own charter's founders, and else its own. Anyone with `WRITE` may store something there, so what does not decode, is not sound or lacks the seals is overwritten, as for the revocations. Every member reads the record, a peer at its scan and a client when it reads the member records (`watch_charter`). If it holds the charter that succeeds the one the member runs, the member says once on stderr that the guild sealed it, and goes on with its own until it is restarted with the new `guild.toml`: rules, keepers and formats never change in a running member. An older charter, another guild's, or the next one without a quorum of seals is ignored. A later one of the same guild cannot be checked, since a version was skipped: the member says so once, naming both versions.

**Revocation by founders.** Any founder revokes any member, whoever invited it, from a time it signs, and the revocations record keeps every founder's entries (§6.3).

Not built (§3.1): a running member taking the charter the keepers publish, or a member that missed a version catching up from them; a joiner learning the other keepers' addresses from the one it reaches. A member adopts a charter only at a restart, from its own guild.toml, and a member that never ran before trusts the first charter it is handed.

## 7. Placement (`IPlacementStrategy`: GCRUSH)

GCRUSH is CRUSH [CRUSH] restricted to what a guild needs. It is not a new algorithm.

### 7.1 Layout

A tree of failure domains, with levels chosen for guilds rather than datacenters: **region** (network and power: a city, an ISP, a campus) above **owner** (the person or organisation that controls the machine) above **host**. Owner is a level because the most common correlated loss in a volunteer system is one person leaving with all their machines. Leaves are peers weighted by free capacity. Only `KEEPER` peers are placed for Archive and Critical units (§8).

The tree is the **layout**, versioned by an epoch, like Ceph's OSD map and Garage's layout (§13.4). It is small (one entry per peer and domain) and every peer holds a copy.

### 7.2 Weighted choice (straw2)

Within a bucket, each child `c` of weight `w_c` draws `u_c = hash(seed, c.id)` in (0, 1) and the child with the largest `u_c^(1/w_c)` wins. This is CRUSH's straw2 and Efraimidis and Spirakis's weighted sampling [ES]: a child's probability of winning is proportional to its weight, and changing one child's weight only moves data into or out of that child.

### 7.3 Placement function

```
place(file, version, segment, R, layout) -> [peer; R]:
    pool = peers that are alive, have room and have weight > 0
    chosen = []
    for unit in 0 .. R-1:
        seed = hash(file, version, segment, unit)
        candidates = pool - chosen
        for level in region, owner, host:
            if some candidate's domain at this level holds no chosen unit:
                keep only such candidates
        chosen += the candidate c of largest ln(hash(seed, c.id)) / c.weight
    return chosen
```

One straw2 draw over all remaining peers replaces CRUSH's descent through buckets. It has the same distribution, since a domain wins exactly when one of its peers does, with probability proportional to the domain's weight. It also moves less: when a peer joins, a descent sends the units that now enter its region to any of that region's owners, while a flat draw sends them to the new peer only. Measured on 20 peers in 5 regions, adding one peer remapped 10.0% of units with a descent and 6.4% with the flat draw, against an ideal 4.8% (decisions.md). The filter by level keeps the failure-domain spread a descent gives. The seed leaves out the layout epoch, so a new epoch moves only the units whose peers changed. A guild of 50 peers needs no bucket tree for speed, and every draw succeeds, so no retries are needed.

The first peer in the list is the segment's **primary** (§13.5). A Critical write fails unless `R` distinct top-level domains exist ("servers of happiness" [Tahoe]); Archive falls back to fewer domains with a warning; Default is not placed (§8).

### 7.4 Stability

Placement depends only on `(file, version, segment)` and the layout, so a unit moves only when a peer on its path changes weight or leaves; adding one peer moves about `1/N` of the units [CRUSH]. This is measured in the P2 gates.

## 8. Storage classes

| Class | Placed on | Target | Repair |
|---|---|---|---|
| **Default** (`swarm`) | Wherever it is read and cached, BitTorrent style | None | None: it lives while peers hold it |
| **Archive** | Keepers, spread over domains | `RS_K` + `RS_M` units (erasure, the default), or `R_DEFAULT_ARCHIVE` copies | Lazy: after `REPAIR_DELAY_ARCHIVE`, or at once when a single unit is left |
| **Critical** | Keepers, a distinct top-level domain for each unit | `RS_K` + `RS_M` units (erasure, the default), or `R_DEFAULT_CRITICAL` copies | After `REPAIR_DELAY_CRITICAL`, highest priority |

An Archive or Critical write is acknowledged only after enough units are stored on distinct domains (§11.2). Desktops that are not keepers never count towards a durability target; they serve as caches and extra read sources.

## 9. Redundancy (`IRedundancyScheme`)

- **`ReplicationScheme(R)`**: `R` copies, any one reconstructs, as in GFS and HDFS. The baseline for Archive and Critical (`redundancy = replication`), and what a Default file's single unit is.
- **`ErasureScheme(k, m)`**, the default for Archive and Critical since 2026-12-12 and what the submitted configuration ships: systematic Reed Solomon over GF(256), as used by Tahoe (zfec), Storj and HDFS erasure coding: `k` data units and `m` parity units, any `k` reconstruct. Deterministic, because repair regenerates a unit instead of copying it: it decodes the segment from any `k` units, encodes it again, checks the ids against the manifest and stores only the units missing from their targets. Self-written: GF(256) tables, a Cauchy parity matrix (every square submatrix of which is invertible), Gauss-Jordan inversion. With `redundancy = erasure` in guildfs.ini, the default, Archive and Critical write `erasure_data` + `erasure_parity` units (default 4 + 2, at most `MAX_ERASURE_UNITS` = 16), each on a keeper of its own, so a guild needs as many keepers as units (and, for Critical, as many regions), and a small guild sets a smaller code (2 + 1 on three keepers); Swarm keeps its replicas; every code up to 16 units reads back, whatever guildfs.ini says today. Units of a code differ, so the writer sends each to its holder itself and the chain of §11.2 serves replicas only. A repair leaves every unit a live holder keeps where it is and places only the missing ones, on peers that hold none of the segment's: a unit moved between live holders would be found by no reader, as a manifest's holders change only through a unit's provider record.

Erasure coding saves space but costs repair traffic (rebuilding one unit reads `k` units); local reconstruction codes [LRC] reduce that and are a later alternative behind the same interface. The scheme is chosen per file, so both run side by side.

## 10. Read and write paths

### 10.1 Pipeline

Write: cut (§5.3), compress (`ICodec`), seal piece by piece on `PIECE_THREADS` threads (§5.4), split (`IRedundancyScheme`; under a scheme that `replicates()`, the sealed segment is the one copy every unit shares), place (`IPlacementStrategy`), push units (units that differ, as the erasure code makes, each to its target, all at once; `IUnitWriter`: one chained put per replicated unit, along the targets in the order of their nearness to the writer, whose answer carries every holder's acknowledgement, so a write of `R` replicas costs one round trip, §11.2), commit the manifest (§11.2). The steps up to the split prepare a segment on a thread of their own while the segment before it is placed and pushed, and no further ahead, so a write holds one prepared segment more than it sends. Read: resolve the manifest; for each segment that overlaps the range asked for, ask a holder for the unit's piece hashes and check them against its id, then fetch its pieces, `PIECES_PER_CALL` a call, from the holders `ISourceRouter` ranks, every call at once over a transport that allows it, each piece checked against its hash and fetched again from another holder if it fails; reconstruct from `k` units, fetched at once (and one more for each that fails), open, decompress, and check the plaintext hash; the `READ_AHEAD` segments after the one awaited are read meanwhile, so the holders' links are not idle while a segment is decoded and handed over. A range of a segment stored without compression fetches and opens only the pieces it covers, from the units that hold the stored bytes as they are (`slice_bytes`: a replica holds all of them, a data unit of the erasure code its quarter); if one of those units cannot be read, the range is cut from the whole segment, decoded from the others.

Which holder serves which call, the piece list's included, is the `IPieceScheduler`'s choice. `StaticScheduler`, the baseline, deals call `i` to holder `i` modulo the holders up front, as OpenMP's `schedule(static)`, then tries a failed call on the other holders one after another, so each silent holder costs a whole call deadline. `DynamicScheduler`, the reference `guildfs.ini`'s choice, is pulled, not dealt, as OpenMP's `schedule(dynamic)` and MapReduce's workers [MapReduce]: each holder has `width / holders` slots, rounded up, and a free slot takes the first call no try runs for, so a fast holder serves more calls than a slow one. A call out longer than the hedge delay is also given to a free holder that has not tried it, MapReduce's backup tasks, and the first good answer wins. The hedge delay is 3 times the median time of the calls this read has served, never under 50 ms, which alone applies until the first call comes back: a call within 3 medians is normal variance, and 50 ms is many times a 4 MiB call on a LAN, so a read on a fast network hedges after tens of milliseconds rather than a 9 to 12 s deadline. A holder that failed a call, or has one out past the hedge delay, takes no more calls while another holder is left for them. The engine makes a call safe to try on two holders at once: each call has a slot the first good answer is moved into, a later one being dropped, and each try's sample is noted under the read's lock, the router learning them all once the read returns, a try still running as failed so far. The read returns as soon as every call is served; a loser still waiting on a silent holder ends by its call's deadline on its own thread, holding only the read's shared state, and the scheduler joins it at its next read or when destroyed, which the client and the peer do before their transport goes. With two of three holders silent, a read takes about one hedge delay more than with none (85 ms for a 9 MiB segment in the engine test, against 2 deadlines with `static`); with no slow holder, both read at the same rate within the spread of the runs (`bench_guild`, 1, 4 and 8 clients, 2026-11-24).

### 10.2 Source routing (`ISourceRouter`: POR)

POR applies the exponential-potential rule of Aspnes et al. [Aspnes]. Resources are the local downlink, the local disk, each candidate peer's uplink and, for relayed sessions, the relay's uplink (§12.4). Each resource has a backlog `L[k]` in seconds (queued bytes over estimated capacity); capacities are learned as discounted means with an optimistic lower confidence bound, so rarely tried peers are still explored.

```
route(unit, candidates):
    shift = max_k L[k]
    for peer in candidates:
        phi(peer) = Σ_k exp(ETA · (L[k] − shift)) · (exp(ETA · d(peer, k)) − 1)
    pick the peer of smallest phi; add its work to L
```

In v1 the resources are the candidates' uplinks: the reader's own downlink and disk add the same term to every candidate, so they cannot change the choice until relays (P5) make paths differ. The rest follows Scavenger's router:

- **Backlog.** `L[peer]` is the work dispatched to the peer and not yet observed, in seconds at its learned cost per byte. A choice adds to it, and each observed result removes what its transfer added.
- **Cost.** Seconds per byte, learned as a mean discounted by `GAMMA`, minus one standard error (the optimistic bound), and never below `POR_MIN_COST_FRACTION` of the mean. A peer never measured is assumed as fast as the fastest measured one, or as `POR_PRIOR_BYTES_PER_S` if that is faster, so every peer is tried. A failed transfer costs at least `RPC_TIMEOUT`, so a dead peer looks slow, not instant.
- **Sharpness.** `ETA = ETA_SCALE · ln(m) / H`, where `H` is the `POR_HORIZON_QUANTILE` quantile of observed transfer times, kept by the P-squared estimator in constant memory. Dividing by `H` makes the choice independent of the units of time and size.

Measured with the routing simulator (`bench/sim/`, `bench/bench_routing`): with two sources of 100 and 50 MB/s and four transfers in flight, POR takes exactly the max-min fair 2/3 from the faster source; GreedyNearest takes 99.8%. With four equal sources and eight transfers in flight, POR finishes in the ideal 10.5 s and GreedyNearest in 41.1 s, because it puts every transfer dispatched before a result on the same peer. A decision among 10 candidates costs about 0.5 µs.

Aspnes et al. prove an `O(log m)` competitive ratio when costs are known in advance. POR learns its costs, so that proof does not carry over; POR's quality is measured against `GreedyNearest` and an offline optimum in P2, not assumed.

### 10.3 Writes when a target is down, and swarm content

- **Unreachable target**: the unit goes to the next GCRUSH candidate, which the manifest records as its holder; nothing moves it back when the intended peer returns, since readers use the recorded holders (§5.3). Dynamo's hinted handoff, which tracks the intended peer explicitly, is deferred (§3.1).
- **Rarest first** [BT] (deferred in v1, §3.1): for Default files, readers fetch the units with the fewest known holders first and advertise what they cache, so a swarm keeps every unit alive as long as its readers do.

## 11. Storage, commit and deletion

### 11.1 Unit store (`IStorageBackend`)

`put / read / pieces / remove / free_bytes / stored_before / scrub`. A unit is its content: a put whose bytes do not hash to the reference's id is refused, storing the same reference again keeps the copy there and notes that it was stored again, and a copy that fails its id is replaced (that is how repair fixes a damaged unit); a copy that merely cannot be read is kept. `read` returns a range of the stored bytes unchecked, since readers check each piece against `pieces`, which the put computed. `remove` frees a unit only if it was last stored before the time it is given, so a purge never frees a unit a write in flight stored again, and `stored_before` names the units last stored before a time, which a purge sweeps (§11.3). `LocalDisk` keeps each unit in a file named by its encoded reference, its piece hashes in front of its bytes, reads ranges in place, scrubs by recomputing the id, and locks its directory so two peers never share it; `InMemory` serves tests and the simulator, and its scrub finds nothing.

Every peer scrubs its units each `scrub_interval` (`SCRUB_INTERVAL`, a day, by the wall clock, kept in its state directory so restarts do not postpone it). A damaged unit stays where it is: readers skip it, since it fails its hash, and the holder's next repair pass rewrites its segment (§13.5), whose put replaces it.

### 11.2 Commit

1. Store the units on their targets; for Archive and Critical, wait until the class's domain condition holds. Placement is asked for up to `WRITE_SPARES` extra targets, as many as the class allows (Critical cannot have more units than regions), and a target that refuses is replaced by the next spare; the write fails only when no spare is left. With exactly `R` regions a Critical write therefore fails on any dead target, and with `R + 1` it succeeds on the extra region. A replicated unit leaves the writer once (`shard_put_chain`, as GFS pipelines its writes), in parts of `CHAIN_PART_BYTES`, one after the other: once the writer's signature holds, the first target keeps a part, passes it on to the next target on a thread of its own, and answers at once, so the writer sends the next part while this one travels on, and so on down the chain. A holder puts the parts together by where they start, whatever order they arrive in, and stores the unit when it is whole; the answer to the part that made it whole waits for that and for the holders after it. So a put runs at the slowest link's speed instead of the writer's uplink divided by `R`, and takes about one transfer, not `R`: three keepers and a writer on links of 1 Gbit/s store 128 MiB in 2.1 s where the whole unit sent hop after hop took 4.0 s, and in about 17.5 s against 34.5 s at 100 Mbit/s (session version 6). A holder keeps at most `MEM_LIMIT / 2` of units under way, refuses a first part beyond that (the writer then sends the unit itself), and drops a put no part reached for twice the time a part may take. The writer signs the unit and the target list, so each holder checks the writer's `WRITE`, not its forwarder's; each holder that stored the unit answers its acknowledgement, its signature under the `guildfs ack` domain over the unit reference and its own key, followed by the acknowledgements the next holder answered, as Storm's acker collects the completion of a tuple tree on the way back [Storm]. The writer checks each signature against its target's key, in the chain's order, and counts the targets up to the first whose acknowledgement is missing, short, for another unit or not signed by that target; it sends the unit itself to those from there on, each once, with spares as above. A part still crosses the hops one after the other, so the writer orders the chain by nearness, as a greedy router would (lecture 7), without changing which peers hold the unit or their order in the manifest: first the targets it reaches directly, the ones the router measured with a shorter delay first and the others in their places, a target that relays another target after them, each relayed target right after its relay, or last when its relay is no target. A peer behind a NAT is then a last hop and never forwards through its own uplink: in the NAT scenario the chain is b, the relay, a, which crosses one slow uplink for the writer behind b, where placement's order crossed up to three. With nothing measured and no relay, as in a data center before its first read, the chain is placement's order. So a chained put of `R` replicas is one round trip: until session version 5 the writer then asked each of the `R - 1` further targets for the unit's piece list, one `shard_pieces` call each.
2. Sign the manifest.
3. Put it in the path's record with a write quorum (§13.2).

A crash before step 3 leaves the previous version current. Concurrent writers to one path both succeed and become **siblings**: readers see a conflict, and both versions stay available, as the vision asks.

### 11.3 Deletion

A tombstone is a signed version of the path. Units stay until `TOMBSTONE_RETENTION` ends, so a deletion can be undone within that period: a restore commits the version before the tombstone again, with the same units. What frees units is the purge, one mark and sweep of the layer run at each scan by the first keeper alive (as each keeper sees it). The mark is the set of units some kept version names. A version is kept while it is current, while a snapshot names it, and until a later version of its path replaced it longer ago than its class's retention plus `CERTIFICATE_SKEW`: a deleted version and an overwritten one go the same way, so a path written over every day keeps 30 days of versions, not all of them. A Critical version yields only to an approved Critical deletion, never to an overwrite. The sweep asks every peer for the units it stored before `PURGE_WRITE_WINDOW` ago (`shard_list`, `UNITS_PER_LIST` at a time) and has it free those outside the mark (`shard_remove`); both take `DELETE`, a keeper's grant. So a unit no version ever named goes too, once it is older than the window: what a put that failed had stored, what the losing side of two repairs stored, what a holder that was away during an earlier purge kept. Nothing is recorded: a later round finds only what is still there. Units are shared by content (§5.3), so the mark must be whole: the purge runs only when the keepers listed every path, every history of more than one version and every snapshot from a quorum (`KeyList::complete`), since a unit a missed version needs would otherwise be freed; a path whose head was read from its history keeps every version. A holder keeps a unit stored within `PURGE_WRITE_WINDOW` (7 days, longer than any write takes): a write in flight may be about to commit a manifest that shares it. The holder bounds the cutoff by its own clock: whatever cutoff a list or a removal carries, a unit stored within `PURGE_WRITE_WINDOW` of the holder's clock is neither listed nor freed. A surplus copy of a unit that is still named, left on a holder a repair replaced, stays until the unit itself goes. Only a keeper the guild names holds `DELETE` (§6.5); a lying named keeper can still free units older than the window, of live files too, since a holder does not check the mark. The retention counts from the replacing version's timestamp (a Critical deletion's last approval) and also from when that keeper first saw the version, by its own clock, noted in its state: a version whose writer backdated it waits as long as any. A keeper that takes over counts from its own first sight, which only delays a purge. For Critical files, the tombstone needs `APPROVE_CRITICAL_DELETE` signatures from a configured number of distinct approvers (`critical_approvals`, default 2, the charter's in a guild with founders), each a decider the guild names (§6.5): the first approver's `rm` stores a pending tombstone beside the path record, each further approver adds a signature, and the tombstone becomes current once enough have signed. Copies already taken outside managed storage cannot be erased (§14).

### 11.4 Cached copies

A reader may copy a file it uses to a peer near it (`guildfs cache <path> <peer>`, a reader's cache, as BitTorrent peers seed what they fetched): each unit is fetched and checked as a read does, stored on that peer, and announced in the unit's provider record, `holder/<layer>/<unit id>`, which lists the peers holding it beyond its manifest. A read whose recorded holders all fail tries the announced ones, and the router chooses among them. Only replicated segments are cached, since one unit of an erasure code does not restore its segment. The same record carries the holders a repair announces (§13.5), so a cached copy counts for repair in place of a recorded holder that is gone, once its peer proves it holds the unit, and not otherwise. Purge does not free a cached copy; a peer that holds one may drop it.

### 11.5 Snapshots

A snapshot (`guildfs snapshot <name> [prefix]`) records the current version of every file under a prefix, read from a listing of every path, as one record of (path, version) pairs under `snapshot/<layer>/<name>`. Versions are immutable and units are shared by content, so a snapshot copies nothing. Restoring it (`--restore`) commits each named version again, as a new version, over whatever its path holds now, deleted or not. Purge keeps the units of every version some snapshot names, so dropping the snapshot (`--drop`) later frees what only it kept; purge stops when the snapshots cannot all be read from a quorum.

## 12. The mesh

Getting any two guild peers talking is the hardest part to get right in practice: most home machines sit behind NAT, many behind carrier-grade NAT, addresses change, laptops sleep. GuildFS does not invent a mesh; it combines what Syncthing, Tailscale, libp2p and Nebula already run at scale.

### 12.1 Principles

- **Address by key.** A peer is its public key. Addresses are hints that can change and are never trusted.
- **End to end authentication and encryption.** Every session is authenticated between the two peers and its frames are sealed end to end; a relay forwards frames it cannot read.
- **Relays guarantee connectivity; direct paths are an optimisation.** A peer that can make outbound connections can always be reached through a relay. Direct connections are tried in parallel and preferred when they work (Tailscale's DERP model [TSNAT]).
- **Separate discovery from transport.** `IPeerDiscovery` answers "where might this peer be"; `ITransport` turns those hints into a working session.

### 12.2 Sessions

A session starts with a handshake in which both peers prove possession of their Ed25519 keys and exchange their certificate chains. Each side sends a hello (magic, version, key, a fresh 32-byte random nonce and an X25519 key made for this session only), then an auth: its signature over its side (caller or callee) and both hellos, its own first, under the `guildfs session` domain, and its chain; binding the side means a signature cannot be reflected back as the other side's. The caller requires the answering key to be the peer it called; the callee hands the caller's key and chain to its handler as the credential. Every message is a frame: a u32 length, at most `MAX_FRAME_BYTES`, then the body; requests are a frame type and its payload, responses a status and the answer or the error. Both ends then derive one key per direction with `crypto_kx`, and every later frame is sealed with AEGIS-256 under its direction's key, in records of `SESSION_RECORD_BYTES` (1 MiB) sealed and opened on `PIECE_THREADS` threads at once, in place: each record's nonce is the frame's count, the record's index and the number of records, and the records' tags follow the frame, so a frame or record replayed, dropped, reordered or changed does not open (session version 4; version 3 sealed with XChaCha20-Poly1305, six times slower on a processor with AES). Sessions are sealed whatever cipher seals the units, `plain` included. The exchange keys are signed with the hellos, so a relay cannot put its own in. This follows the WireGuard and Noise pattern [WG] with libsodium's audited primitives. A session is bound to the remote peer's key, not to an address, so it survives a switch from relayed to direct.

`TcpDirect` keeps up to `SESSIONS_PER_PEER` (4) outbound sessions per peer: a call takes the least used one, and opens another while every one is busy, so a holder forwarding a chained put never waits for a session another chained put holds until its own holders answer. It retries a call once on a new session when the old one fails, since the peer may have restarted. Inbound calls from every session go through one bounded queue (`BoundedQueue`) to `DISPATCH_THREADS` (4) dispatcher threads, but for chained puts and indirect probes, which call other peers: the session's own reader runs them, as it waits for their answer anyway. In a shared pool, chained puts that cross each other (A to B to C, B to C to A, C to A to B) took every thread and waited on each other until they timed out, and 8 writers on 6 peers wrote at 15 MB/s instead of 270 (`bench_guild`); one session per peer pair made the same cycle. A peer's own calls to itself reach its node from its maintenance thread. Fetches of pieces and piece hashes only read, so a peer runs them together under a shared lock, and every other call alone under the same lock (`engine/standard/peer.cpp`); storage backends accept concurrent const calls. A `ping` frame answers with nothing; `guildfs status` uses it. A caller whose credential the callee does not admit (no member, expired, revoked) has its first call answered with the reason, `refused: ...`, if that call is no larger than a handshake frame, and the session is then closed.

On a session, `ITransport` is request and response: `call(to, frame type, payload, timeout)` on one side, `serve(handler)` on the other, with the caller's verified credential given to the handler. Payloads are encoded by the fixed `wire/` module; a unit reference is layer (u32, little endian) and unit id (32 bytes). `shard_get` names a unit, its first piece and a piece count, at most `PIECES_PER_CALL`; `shard_pieces` returns a unit's size (varint) and piece hashes; `shard_remove` carries the time the unit must have been last stored before; `shard_list` carries the same time and the unit to list from, and returns the ids of the next `UNITS_PER_LIST` units of that layer in order. Frame type values are append only.

### 12.3 Discovery (`IPeerDiscovery`)

| Implementation | How it finds peers | Taken from |
|---|---|---|
| `StaticAddressBook` | Addresses from configuration | Baseline; the course cluster; any overlay network |
| `Rendezvous` | Peers register signed address records with keepers that have a public address, and look others up there | Syncthing global discovery, Nebula lighthouses |

In v1 the records live in the control plane, on the keepers, under `member/<key>`: each peer announces, once at start and then every `repair_scan`, its addresses (for a peer behind a NAT, its relay as a relayed path), its failure domains, capacity, whether it keeps and a hash of the settings every member must share (seed and root, redundancy and its parameters, placement, cipher, identity, control), signed by its key and carrying its chain; every peer and client reads them all, keeps per key the newest whose signature holds and whose chain grants a storage peer's rights (a keeper's, for one that says it keeps), and learns their addresses. A record adds its peer to the layout as a member, never as a keeper: keepers are votes, named in the guild file (§6.5). So a new peer or client needs the guild's identity material and the keepers in its guild.toml: it reads every other member from the records. Learning the other keepers' addresses from the one it reaches is not built. A keeper guild.toml marks `reachable = false` with no relay named is reached only through the relay its record names, so until the records are read each call to it waits a connect timeout: a peer takes the other such keepers as down for its first `KEEPER_DOWN_MEMORY` (asked only when the others fall short of a quorum, so no write is accepted on fewer), and a client reads the member records from the keepers that answer directly before it opens the path records on all of them. In a guild without a charter, nothing else checks those settings, so a peer or client that reads a record whose hash differs from its own warns on stderr, naming the member, and takes it all the same. Records do not expire yet, and carry no address observed by the keeper (§3.1). guildfs.ini picks the discovery: `rendezvous`, the default, over the guild file's addresses, or `static_address_book` alone, which reads and announces no records; rendezvous keeps its records on the keepers, so it needs control `quorum_store`, and a peer that joins from a keeper's address needs it. A peer's first scan runs at once, so a peer that joins is announced and learns the members without waiting a `repair_scan`; a scan that is asked to stop ends after the file or record in progress. A quorum store keeps the layout of keepers it is given, and marking the dead ones is the liveness view's job, not its own.

### 12.4 Connecting (`ITransport`: `TcpDirect`, the mesh in v1)

For a target peer, the transport tries every candidate path at once, as ICE [ICE] and Happy Eyeballs do, each for at most `CONNECT_ATTEMPT_TIMEOUT` (4 s), and keeps the first that completes the handshake; the other attempts run to their end on their own threads and their sessions are closed. A peer with a single path is tried on the caller's thread. The paths:

1. **Direct**, to an address from configuration or rendezvous (LAN discovery is deferred, §3.1).
2. **Public direct**, to an address reported by rendezvous (works when the target has a public address or a forwarded port).
3. **Relayed**: both peers keep an outbound connection to a peer holding `RELAY`, which forwards the session between them. This works through any NAT, including carrier-grade NAT, because neither peer accepts an inbound connection. Taken from libp2p circuit relay, Syncthing relays and Tailscale DERP; TURN [TURN] is the standard form of the same idea.

While relayed, the transport tries a direct path again every `UPGRADE_INTERVAL` (30 s) and moves the session over when one works: later calls take the new session, and a call in flight finishes on the old one. A relay is a peer with `relays = true` in guild.toml, whose certificate grants `RELAY`; a peer behind a NAT names it (`relay = "<name>"`), or with `reachable = false` and no relay named picks one at start: it reads the member records from the keepers its guild.toml lists and takes the first member in key order whose certificate grants `RELAY`, that announces a direct address and answers a ping. It keeps one connection parked there, renewed every `STANDBY_REFRESH` (60 s) so NAT mappings stay open. A caller connects to the relay and asks for the peer (a relay request in place of a hello, §12.2); the relay wakes the parked connection, answers both with an empty frame and copies bytes between them, and the two ends then run their own handshake through it, so the relay sees only sealed frames and cannot pose as either end. Relayed traffic uses the relay's uplink, and POR counts it as a resource (§10.2): the transport tells the engine which relay a holder is reached through before each read chooses among its holders. A relay asked for a peer that has no connection parked waits for that peer's next one, up to `HANDSHAKE_TIMEOUT`, only if the peer parked there before: a connect to a peer it never saw is refused at once and costs the relay nothing.

### 12.5 Hole punching

Most NATs can be traversed directly by **UDP** hole punching [Ford2005] [TSNAT] [libp2p]; TCP simultaneous open works far less often. v1 carries sessions over TCP, so relayed peers stay relayed. A QUIC transport with coordinated UDP hole punching (libp2p DCUtR) is the planned next `ITransport` implementation. It is the main thing between a working guild and an efficient one.

### 12.6 Running on an existing overlay

`TcpDirect` with `StaticAddressBook` works unchanged over any overlay network that already gives every peer a reachable address: WireGuard, Tailscale or Headscale, Nebula, ZeroTier. This is a supported deployment, and the fallback if the native mesh is late.

### 12.7 Testing it

The course cluster has no NAT, so the mesh is tested on emulated networks: Linux network namespaces joined by virtual links, NAT applied with `iptables` masquerading (endpoint-independent and symmetric variants), and loss and delay with `tc netem`. Peers behind two different emulated NATs must reach each other through a relay (Roadmap P5).

## 13. Metadata and fault tolerance (`IControlPlaneBackend`: `QuorumStore`)

No leader. Each kind of metadata uses the simplest proven mechanism that fits it.

### 13.1 What there is, and how it is kept

| Metadata | Writer | Mechanism | From |
|---|---|---|---|
| Charter: founders, keepers, deciders, rules, formats | A quorum of the founders | A canonical document sealed by a majority of the founders, kept in guild.toml; a version replaces the one before (§6.5) | Ceph's monitor map, agreed by signatures instead of Paxos |
| Membership | Any member holding invite, from a founder | Self-validating certificate chains, several roots (§6) | SPKI, UCAN |
| Revocations | Any founder (§6.3) | Grow-only set, the earliest time kept per certificate, stored on the keepers and read by every member | CRDT |
| Member records (peer descriptors) | Each peer, for itself only | Signed record on the keepers with addresses, domains, capacity; the newest valid one wins; never makes a keeper (§12.3) | Syncthing, Nebula |
| Layout | guild.toml's peers and the member records; the keepers only from guild.toml | Versioned by epoch; highest epoch wins | Ceph maps, Garage layouts |
| Path records | Any writer with `WRITE` | Multi-value register with version vectors, quorum replicated on keepers | Dynamo, Riak, Garage |

Nothing here needs a consensus protocol. What all members must agree on changes at human speed and is agreed by the founders' seals before the data path (§0.1); everything that changes per operation is a CRDT or a quorum-replicated register. Votes are counts of named keys: a record's quorum is over the keepers the guild names, and a Critical deletion's approvals over its named deciders (§6.5).

### 13.2 Path records

Each path's record is replicated on `METADATA_REPLICAS` keepers chosen by GCRUSH over the keepers, with equal weights and without the host level: what places a record is only what the charter seals (each keeper's key, owner and region), not the capacity or host a member's guild.toml gives, so every member computes the same replicas for a key. The keepers are the peers guild.toml marks `keeper = true`, which in a guild with founders are the charter's (§6.5); a member record cannot add one, so nobody wins a quorum by announcing peers. A keeper's replica takes a put from a member holding `WRITE`, from a holder of `KEEPER` (a repair's commit), and from any storage peer for its own member record; it serves reads to `READ`. A write goes to all of them, in parallel, and succeeds once `METADATA_QUORUM` acknowledge; a read asks all, in parallel, waits for a quorum, merges the answers and writes the merge back to stale replicas (read repair). Writes carry the version vector the writer read, so a write that did not see another becomes its sibling rather than overwriting it. Each sibling is signed by its writer over the record's key, its dot, its past and its value, and its dot's writer id is the hash of the signer's key and a salt drawn once per state directory, so a member writing from two places has two ids and nobody writes under another's; a keeper refuses a put carrying a sibling that fails this check, so junk and forged dots never reach its disk, read repairs included. A reader merges only siblings whose signature holds, so one keeper cannot hide a record behind an unsigned sibling whose past covers every dot. A path's history records (`version/...`) are append only, on the replica and in a reader's merge: a sibling there is added and never drops another, whatever its past says, so a member with `WRITE` cannot erase a version by putting a sibling whose past covers it. The replica is handed which keys these are (`RecordReplica::AppendOnly`). A history key then holds at most `MAX_RECORD_SIBLINGS` siblings; an honest one holds one per writer that wrote that version (one, without a clash). A flood of junk siblings fills the key up to that bound and is refused past it: what is stored stays, but a version not yet written there can no longer be. Replicas compare Merkle trees of their records in the background (anti-entropy) [Dynamo]; this pass is deferred in v1 (§3.1).

With `METADATA_QUORUM = 3` of 5, reads and writes overlap, so a read sees every acknowledged write, and nothing is ever lost to a partition. Five, not three, so a record keeps a write quorum through the loss of two keepers, as an Archive file keeps a unit: with three, two lost keepers left some records without one, and repair could not commit what it rewrote. A read that reaches fewer than a quorum of a record's keepers still answers, with what those hold, marked incomplete (`guildfs get` and `ls` say so): nothing that writes (put, rm, restore, repair) or destroys data (the purge of a deletion) acts on an incomplete read, since a version number taken from it could clash with ones it missed. Reads thus survive four lost keepers of a record, writes two. A listing is one scan (`IControlPlaneBackend::scan`, frame `record_scan`), not a read per path: every keeper answers the records it holds under a prefix, about `SCAN_BYTES` at a time from the key it is given, and the client merges each key's record from that key's own replicas as a get would, read repair included, going on from the last key every keeper has passed. A scan is complete while fewer keepers are silent than a quorum. The history of a path, the snapshots and the member records are read the same way. What the store does not offer is a single order of operations: there is no compare-and-swap on paths. The vision accepts that trade explicitly ("detect conflicting updates, keep both versions").

### 13.3 Liveness

Failure detection follows SWIM [SWIM]: each peer probes one member per `GOSSIP_HEARTBEAT`, round robin; a peer that does not answer a probe is probed indirectly through `SWIM_INDIRECT` other peers before being suspected, so one broken link (common with NAT) does not mark a healthy peer dead. A suspected peer that stays silent for `DEAD_TIMEOUT` is declared unreachable. In v1 each peer keeps its own view: at the tens of peers a guild has, every peer probing every other is cheap, so suspicion is not disseminated, and peer descriptors are not gossiped yet (the layout comes from guild.toml and the member records on the keepers, §3.1, §12.3).

### 13.4 Layout changes

When a keeper sees a lasting change (a peer joined, left for longer than the repair delay, or changed capacity), it computes the new layout and gossips it with the next epoch. Two concurrent proposals resolve deterministically (higher epoch, then smaller hash). During a change, path records are looked up on their replicas in both the new and the previous layout, as Garage does, so no record is unreachable while replicas move; units need no such lookup, since readers use the holders each manifest records (§5.3). Not yet in v1 (§3.1). What is built: members announced in records join the layout as members only (§12.3); the keepers change only with the guild file, which in a guild with founders means a new charter sealed by a quorum of them (§6.5), and a member takes it at its next start. Between the round a member sees the next charter on the keepers and that restart, members run two charters, whose keepers may differ, so a record written by one could miss the replicas the other reads. From that round on the member therefore holds two layouts for the records (`watch_charter` hands the next charter's keepers to `QuorumStore::publish_layout`): it reads a key on its replicas in both and merges them, a put needs a quorum in each, and one scan of every record at that moment, then every later read, puts each record on the next layout's replicas by read repair. A member started on the next charter holds that layout alone. What is left open is one scan interval: a member still on the charter before, which has not yet seen the next one, writes to its own keepers only, and a member already restarted reads such a record once a member holding both layouts has scanned or read it.

### 13.5 Repair

Each segment's **primary** (the first of its holders, in the manifest's order, that this peer does not suspect) checks its units, as a Ceph primary does for its placement groups; there is no central scheduler. A holder whose own unit failed a scrub (§11.1) rewrites the segment itself, since no other peer knows.

A scrub only catches honest damage. To catch a holder that lies, the primary also **audits**: in each repair pass, with odds of 1 in `AUDIT_ODDS` (16) per segment, it asks one other holder it does not suspect, at random, for the unit's piece list and one random piece, and checks them against the unit's id. A holder that fails is treated as holding nothing: the segment is rewritten at once, without the class's delay, on targets other than that holder. At these odds a holder that lies is caught within a few days of scans. The `selective` scan (§13.5) reads only the files a change touched, and looks at every file once in `SCAN_FULL_EVERY` (60) passes, an hour at one pass a minute: the safety net for a change it missed. It also says when a pass lists the files again (`IRepairScan::lists`): on that full pass, when a keeper changed state (suspected, back, out of the live keepers) and after a scrub found damage; the passes between work from the listing the repair kept, so an idle guild is not read and verified by every keeper at every pass (performance.md, iteration 5). A file written between two listings was placed on live peers and has nothing due before a keeper changes state, which lists it; at worst it waits for the full pass. A unit of the peer's own that a scrub found damaged changes no holder and no version, so the scan is told by the scrub: when a scrub finds other damaged units than the one before, the next pass looks at every file. A unit a scrub found damaged stays listed as damaged in the peer's state, restarts included, and each scrub finds it again, until the put that brings it back replaces it.

- A unit unavailable for less than the class's repair delay is left alone: most unavailability is transient (Google measured most outages under 15 minutes [Ford]; GFS and Colossus wait before re-replicating).
- After the delay, or at once when a single unit is left, the primary regenerates the missing unit (from any `k` units, without the key) on the next GCRUSH target. Storj [Storj] likewise repairs only at a threshold.
- Files are repaired in order of remaining margin (the fewest live holders of any of their segments), then class (Critical first), as HDFS prioritises under-replicated blocks.

The primary reads the segment's stored bytes, which needs no key: from its own replica when the segment is replicated, since the primary is a holder and that copy crosses no uplink, else (and when its copy fails) from live holders as a read takes them. Left to the router, which ranks holders it has no sample of by id, a primary whose id is above the other holders' would read each unit across another survivor's uplink, the one that survivor needs for its own share of the repair. Since GCRUSH draws each segment's holders in a random order, the primaries of a lost keeper's segments are spread evenly over the survivors (1/(n-1) each over many segments), so the repair is declustered: each survivor sends its share through its own uplink. It then encodes its units again (the same ids) and places them over the keepers it does not suspect; placement is stable, so the units of live holders stay where they are and are not sent again, and only the lost ones move. The repair writes no version of the file. It announces each new holder in the unit's provider record, `holder/<layer>/<unit id>`, the record a cached copy is announced in (§11.4): one small record per moved unit, where until 2026-12-12 it committed a version of every file the lost keeper held, signed by the repairer, which readers then had to check against the nearest writer's version at one record read per repair. A manifest is now signed by a member holding `WRITE` and by nobody else; a record signed with `KEEPER` alone is never a version. Whoever goes by a manifest whose holder is gone asks the provider record for that unit and takes an announced holder in its place: a read once its recorded holders fail, a listing for a holder that is silent or revoked, a restore, and the next repair pass, which counts an announced holder only once it proves it holds the unit (its piece list, checked against the id), since an announcement is any member's word. So a keeper's loss costs one record write per unit it held, units shared by versions and files counting once, and no read of a healthy file pays anything. A holder that failed an audit stays named by the manifest, with its replacement announced beside it; a path whose current records are all untrusted is read from its history until a writer writes it again, as no keeper commits it. A write that came in meanwhile needs nothing from the repair: it names its own holders. Keepers scan for repairs every `REPAIR_SCAN_INTERVAL` (`[repair]` in guildfs.ini, a machine's setting). The copies of each class and the two repair delays are the guild's: the charter's in a guild with founders (§6.5), else guildfs.ini's. The pass, the audits and the purge are the `repair` module's (`StandardRepair`, over the order its `IRepairScan` gives); the engine hands it the file layer, the liveness view and the transport as functions (`RepairInputs`), each called once per file, segment or unit.

Repair throughput is limited by uplinks (§14), so the report measures it on the cluster with bandwidth limits applied.

## 14. Known limitations

- **Incentives.** Members keep each other's data because they belong to one group, as in Tahoe's friendnets. Nothing makes a stranger do it.
- **Correlated failures.** Owner and region domains capture the obvious causes, not all of them; the loss formula (§1) stays a lower bound.
- **Repair over home uplinks.** Replacing 4 TB over a 20 Mbps uplink takes about 19 days, during which the data is under target. Durability therefore rests on keepers with good uplinks, and a guild of desktops only gets Default-class guarantees.
- **NAT.** Without UDP hole punching (§12.5), peers behind NAT on both sides always go through a relay, and relays bound throughput.
- **Consistency.** Paths are eventually consistent with siblings; applications that need a single order (databases, lock files) should not run on GuildFS.
- **Revocation and deletion.** Neither can take back bytes a peer already read or copied.
- **Scale.** Full-membership gossip and rendezvous at the keepers fit tens of peers, not thousands.
- **Keys.** A guild without a root key (tests and demos) derives every key from its seed (guildfs.ini), so whoever knows the seed can act as any member or as the root. With a root key, a stolen identity file is good until revoked or until its certificate expires; a founder's is worse, since its certificate never expires and only a new charter without that founder takes its rights away, and a signer chooses the timestamp its chain is judged at, within that chain's validity.
- **Trusted members.** Keepers do not parse the records they hold, so any member with `WRITE` can store junk records (revocations included) or, outside the append-only history, dots and pasts that replace what a record holds or make other writers' later puts look already known (the head of a path, which a later write or a repair restores from the history); readers drop what does not verify, but the keepers spend storage and a read per record on it. A revoked peer gets no new units and no repairs, and the keepers store again what it holds, but the path records placed on a revoked keeper stay there until guild.toml drops it.
- **Conflicts and repair.** A repair writes no version (§13.5), so a conflict between siblings stays until a writer writes the path again; a read returns the newest and says how many are current.
- **Handshake floods.** Connections that have not finished their handshake share `MAX_PENDING_HANDSHAKES` places, the oldest dropped for a new one, so a member gets in during a flood; but a member whose handshake is slower than the flood's rate can be dropped and must retry.
- **What members say about themselves.** A member record (§12.3) carries the capacity and failure domains its peer claims; nothing but the peer's certificate vouches for them, so a peer that overstates its capacity draws more units and one that invents regions weakens the Critical rule. Members are expected to be honest about these; certifying them is open.
- **Acknowledgments.** A writer believes a holder that says it stored a unit. For a chained put each holder signs that it stored the unit, so a forwarder cannot answer for a holder after it, and a holder that signs is accountable for it; but the signature proves only that the holder's key said so when it stored the unit, not that the holder kept the bytes, nor that it still holds them later. Audits (§13.5) catch that.
- **Long-running clients** read the member records when they open, then again at the first call once `repair_scan` passed since, and at the call after a put that failed; the new layout is swapped in whole, and a call in flight keeps the one it took. So `sync --watch` or the backend finds a peer that joined, or a relayed path announced, after it started, at most one `repair_scan` late; `status` alone reads no records, so it shows them from the next file call on.
- **Relays.** A connect request to a relay is not authenticated, so anyone can use a relay's bandwidth to reach a parked peer, though not past that peer's handshake.
- **Convergent keys** are derived from the plaintext before the codec, with the codec's id and the cipher's primitive (§5.4), which is safe only while a codec is deterministic, as `Raw` and LZ4 at one library version are: a codec whose output changed between two versions would have to take a new id.
- **What a keeper can do to what it holds.** A holder can always delete or damage the units on its own disk, and no rule stops it. Durability rests on the other copies, kept by keepers of distinct owners, on the audits that find a missing or damaged unit, and on repair. A named keeper can also ask the other holders to free a unit when it purges: they refuse for any unit stored within `PURGE_WRITE_WINDOW` of their own clock, and beyond that they take a named keeper's word, so a named keeper that turns against the guild can make them free older units. This is accepted: a keeper is vouched by the founders, by name, and a guild takes one out by revoking it (§6.3). An audit shows that a holder can produce the pieces it is asked for, not that it keeps them: a holder that fetches them from another holder when asked passes.
- **A damaged copy left behind.** A keeper that finds one of its own units damaged rewrites the segment at its next repair pass. If it suspects another holder at that moment, placement may give the unit to another keeper: the file is whole again and names that keeper, but the damaged copy stays on the first one's disk, is reported at each of its scrubs, and is freed only with the file. Seen in 2 of 14 runs of matrix D3 under load.
- **Keepers whose clocks run ahead.** A retention is counted on each keeper's own clock. If a quorum of keepers runs ahead by more than a retention (30 days for Archive), they purge a deleted or overwritten version that a member on the right clock still believes restorable. A restore asks the holders whether they still store the units before it commits, so it then fails and says the units are gone, where before 2026-11-25 it answered ok on a file with no copy left; nothing brings the units back. One keeper ahead alone frees nothing the others hold. Keepers need clocks that agree far within the retention.
- **What health tells.** `ls` says who answers, not what they hold: `protected` means every holder a manifest names is reachable, `at risk` that some are not. A file whose every copy is damaged or was freed still shows one of the two until a read meets it; a read never returns wrong bytes, and a keeper's scrubs and audits find damage and say so on its stderr, but nothing carries that to a listing.
- **A founder who seals two charters of one version.** Any two quorums of founders share a member, so two different charters of the same version can each be sealed only if one founder seals both. Members then run one or the other, each half applying its own rules (the approvals a Critical deletion needs, for one). A member that reads the rival from the keepers' record says so once on stderr, naming the version; nothing stops either half. The founders must seal the next version together.
- **A damaged records or state file.** A keeper whose `records` or `state` file fails its check refuses to start, rather than serve from a store it cannot trust, and says which file and that it can be moved away: a keeper's records are copies the other keepers hold and reads refill them, and a peer's state (the revocations it read, the charter it accepted, when it first saw each deletion) is read again. A client under `local_store` has no other copy of its records.
- **The mount.** No write in place of a stored unit, no locks, no hard or symbolic links; no mode, owner or time is kept (a change of one is accepted and forgotten); a folder that holds files is moved file by file.
- **Bounded histories.** A path's record holds at most `MAX_RECORD_SIBLINGS` siblings and its version vector `MAX_VECTOR_ENTRIES` writers: once 256 state directories wrote one path, no new one can, and a replica that drifted past a bound is outvoted by the others or, if none agree, makes the key unreadable. A member that writes version `UINT64_MAX - 1` leaves a path no version numbers. A path's history is read from the version keys present, oldest first, and stops at the first number no key holds: a version a writer numbered past a gap (say 2^40 on a path at 3) is current while it heads the path but is no part of its history, nor is any version after it, so those cannot be restored, and their units are kept only while current. A write numbers its version right above the newest trusted one, so an untrusted record, whatever it numbers, makes no gap. The purge and a restore need the history listed from enough keepers that no key is missing; a gap no longer stops them. A history that cannot be listed whole still stops the purge of the whole layer, not of one path: a version its keepers did not list may share units with another path's deletion.
- **History reads.** A head whose current records are all untrusted, or a deletion that is not Critical over a Critical version (which needed no approvals and so does not count), is read from the history at the cost of a scan of it, until a writer writes the path again: no keeper commits a version (§13.5).
- **Slow peers.** Indirect probes and chained puts run on their session's reader, so they never wait for one another; but a cycle of chained puts that holds every one of the `SESSIONS_PER_PEER` sessions of each pair on it (12 chains at once on a ring of 3 peers) still waits until the calls time out, and the writer then sends the units itself.
- **File size.** A file's manifest must fit one record (`MAX_RECORD_BYTES`, 8 MiB), and `put` checks it before sending anything, counting every segment at `SEGMENT_MIN_SIZE`: a file of up to about 360 GiB at 3 replicas is always accepted. Splitting manifests over records lifts this (structuralBlockers.md, S7).
- **Orphan units.** A unit no version names is freed by the purge once it is older than `PURGE_WRITE_WINDOW` (§11.3), so the space of a put that failed comes back after 7 days, not at once. A surplus copy of a unit a version still names is not counted and stays until the unit goes.
- **Clocks.** A restore judges a tombstone's retention by the writer's timestamp, so a writer whose clock runs ahead shortens the time a deletion can be undone; the purge waits from the keeper's first sight as well, and `CERTIFICATE_SKEW` longer (§11.3).
- **No owner of a file.** Rights are held for a layer, not for a path: any member who may write may write over or delete any file of the layer. What protects a file is that nothing is destroyed at once: an overwrite is a new version and the old one stays in the history, a deletion can be undone within its retention, and a Critical deletion needs the deciders. Per-path rights would be a second layer or a grant per prefix.
- **What a revoked reader still knows.** A layer's secret is not rotated (§5.4), so a member who read it keeps it after being revoked and opens any sealed unit they can still obtain. Peers refuse their requests; a peer that colludes with them does not. Rotating means a new layer.
- **Revoking a member** (§6.3) loses no file: what it signed before the time of its revocation is still trusted. A stolen key is revoked from the time of the theft, which hides what it signed since, its owner's own writes of that time included, until someone writes those versions again. A revoked peer's units are stored again from the other holders; revoked at once while it held the only copies left of a unit, that unit is lost, which is what a time ahead is for. For an ordinary member any founder revokes, whoever invited it. Revocation by an inviter who is no founder is not built.
- **No quota.** The charter fixes what each class costs, not how much a member may store: any writer may choose Critical for any file. A guild is people who trust each other, and the TUI shows who stores what; a limit per member would have to be counted by the keepers at commit.
- **Storing is not owed.** A certificate lets a device store; nothing obliges it to. An audit (§13.5) finds a holder that stopped holding and repair moves the units, so the promise rests on the keepers the charter names, and on their owners' word.
- **The root and the founders.** The guild is named after one key, `[guild] root`. Any founder revokes any member, so a guild whose root left still removes the members the root invited. One founder alone revokes: a founder that turns against the guild can revoke every member, and only a new charter without it (a quorum of founders) ends that.
- **A guild of two founders** needs both to seal a charter, so losing one freezes its rules, keepers and deciders, though files stay readable and writable. One founder or three avoid it.
- **A charter is adopted at a restart, from the member's own file.** A member keeps the charter it accepted and takes a newer one from its `guild.toml` only if a quorum of the kept one's founders sealed it (§6.5). The keepers publish the newest charter, but a member only reads that it exists: someone still hands every member the new `guild.toml`, version by version. A keeper two or more versions behind the record cannot check it and overwrites it with its own, so while keepers are that far apart the record goes back and forth, and a member warns once per version. A member's first charter is trusted as its file gives it, and a member whose state directory is wiped starts over.
- **Files and folders.** A path is a file or a folder, never both: a put, a rename or a restore is refused where a part of the path above is a file, or where files lie under it (read while the units are stored, so it costs a put no round trip). Two writers that create `a` and `a/b` at the same moment are not stopped.
- **Not POSIX.** Whole versions under paths: no write in place, no lock, no hard link, and a rename (`rename_file`, `guildfs mv`, the mount and the Spark connector) is a new record at the new path, naming the units the old path named since units are shared by content, then a tombstone at the old one: no byte moves, but it is two commits, not one atomic step, so a rename that stops halfway leaves the file under both paths. A Critical file is not renamed, as its deletion needs approvers. A path written by two members at once keeps both versions; a read returns the newest and a listing shows the conflict. A read may name a version, which is served while its units last (§11.3): the mount reads the version a file had when it was opened, so a file removed or written over while open is still read to its end, as POSIX has it. The mount and the Spark connector work within that.
- **Evaluation.** The course cluster is containers on one physical server: failure domains, NAT, bandwidth limits and churn are emulated, not measured on real homes.

## 15. Repository layout

```
guildfs/
  core/
    common/         Result<T>, assert, clocks, config, crypto, queues, threads, interface base, vocabulary types
    file/           api.hpp + posix/, windows/: whole-file reads, durable replacement, locks (an OS module)
    net/            api.hpp + posix/, windows/: TCP stream sockets for tcp_direct (an OS module)
    wire/           frame payload encoding (fixed format)
    manifest/       manifests, tombstones, version vectors (fixed format)
    identity/       api.hpp + delegation_chain/, flat_acl/
    placement/      api.hpp + gcrush/, round_robin/
    redundancy/     api.hpp + replication/ (erasure/ is the stretch phase, P8)
    codec/          api.hpp + raw/, lz4/
    cipher/         api.hpp + aead/ (xchacha, aegis) + plain/
    charter/        the guild's charter: canonical encoding, seals, soundness, succession
    routing/        api.hpp + por/, greedy_nearest/
    storage/        api.hpp + local_disk/, in_memory/
    control/        api.hpp + quorum_store/, local_store/
    transport/      api.hpp + in_process/, tcp_direct/ (mesh/ in P5)
    discovery/      api.hpp + static_address_book/ (rendezvous/ in P5)
    chunking/       api.hpp + gear/, fixed/
    write/          api.hpp + chain/, direct/
    fetch/          api.hpp + static/, dynamic/
    liveness/       api.hpp + swim/, heartbeat/
    repair/         api.hpp + full/ (the repair scan's order), standard/ (the pass, audits, purge)
    guild/          the guild's description (GuildConfig, GuildFile, Machine) and invalid()
    engine/         api.hpp, roles.hpp + standard/: node, segment read and write, whole files
                    and their versions, snapshots, what repair and purge are handed, the client
                    and peer roles, the orchestration over every module's interface
    registry/       the one place that names implementations, built by name for each role
  app/              the bridge: guildfs.ini, guild.toml, the backend and its local interface
  cli/              the guildfs command, a client of the backend in pure Python
  deploy/native/    guildfsd, the backend's main; guildfs_mount, the FUSE mount
  tests/ fuzz/ tools/
  bench/            microbenchmarks; sim/, the routing simulator (an evaluation tool, outside core/)
  deploy/           Slurm scripts; network-namespace NAT scenarios; mixed/, a Linux and a Windows peer
  docs/
```

## 16. Parameters

All live in `core/common/config.hpp`, as defaults. A machine's `guildfs.ini` sets the ones that are its own to choose: the guild's rules in `[redundancy]`, `[deletion]` and `[repair]` (the charter's, in a guild with founders, §6.5), and in `[tuning]` what changes no format and no promise, so members may differ: `relay_upgrade_seconds` (`UPGRADE_INTERVAL`), `keeper_down_seconds` (`KEEPER_DOWN_MEMORY`), `heartbeat_seconds` (`GOSSIP_HEARTBEAT`, kept under `DEAD_TIMEOUT`), `audit_odds` (`AUDIT_ODDS`), `full_scan_every` (`SCAN_FULL_EVERY`), `eta_scale` (`ETA_SCALE`), `chain_cache_entries` (`CHAIN_CACHE_ENTRIES`), `piece_threads` (`PIECE_THREADS`), `sessions_per_peer` (`SESSIONS_PER_PEER`), `hedge_factor` (`HEDGE_FACTOR`), `hedge_floor_ms` (`HEDGE_FLOOR`), `parallel_calls` (`MAX_PARALLEL_CALLS`), `write_spares` (`WRITE_SPARES`). `RPC_TIMEOUT` and `PING_TIMEOUT` stay constants: each is read in five modules or more. The reference `guildfs.ini` lists every key at its default, and a test holds it to the code.

| Name | Default | Meaning | Source |
|---|---|---|---|
| `SEGMENT_SIZE` | 64 MiB | Largest segment | GFS chunk size |
| `SEGMENT_MIN_SIZE`, `SEGMENT_CUT_BITS` | 16 MiB, 24 | Smallest segment but a file's last, and the gear hash bits a boundary needs: segments of about 32 MiB on average | LBFS, FastCDC |
| `PIECE_SIZE`, `PIECES_PER_CALL` | 1 MiB, 4 | Pieces a unit is hashed, fetched and checked by, and how many one call carries | BitTorrent v2 |
| `PIECE_THREADS` | 8 | Threads that hash, seal or open the pieces of one unit at once, and that code a segment's units | |
| `READ_AHEAD` | 2 | Segments a whole read fetches ahead of the one it waits for (§10) | |
| `CHAIN_PART_BYTES` | 4 MiB | The parts a chained put sends a unit in (§11.2) | |
| `SCAN_BYTES` | 4 MiB | Records a keeper answers a scan with at a time (§13.2) | |
| `PURGE_WRITE_WINDOW` | 7 d | A purge leaves alone a unit stored again this recently (§11.3) | |
| `UNITS_PER_LIST` | 262,144 | Unit ids a holder lists in one answer to a purge (§11.3) | |
| `MAX_DELEGATION_DEPTH` | 8 | Longest delegation chain | |
| `R_DEFAULT_SWARM` | 1 | Units for Default, placed while rarest-first is deferred (§3.1) | |
| `R_DEFAULT_ARCHIVE` | 3 | Copies for Archive under `redundancy = replication` | GFS, HDFS default replication |
| `R_DEFAULT_CRITICAL` | 5 | Copies for Critical under `redundancy = replication` | |
| `RS_K`, `RS_M` | 4, 2 | Erasure data and parity units of an Archive or Critical segment, the default: 1.5 bytes stored per byte, any two keepers lost | HDFS erasure coding, Storj |
| `ETA_SCALE`, `GAMMA` | 40, 0.99 | POR sharpness and cost discount | |
| `METADATA_REPLICAS`, `METADATA_QUORUM` | 5, 3 | Path record replicas and quorum: writes survive two lost keepers, as Archive data does | Dynamo, Garage |
| `GOSSIP_HEARTBEAT` | 1 s | Interval of liveness rounds: one member probed per round (§13.3) | |
| `SWIM_INDIRECT` | 3 | Indirect probes before suspicion | SWIM |
| `DEAD_TIMEOUT` | 10 s | Silence before a suspected peer is unreachable | |
| `REPAIR_DELAY_CRITICAL` | 15 min | Unavailability before repair, Critical | Ford et al. |
| `REPAIR_DELAY_ARCHIVE` | 24 h | Unavailability before repair, Archive, while more than one unit is left | Storj thresholds |
| `RPC_TIMEOUT` | 5 s | Deadline of every call, plus its transfer time for a call that carries a unit | |
| `REPAIR_SCAN_INTERVAL` | 1 min | How often a keeper looks for segments to repair and deletions to free | |
| `SCRUB_INTERVAL` | 24 h | How often a peer reads back every unit it stores (§11.1) | GFS chunk checksums |
| `CRITICAL_APPROVALS` | 2 | Distinct approvers a Critical deletion needs, unless guildfs.ini says otherwise | |
| `MAX_RECORD_SIBLINGS` | 64 | Concurrent versions a path record keeps before a write must resolve them | |
| `MIN_TRANSFER_BYTES_PER_S` | 1 MiB/s | Slowest transfer a call's deadline allows for, below a 20 Mbit/s home uplink | |
| `TOMBSTONE_RETENTION_*` | 30 d, 90 d | Recovery period after deletion | |
| `MEM_LIMIT` | 512 MiB | In-flight memory per peer: inbound requests and answers a transport holds at once | A client's backend stays under it too, whatever the file's size: a write holds one window of a segment and two prepared segments, a read one segment; measured at about 410 MiB writing and 200 MiB reading a file of 1.28 GB (matrix D2) |
| `RELEASED_ABOVE_BYTES` | 8 MiB | A freed buffer this large goes back to the system at once | Below a segment's smallest size, above a piece. Without it glibc kept freed segments in its arenas and a writer's memory grew with the file (decisions.md, 2026-11-25) |
| `POR_HORIZON_QUANTILE` | 0.9 | Quantile of transfer times that sets POR's horizon `H` | |
| `POR_PRIOR_BYTES_PER_S` | 100 MB/s | What POR assumes of a peer before it is measured, at most | |
| `POR_MIN_COST_FRACTION` | 0.1 | Floor of POR's optimistic cost, as a fraction of the mean | |
| `POR_INITIAL_HORIZON_S`, `POR_MIN_HORIZON_S` | 1 s, 1 µs | POR's horizon before the first observation, and its floor | |
| `WRITE_SPARES` | 2 | Spare targets a durable write asks placement for (§11.2) | |
| `MAX_FRAME_BYTES` | 64 MiB + 64 KiB | Largest session frame: one unit and its header (§12.2) | |
| `SESSION_RECORD_BYTES` | 1 MiB | Bytes of a frame sealed under one nonce, so records are sealed on several threads | TLS records |
| `INBOUND_QUEUE_CALLS` | 64 | Inbound calls a transport queues for its handler before readers wait | |
| `ACCEPT_POLL` | 100 ms | How often an accept loop checks for shutdown | |
| `SIM_MAX_TRANSFERS_PER_UNIT` | 100 | Transfers per unit before the simulator gives up on a scenario | |
| `CERTIFICATE_LIFETIME` | 90 d | Validity of the certificates the composition root issues | |
| `CHAIN_CACHE_ENTRIES` | 1024 | Verified chains a verifier remembers | |
| `SIGNATURE_CACHE_ENTRIES` | 2^18 | Signatures found valid that a process remembers by their hash, so a record read again is not verified again | |
| `MAX_REVOCATIONS` | 65,536 | Bound of the revocation set | |
| `MAX_CHAIN_CERTIFICATES` | 9 | Certificates in a chain: one per delegation, plus the root | |
| `MAX_CERTIFICATE_BYTES`, `MAX_CHAIN_BYTES` | 330 B, 2,971 B | Longest certificate and chain encodings, which bound the chains manifests carry | |
| `MAX_PROOF_BYTES` | 64 KiB | Longest proof a session handshake carries | |
| `MAX_REPLICAS` | 8 | Most replicas a class may ask for: a segment's units fit `MEM_LIMIT` together | |
| `MAX_KEY_BYTES`, `MAX_RECORD_BYTES` | 4,160 B, 8 MiB | Longest record key, and largest merged record a keeper stores | A read of the largest record (`RPC_TIMEOUT` plus its transfer at `MIN_TRANSFER_BYTES_PER_S`) gives up in seconds; 8 MiB holds the manifest of a 2 TiB file at 3 replicas with segments of the usual size |
| `MAX_INBOUND_SESSIONS` | 64 | Inbound sessions a transport accepts at once, handshakes included | |
| `SESSIONS_PER_PEER` | 4 | Outbound sessions a transport keeps to one peer | |
| `MAX_PENDING_HANDSHAKES`, `HANDSHAKE_TIMEOUT` | 8, 2 s | Inbound handshakes under way at once, the oldest dropped for a new one, and how long one may take | |
| `SESSION_IDLE_TIMEOUT` | 5 min | Silence after which an inbound session is closed | |
| `PING_TIMEOUT` | 1 s | Deadline of a ping; an indirect probe waits half of it | |
| `CALL_ATTEMPTS` | 2 | Attempts of one call, the second on a fresh session | |
| `MAX_PARALLEL_CALLS` | 32 | Pings (`ls`, `status`), QuorumStore asks or the holders a read asks, in flight at once | |
| `HEDGE_FACTOR`, `HEDGE_FLOOR` | 3, 50 ms | A read's call is hedged once out this many medians of its served calls, never sooner than the floor (§10.1) | MapReduce |
| `MAX_HANDSHAKE_FRAME_BYTES`, `RECV_CHUNK_BYTES` | 65 KiB, 1 MiB | Largest handshake frame, also the most a refused peer's first call may carry to learn why; and the chunks a frame is read in | |
| `CERTIFICATE_SKEW` | 10 min | How far a certificate's validity starts before it is issued, for lagging clocks | |
| `MAX_SEGMENTS`, `MAX_UNITS`, `MAX_APPROVALS`, `MAX_PATH_BYTES` | 65,536, 255, 16, 4,096 B | Bounds of a manifest: segments, units per segment, approvals, path length | 65,536 segments cover a 4 TiB file |

The other constants there are fixed by formats rather than tuned: sizes of ids, keys, signatures and unit references, the session magic and version, format bytes, file modes.

## 17. Failure behaviour

| Condition | Behaviour |
|---|---|
| Malformed frame | Dropped and counted |
| Unit hash mismatch | Unit discarded; router moves to another holder |
| Probe unanswered | Indirect probes, then suspicion, then unreachable after `DEAD_TIMEOUT` |
| Placement target down during a write | Unit written to the next GCRUSH candidate, recorded as its holder |
| Critical write cannot reach `R` domains | Fails explicitly; nothing committed |
| Metadata quorum unreachable | Writes fail; reads answer from the keepers reached, marked incomplete; nothing is overwritten or purged |
| Concurrent writes to one path | Both kept as siblings |
| No direct path to a peer | Relayed session; direct upgrade keeps being tried |
| Certificate expired or revoked | Refused by `IIdentityBackend`; the peer answers the caller's first call with why (`refused: ... revoked`) |
| A keeper's `records` or `state` file is damaged | It refuses to start and names the file; moved away with its `.log`, the keeper starts empty and reads refill its records from the other keepers |
| A restore of a file whose units were freed | Refused: the holders are asked first, and the answer says how many still store a segment |
| Unit damaged on disk | Found by the holder's scrub; skipped by readers; its segment rewritten by that holder's next repair pass |

## References

- [Aspnes] J. Aspnes, Y. Azar, A. Fiat, S. Plotkin, O. Waarts. On-line routing of virtual circuits with applications to load balancing and machine scheduling. JACM 44(3), 1997.
- [BEP5] BitTorrent DHT protocol, BEP 5. [BEP52] BitTorrent protocol v2, BEP 52.
- [BT] B. Cohen. Incentives build robustness in BitTorrent. P2PEcon 2003; BEP 3.
- [Ceph] S. Weil et al. Ceph: a scalable, high-performance distributed file system. OSDI 2006.
- [Copysets] A. Cidon et al. Copysets: reducing the frequency of data loss in cloud storage. USENIX ATC 2013.
- [CRDT] M. Shapiro, N. Preguiça, C. Baquero, M. Zawirski. Conflict-free replicated data types. SSS 2011.
- [CRUSH] S. Weil, S. Brandt, E. Miller, C. Maltzahn. CRUSH: controlled, scalable, decentralized placement of replicated data. SC 2006.
- [Dynamo] G. DeCandia et al. Dynamo: Amazon's highly available key-value store. SOSP 2007.
- [ES] P. Efraimidis, P. Spirakis. Weighted random sampling with a reservoir. Information Processing Letters 97(5), 2006.
- [FastCDC] W. Xia et al. FastCDC: a fast and efficient content-defined chunking approach for data deduplication. USENIX ATC 2016.
- [Ford2005] B. Ford, P. Srisuresh, D. Kegel. Peer-to-peer communication across network address translators. USENIX ATC 2005.
- [Ford] D. Ford et al. Availability in globally distributed storage systems. OSDI 2010.
- [Garage] Deuxfleurs. Garage design documentation, garagehq.deuxfleurs.fr.
- [GFS] S. Ghemawat, H. Gobioff, S. Leung. The Google file system. SOSP 2003.
- [HDFS] K. Shvachko, H. Kuang, S. Radia, R. Chansler. The Hadoop distributed file system. MSST 2010.
- [ICE] RFC 8445, Interactive Connectivity Establishment. Happy Eyeballs: RFC 8305.
- [Kademlia] P. Maymounkov, D. Mazières. Kademlia. IPTPS 2002.
- [LBFS] A. Muthitacharoen, B. Chen, D. Mazières. A low-bandwidth network file system. SOSP 2001.
- [libp2p] libp2p specifications: circuit relay v2, DCUtR, AutoNAT.
- [LRC] C. Huang et al. Erasure coding in Windows Azure Storage. USENIX ATC 2012.
- [Macaroons] A. Birgisson et al. Macaroons: cookies with contextual caveats. NDSS 2014.
- [MapReduce] J. Dean, S. Ghemawat. MapReduce: simplified data processing on large clusters. OSDI 2004.
- [Nath] S. Nath, H. Yu, P. Gibbons, S. Seshan. Subtleties in tolerating correlated failures in wide-area storage systems. NSDI 2006.
- [Nebula] Slack. Nebula overlay network, github.com/slackhq/nebula.
- [Raft] D. Ongaro, J. Ousterhout. In search of an understandable consensus algorithm. USENIX ATC 2014.
- [SPKI] RFC 2693, SPKI certificate theory.
- [Storj] Storj Labs. Storj: a decentralized cloud storage network framework, v3, 2018.
- [Storm] A. Toshniwal et al. Storm@twitter. SIGMOD 2014.
- [SWIM] A. Das, I. Gupta, A. Motivala. SWIM: scalable weakly-consistent infection-style process group membership protocol. DSN 2002.
- [Syncthing] Syncthing documentation: Block Exchange Protocol, local and global discovery, relays.
- [Tahoe] Z. Wilcox-O'Hearn, B. Warner. Tahoe: the least-authority filesystem. StorageSS 2008.
- [TSNAT] D. Anderson. How NAT traversal works. Tailscale, 2020.
- [TURN] RFC 8656, Traversal Using Relays around NAT.
- [UCAN] UCAN specification, ucan.xyz.
- [Venti] S. Quinlan, S. Dorward. Venti: a new approach to archival storage. FAST 2002.
- [WG] J. Donenfeld. WireGuard: next generation kernel network tunnel. NDSS 2017.
- [ZT] NIST SP 800-207, Zero Trust Architecture, 2020.
