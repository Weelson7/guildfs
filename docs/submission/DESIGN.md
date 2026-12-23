# GuildFS: design of the submitted configuration

## The path of a file

**Write.** The client's daemon cuts the file into segments at content-defined boundaries (`chunking/gear`,
16 to 64 MB, about 32). For each segment it derives a key from the segment's content hash and the
layer's secret (`cipher/aead`, AEGIS-256), seals the segment in pieces of 1 MB, and codes the
sealed bytes into 4 data units and 2 parity units (`redundancy/erasure`, Reed-Solomon over
GF(2^8), systematic: the data units are the sealed segment cut in four). A unit is named by the
hash of its size and of its pieces' hashes. Placement (`placement/gcrush`, after Ceph's CRUSH)
computes six keepers in distinct failure domains from the unit's id and the guild's layout; the six
units are sent at once, each holder checking the pieces against the id. The file's manifest (its
segments, their unit ids, holders and wrapped keys) is signed by the writer and stored as a record
on a quorum of keepers (`control/quorum_store`). The next segment is prepared while one is sent.

**Read.** The daemon reads the manifest from a quorum, then for each segment fetches the four data
units at once, piece by piece, from the holders the router ranks (`routing/por`, an online rule
that prefers the holders answering faster; `fetch/dynamic` hedges a call that is late). Each piece
is checked against its hash. If a data unit cannot be read, a parity unit replaces it and the
segment is decoded. Pieces are opened on several threads and the plain bytes checked against the
content hash. A range is read from the pieces that cover it only. Two segments are fetched ahead.

**Repair.** Keepers watch each other (`liveness/swim`). A pass of the repair (`repair/standard`,
with `repair/selective` choosing the files) runs on every keeper: the first live holder of a
segment rebuilds the units a lost holder kept, after the class's delay, on keepers that hold none
of the segment's units, and announces the new holder in a signed record. Units still on live
holders are left where they are. A purge frees the units no kept version names.

## Modules

Each module is an interface, `core/<module>/api.hpp`, with the implementation submitted beside it.

| Module | Implementation | What it does |
|---|---|---|
| chunking | gear | cuts a file into segments where a rolling hash says, so an edit moves few cuts |
| codec | raw | no compression (LZ4 is the other implementation, not the default) |
| cipher | aead | convergent keys per layer, AEGIS-256 by pieces |
| redundancy | erasure (over replication for Swarm files) | k data and m parity units, any k rebuild |
| placement | gcrush | weighted, deterministic placement over region, owner, host |
| routing | por | which holder to read from, learnt from measured rates |
| fetch | dynamic | holders pull the next call when free; late calls are hedged |
| write | chain | a replicated unit travels along its holders in parts |
| control | quorum_store | signed, versioned records on 3 keepers, majorities, read repair, paged scans |
| identity | delegation_chain | certificates from founders, attenuated at each step, revocable |
| transport | tcp_direct | sessions sealed with AEGIS-256 under X25519 keys, relays for NAT |
| discovery | rendezvous | members found through signed records on the keepers |
| liveness | swim | round-robin probes, indirect when one fails |
| repair | standard, selective | the pass, its audits, the purge; which files a pass looks at |
| storage | local_disk | units as files with their piece hashes, scrubbed |
| charter, guild, manifest | (shared) | the guild's sealed rules, its layout, signed file versions |
| file, net | posix, windows | the operating system behind two small interfaces |

## Rules of the code

No exceptions: a function that can fail returns `Result<T>`, and `GFS_TRY(x)` returns x's error to
the caller. A module includes another only through its `api.hpp`; the engine and the registry are
the only places that know several. Functions are at most 40 lines and 4 parameters. Every byte
format read from the network or the disk is treated as hostile.

## What bounds performance

A segment's work is hashing (BLAKE2b, about a third of a write), coding and sealing, all on up to
8 threads, then six transfers in parallel. On a machine with few processors a client is bound by
them; a guild scales by adding clients and keepers, since no node sits in every path.
