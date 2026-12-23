# Results against the course's models

Notes for the report, one entry per model: what the model says, where it applies in GuildFS, what was measured, and the gap. The numbers are those of `eval/results.md` and `docs/decisions.md` unless a date is given. Each entry says whether it is measured, a model with nothing measured, or not done.

## Speedup and its limits (L1; hw1, hw2)

- **Amdahl and Gustafson.** Measured, one machine. Eight clients write and read 3.7 to 3.9 times what one does, and sixteen add nothing. The serial fraction Amdahl's formula gives is not constant: 0.12 to 0.18 from 2 to 8 clients for writes, 0.20 to 0.24 at 16; the Gustafson fraction is not constant along a row either. A fraction that grows with the number of clients is contention, which neither law has a term for. This is one process on one machine (six peers and the clients as threads, loopback, tmpfs): it says how the engine behaves when clients are added there, not how a data center scales. The cluster run is not done.
- **Why not the ideal speedup.** The four causes of hw1, each where it shows:
  - load imbalance: pieces assigned to holders up front made the slowest holder set the time of a read; holders now pull the next call when free and a late call is hedged (a read with two of three holders silent: 29 s to 85 ms);
  - memory bandwidth: a candidate for the stop at 8 clients, not measured;
  - fixed cost per operation: the command and its connection cost 0.1 to 0.3 s, so a 48 MiB file mostly measures that (a 256 MiB file: 197 MB/s written, 343 read);
  - communication that does not overlap computation: a put prepares segment n+1 while it stores segment n; the gain is small for one client, since preparing is short next to three chain hops.
- **OpenMP schedules.** Measured: static, dynamic and guided give the same on the four loops that only compute, since the pieces are equal in size (decisions.md).

## Efficiency before scalability (L8, McSherry's COST)

Measured in part. One `cp` in tmpfs (2.7 GB/s) is never reached by writes or reads up to 16 clients; one thread of BLAKE2b (`b2sum`, 1.0 GB/s) is reached by reads at 4 to 8 clients and never by writes. These bound the engine from above with tasks cheaper than its own. A reference that does the whole task on one thread (read, hash, seal, three copies) is not measured, so this is not yet a COST.

## Failures (L3; hw3)

- **Repair window against MTBF.** A model, nothing measured: with the delays of Architecture §14 the window is 444 h against a guild MTBF of 1,000 h, and the loss per failure is 0.044 with 2 copies, 1.9e-3 with 3 and 0.017 with erasure 4+2 (`tools/eval/durability.py`).
- **What the model assumes.** Independent failures. A guild's peers fail in bursts: an owner who leaves takes all their machines. That is why the owner is a failure domain of placement (matrix F4: every peer of one owner stopped, every Archive file read), and why the number above is an extrapolation, as the bathtub curve warns for disks.
- **Declustered recovery (hw3 Q1).** Measured, and the model does not hold. Placement spreads replicas, so a lost keeper's units should be rebuilt from every survivor at once: 11.8, 5.5 and 2.8 s predicted for 4, 6 and 8 keepers on 20mbit uplinks. Measured: 37.5, 21.8 and 20.7 s, about what one uplink alone would take. Measured since, with the bytes each survivor sends: no unit crosses an uplink twice, so the repair is declustered in bytes, but not in time. With 7 to 23 lost units the busiest survivor carries 39 to 43% of them where the model gives each survivor 1 / (keepers - 1) (primaries fall at random, and few draws are uneven: balls into bins), and each survivor starts only when it has seen the loss, 4.5 to 11 s after it. The start plus the busiest survivor's bytes over its one uplink account for part of the time; 5 to 15 s remain unexplained (eval/results.md). The even split of hw3 holds when the lost units far outnumber the survivors, as in a data center's millions of chunks, not in a guild's tens.
- **The trade-off of a single master.** GFS keeps metadata on one master: simple, a capacity ceiling. GuildFS has none: a path's record is read from a quorum of keepers. Measured on 2026-11-25 through the command, five keepers on loopback, the machine busy: a listing costs about 0.25 s whatever it lists (the command's start) plus about 2 ms a path (784 ms for 300 paths).
- **Consistency.** Two writers of one path at once both keep their version, as siblings a reader sees (Dynamo), where GFS lets replicas diverge or append twice. Matrix V2 checks it. One point in the same design space, chosen because nobody in a guild is there to resolve a lost write.

## Scheduling and data flow (L2, L4, L6, L8, L9)

- **Foster's method**, on the data path. Partition: a file into segments cut by content (16 to 64 MiB), a segment into pieces of 1 MiB. Communication: one chained put per segment, acknowledged back along the chain; for a read, calls that the holders pull as they finish the last. Agglomeration: `PIECES_PER_CALL` pieces to a call, a whole unit to a chain hop. Mapping: GCRUSH chooses the holders, POR the source of each piece.
- **Backup tasks (MapReduce).** The hedged fetch above.
- **Selective scheduling (GridGraph, Ligra).** The repair scan reads only the files a change touched: 1 file instead of 1,000 when 1 of 1,000 lost a holder, and everything every 60 passes and after a scrub that found damage.
- **Operator fusion (Chukonu).** A piece is hashed right after it is sealed, in one pass over memory; a keyed hash streams its message. Reads went from 298 to 513 MB/s for one client over that loop.
- **Completion tracking (Storm's acker).** Each holder's acknowledgement travels back along the chain: one round trip a segment, where the writer asked every later holder before.
- **Bounded queues and backpressure.** Every path from a producer to a slower consumer is pulled: the engine asks the backend for a put's next bytes, the backend reads the command's next frame only then, a write holds one window and two prepared segments, the transport's inbound calls go through one bounded queue. Measured on 2026-11-25: a backend writing a 1.28 GB file peaks at 410 MiB and one reading it at 204 MiB.
- **Delivery semantics.** A unit is named by its content, so storing it twice is storing it once: a call retried on a new session after a failure is at least once on the wire and exactly once in effect. Matrix D4 checks that the same content under two paths costs its space once.

## Design (hw6, "Worse is Better")

Each layer weighs simplicity against completeness differently. The right thing where a mistake loses data or trust: every manifest and record signed, records on a quorum, a write acknowledged only when durable, a revocation that loses no file. The simpler thing where it only costs speed or comfort: no consensus protocol (the charter is a document a quorum of founders signs), read repair without anti-entropy, a purge by mark and sweep, a new charter taken at restart only.

## Not done: they wait for Spark

Data locality (the connector reporting holders as block locations), the `1 - 1/N` of segments a job reads remotely under hash placement against what it reads with locality, greedy placement by where the readers are (`guildfs cache` is the hand-made form), lineage instead of replication for what Spark can recompute, and the course's workloads (WordCount, PageRank, an iterative job) against HDFS.
