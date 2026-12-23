# GuildFS: the improvement loop

Each iteration: run the use cases, profile them, check every answer, fix what is wrong or
unexpected, improve, measure again. One section per iteration, newest last. `docs/decisions.md`
has a row for each change kept.

## Method

- **The guild.** `python -m tools.eval.lan`: 8 machines on one LAN, each a network namespace on one
  bridge, one keeper per machine, a client backend on each of the first four. Erasure coding 4 + 2,
  AEGIS-256, the defaults of `guildfs.ini` otherwise, but a repair scan every second and an Archive
  repair delay of 2 s. Data on `/dev/shm`. Links unshaped unless a rate is given (`--rate 1gbit`),
  then limited by netem on each machine's link.
- **The machine.** WSL 2 on one PC, 20 logical cores, 15 GB. Every machine of the guild shares these
  cores, so the numbers compare iterations, not hardware. The course cluster is the next step.
- **The use cases**, all on Archive files:
  - `write`, `read`: one client writes three files of 256 MiB; a client on another machine reads them.
  - `ranges`: 64 reads of 4 MiB at random offsets of one file, as a Spark task reads its split.
  - `many_write`, `many_read`: four clients on four machines write 128 MiB each at one instant,
    then each reads the file its neighbour wrote.
  - `small_write`, `small_list`, `small_read`: `guildfs sync` of 1,000 files of 8 KiB; a listing
    of them from another machine; 50 of them read back.
  - `degraded`: a keeper is killed, then the three large files are read at once.
  - `repair`: the time from the kill until every file is listed as protected again.
- **Correctness**, checked at every run: each file read back has the SHA-256 of what was written
  (after the writes, with a keeper down, and after the repair); each range equals the same bytes
  of the source; the listing has every file with its size; every file is `protected` after the
  writes; the stored bytes are 1.5 times the plain bytes. A run that fails a check stops.
- **Cost**, per use case: processor seconds of the client backends and of the peers per GiB of plain
  bytes (`/proc/<pid>/stat`), and bytes sent on the LAN per plain byte (interface counters).
- **Profile**: `--perf <case>` records the first two clients and one peer with `perf`.
- Three runs of each large transfer; medians. Nothing else runs on the machine meanwhile.

## Results so far

Unshaped links, medians. MB/s unless said.

| Use case | Baseline | Iteration 1 | Iteration 2 | Iteration 3 | Iteration 4 | Iteration 5 | Iteration 6 | Iteration 7 | Final check |
|---|---|---|---|---|---|---|---|---|---|
| write, 1 client | 207 | 215 | 214 | 301 | 376 | 378 | 364 | 458 | 487 |
| read, 1 client | 152 | 174 | 360 | 415 | 520 | 554 | 814 | 814 | 850 |
| range of 4 MiB, median (p95), ms | 185 (347) | 200 (330) | 22 (26) | 21 (24) | 21 (25) | 20 (24) | 19 (21) | 19 (21) | 18 (20) |
| write, 4 clients | 384 | 516 | 507 | 609 | 785 | 772 | 776 | 840 | 766 |
| read, 4 clients | 499 | 546 | 958 | 973 | 1,158 | 1,093 | 1,168 | 1,168 | 1,243 |
| sync of 1,000 small files, files/s | 165 | 165 | 167 | 168 | 168 | 866 | 883 | 883 | 922 |
| listing of 1,000 files, ms | 244 | 262 | 240 | 289 | 235 | 104 | 112 | 112 | 248 |
| small file read, median, ms | 2.0 | 1.8 | 1.2 | 2.3 | 1.5 | 1.1 | 1.4 | 1.4 | 1.3 |
| read with a keeper down | 154 | 165 | 308 | 361 | 420 | 483 | 669 | 669 | 727 |
| repair, s from the loss to protected | 11.1 | 14.3 | 15.2 | 6.4 | 8.9 | 5.8 | 6.8 | 6.8 | 11.1 |
| client processor, s per GiB written | 26.1 | 6.7 | 6.8 | 7.9 | 6.6 | 7.0 | 6.8 | 6.5 | 6.3 |
| client processor, s per GiB read | 15.5 | 6.3 | 4.9 | 4.8 | 4.4 | 4.8 | 5.9 | 5.9 | 6.5 |
| bytes sent per byte of a range read | 8.2 | 8.4 | 1.3 | 1.3 | 1.3 | 1.3 | 1.4 | 1.4 | 1.3 |
| idle keeper, % of a core (1,000 files) | | | | | 28 | 2.1 | 2.1 | 2.1 | 2.2 |
| idle guild, MB/s sent (1,000 files) | | | | | 49 | 7.8 | 7.8 | 7.8 | 7.7 |

The repair row depends on how much the lost keeper held (180 to 390 MB between runs) and on when
the survivors see the loss. From iteration 5 the four-client rows are medians of three rounds.
The idle rows are with a repair pass every second, 60 times the default rate. Iteration 7's
column repeats iteration 6 but for the writes, the only cases run again. The last column is one
run of everything on the code after the full check; its listing and repair fell on a keeper's
full pass, which lists every file (104 to 250 ms and 6 to 11 s between runs).

## Baseline (commit f54b619)

Every check passed. What the numbers and the profile showed:

1. A read (152 MB/s) is slower than a write (207 MB/s), and four readers together reach only 3.3
   times one.
2. A range of 4 MiB takes 185 ms and sends 8 bytes per byte read: the whole segment travels.
3. The client's backend spends 26 s of processor per GiB written, about five cores for 207 MB/s.
   `perf`: 61% of a writer's samples and 51% of a reader's are in `libgomp`, in the loop where an
   OpenMP thread spins while it waits for work; BLAKE2b is 11 to 18%, the erasure code 3%.
4. A repair sends 4.7 bytes per byte lost, as a Reed-Solomon code with 4 data units predicts
   (4 units read for one rebuilt), and takes 11 to 15 s for 180 to 270 MB.
5. 1,000 small files cost the peers 13 ms of processor each.

## Iteration 1: the idle threads (OpenMP)

**Cause.** `for_each_core` ran the loops that only compute (piece hashes, sealing) as an OpenMP
`parallel for`. libgomp keeps a team of threads per calling thread, and a thread without work
spins for a while before it sleeps (the default wait policy). A backend has many calling threads and
short loops, so most of its processor time was that spin.

**Variants**, interleaved runs, one writer, four writers, one reader, four readers (MB/s), and the
client's processor seconds per GiB written:

| Variant | write 1 | write 4 | read 1 | read 4 | s per GiB written |
|---|---|---|---|---|---|
| OpenMP as it was | 194 | 402 | 172 | 496 | 26.1 |
| OpenMP, `OMP_WAIT_POLICY=passive` | 221 | 501 | 177 | 538 | 8.6 |
| plain threads that last one call | 225 | 508 | 177 | 579 | 6.4 |

**Kept**: plain threads (`for_each_parallel`, which the engine already had). No slower than the
passive policy anywhere, less processor, nothing to set in the environment (libgomp reads the
policy before `main`, so the program cannot set it for itself), and one dependency fewer. The
OpenMP rows stay here for the report: with `schedule(dynamic)` the loop was right, its runtime's
waiting was the cost.

**Theory.** Amdahl counts the serial fraction of the work; here the parallel part cost more
processor than the work itself, which a speedup curve does not show and a processor count per
byte does. On a shared node the spin also takes cores from the other peers: four writers gained
26%, one writer 14%.

**Checks**: the C++ tests (525), every check of the harness.

## Iteration 2: reads under the erasure code

**Causes**, from reading the read path once the profile was clean:

1. `stored_segment` fetched the units it needed one after the other. With whole copies one unit
   is the segment, so it never showed; with 4 + 2 a read was four transfers in a row.
2. Only a replicated segment could be read by range. A coded one was fetched whole, decoded,
   opened and hashed for any range: 32 MiB moved for 4 MiB asked.
3. Decoding copied each unit once per coefficient of the decoding matrix (16 copies of 8 MiB a
   segment), and added the data units through the multiplication table although their
   coefficient is 1.

**Changes.**

1. The units still needed are fetched at once; for each that fails, one more.
2. The code is systematic: its data units are the stored segment cut in four. The scheme says so
   (`slice_bytes`), and a range fetches only the pieces that cover it from the data units that
   hold them, each piece checked against its unit's hashes and opened by the cipher as before.
   If a data unit cannot be read, the range falls back to the whole segment, decoded from the
   other units.
3. Decoding takes views of the units, and a coefficient of 1 is a plain exclusive or.

**Result**: one reader 174 to 360 MB/s; four readers 546 to 958 MB/s; a range of 4 MiB 200 ms to
22 ms (p95 330 to 26), 1.3 bytes sent per byte read; a read with a keeper down 165 to 308 MB/s.
Writes unchanged.

**Theory.** Foster's mapping step: the four transfers were independent and ran serially. For
ranges, the gain is the ratio of the segment to the range (8 for 4 MiB), which is what Spark sees
when a task reads its split.

**Checks**: new tests (a range inside one unit, across units, with three units lost, with its own
unit lost; the slices of every scheme), the C++ tests, clang-tidy, every check of the harness.

## Iteration 3: one thread where the erasure code needed several

**Method.** `perf` here samples user code only and gives no call chains, so the phases of a write
and of a read were timed with wall-clock timers in a scratch copy of the code (not committed).
Per segment of 32 MiB, before:

| Write | ms | Read | ms |
|---|---|---|---|
| bytes from the client (`fill`) | 34 | fetch the 4 units | 26 |
| cut | 8 | decode | 17 |
| content hash | 15 | open the pieces, content hash | 40 |
| seal | 15 | bytes to the client | 11 |
| encode and unit ids | 54 | | |
| send the 6 units | 107 | | |

A write prepares segment n + 1 while it sends segment n, so its time per segment is the larger of
the two columns' sums: 126 ms prepared, 107 ms sent.

**Causes.**

1. `store_units` sent a segment's units one after the other. Whole copies leave in one chained
   call, so it never showed with replication; the six units of the code were six transfers in a row.
2. The parity units were computed by one thread, byte by byte through a table.
3. `open_pieces` opened the pieces one after the other on one thread, where `seal_pieces` used
   eight.

**Changes.**

1. Every unit without a holder goes to its own target at once; a unit whose target refuses it
   then takes the next free peer, in turn, as before.
2. Encoding and decoding go through one loop, `combine`, that works 64 KiB at a time on
   `PIECE_THREADS` threads, so the bytes a thread combines stay in its cache.
3. Pieces are opened on `piece_threads` threads, each into its own place.

**Result**: one writer 214 to 301 MB/s; four writers 507 to 609; one reader 360 to 415; a read
with a keeper down 308 to 361. Per segment after: send 31 ms, encode and ids 28, decode 10, open
and hash 29.

**Left, for the next iteration.** A write now waits for the client's bytes: 44 ms of the 109 ms a
segment takes to prepare are `fill`, where each byte is copied four times between the socket and
the window. A read spends 10 ms a segment sending to the client while nothing is fetched.

**Theory.** Amdahl again, with the serial fraction found by timing, not guessed: the send was
107 of 233 ms of work per segment and fully serial; in parallel it is bounded by the slowest of
six transfers. The speedup of the whole write (1.4) is far below the speedup of that phase (3.4),
since the prepare column was already the longer one.

**Checks**: the C++ tests (525), clang-tidy, every check of the harness.

## Iteration 4: bytes copied on their way in and out

**Cause.** After iteration 3 a write waited for the client's bytes: `fill` took 44 ms of the
109 ms a segment needs to be prepared. Between the local socket and the window a segment is cut
from, each byte was written five times: zeroed in a frame buffer, received there, copied to a
pending buffer, copied to the buffer the source returned, copied into the window. The raw codec,
which changes nothing, copied the segment once more on a write and once more on a read. The
`guildfs` command copied each megabyte behind its header before sending it, and twice when
receiving it.

**Changes.**

1. A put's source fills the bytes it is handed (`FileSource` takes the span to fill): the window
   grows and the backend receives each frame straight into it; only a frame that crosses the end
   of the window passes through a buffer.
2. With the raw codec the engine seals from the data as it is and takes the opened bytes as the
   plain ones.
3. The command sends a frame's bytes after its header without joining them, and receives in place.

**Result**: one writer 301 to 376 MB/s; four writers 609 to 785; one reader 415 to 520; four
readers 973 to 1,158; a read with a keeper down 361 to 420.

**Theory.** The copies were memory traffic, not computation: about 190 MiB written to memory per
32 MiB segment on the way in. Memory bandwidth is shared by every core, which is why four clients
gained as much as one (29% and 25%), where a serial stage removed would have helped one client
most.

**Checks**: the C++ tests (525, two test codecs renamed since the engine no longer calls a raw
codec), clang-tidy, ruff, mypy, the command's tests, three scenario modules, every check of the
harness.

## Iteration 5: a real LAN, an idle guild, small files

**1 Gbit/s links** (`--rate 1gbit`, iteration 4's code), against what the links allow:

| Use case | MB/s | Bound | Why |
|---|---|---|---|
| write, 1 client | 83 | 93 | the writer sends 1.34 bytes per byte on one link of 125 MB/s |
| read, 1 client | 259 | 500 | four holders send a quarter each |
| write, 4 clients | 178 to 264 | 372 | four writers' links |
| read, 4 clients | 483 | | holders' links shared |
| range of 4 MiB | 78 ms | 34 ms | one holder's link |

A write is within 11% of its link. A read was at half: a segment was fetched only once the one
before it was decoded, opened, hashed and sent to the client, so the links stood idle meanwhile.

**An idle guild.** A new use case, `idle`: with 1,000 small files and the large ones stored and
nothing asked, each keeper used 28% of a core and the guild sent 49 MB/s. Every repair pass of
every keeper listed every file from every keeper and checked every signature again: 468,000
record signatures and 90,000 manifest signatures in one run of the small-file cases (counted in
a scratch copy). At the default of a pass a minute that is 0.5% of a core and 0.8 MB/s per
thousand files, growing with the files: the guild's fixed cost.

**Small files.** 167 files a second, whatever iteration. Timers on a put: 46.6 ms, of which
1.1 ms sends the units, 2 ms commits, 0.7 ms reads the head, and 42 ms wait for the client's
bytes. The command's socket had no `TCP_NODELAY`: its request and its first data frame are two
small sends, and the second waited for the first to be acknowledged, which the backend delays by
40 ms (Nagle's algorithm against delayed acknowledgements).

**Changes.**

1. A read fetches the next segment while the current one is written out, one segment ahead.
2. A signature found valid is remembered (the hash of what was signed, the signer and the
   signature, 2^18 entries), so a record read again costs a hash, not a verification.
3. The selective scan says when a pass must list the files again: on its full pass, when a
   keeper changed state (suspected, back, out of the layout), after a scrub found damage. The
   passes between work from the listing kept. A file written since is healthy until a keeper
   changes, and then it is listed.
4. The command's and the Spark connector's sockets set `TCP_NODELAY`, as the backend's did.

**Result.** Idle: 28% to 2.1% of a core per keeper, 49 to 7.8 MB/s (what is left is the audits,
one file in 16 a pass). Sync of 1,000 small files: 167 to 866 files/s. A listing: 235 to 104 ms.
One reader: 520 to 554 MB/s unshaped, 259 to 275 at 1 Gbit/s. Repair: 5.8 s for 387 MB lost, with
the keepers no longer busy listing.

**Left.** At 1 Gbit/s a read is still at 55% of its bound: one segment ahead overlaps the fetch
with the send to the client, not with the decoding. A range takes twice its bound.

**Theory.** The idle cost is the price of having no master (L3): a master knows what changed, a
keeper had to ask everyone. Selective scheduling (L8, GridGraph) was applied to the files a pass
looks at, not to the listing itself; now it is. The small-file stall is a latency bug no
throughput number shows: 8 workers hid it as 167 files/s.

**Checks**: the C++ tests (525), clang-tidy, ruff, mypy, the command's, sync's and the TUI's
tests, four scenario modules, every check of the harness.

## Iteration 6: reading ahead, and a harder check of the repair

**Read-ahead.** One segment ahead (iteration 5) overlapped a fetch with the send to the client
only. Variants, one reader and a read with a keeper down, MB/s, unshaped and at 1 Gbit/s; the
depth is how many segments are being read beyond the one awaited:

| Depth | read | read, 1 Gbit/s | degraded | degraded, 1 Gbit/s |
|---|---|---|---|---|
| 0 | 502 | 259 | 406 | 204 |
| 1 | 706 | 341 | 649 | 305 |
| 2 | 832 | 407 | 731 | 342 |
| 3 | 893 | 411 | 827 | 322 |

**Kept**: depth 2 (`READ_AHEAD`). At 1 Gbit/s it reaches 81% of what four holders' links allow
(500 MB/s) and a third segment ahead adds nothing there; unshaped, depth 3 still gains 7% for one
more segment held in memory. A read holds three segments at most.

**Ranges.** A range that lies across two data units fetched them one after the other; they are
fetched together. At 1 Gbit/s a 4 MiB range goes from 77 to 65 ms. What is left over the 34 ms
its bytes need on one link is the piece size: a range is fetched by whole pieces of 1 MiB, 5 to 6
of them for 4 MiB, and each unit's pieces start at the unit, not at the segment.

**Check added** (`second`): once the first lost keeper's units are stored again, two more
keepers are killed at once, three of eight in all, and every large file is read back and
compared. It passes: the repair gives back the redundancy, not only the `protected` label, and
records read from one of their three keepers still serve a read.

**Theory.** A pipeline's rate is set by its slowest stage only once the stages overlap (L2,
non-blocking communication; L8, Gemini). Depth 0 is the sum of fetch and processing, depth 2 is
close to the larger of the two.

**Checks**: the C++ tests (525), clang-tidy, every check of the harness, the new one included.

## Iteration 7: the write path again, and two variants that lost

**Timers**, per 32 MiB segment after iteration 6: the bytes from the client 14 ms, cut 7, content
hash 5, seal 12, encode 24, unit ids 8, send 29. A segment is prepared in 71 ms while the one
before is sent in 29, so preparing bounds a writer.

**Change kept.** The encoder zeroed its six units and copied the four data units on one thread
before the parity was computed on eight. Each unit is now filled on a thread of its own. One
writer 364 to 458 MB/s, four writers 776 to 840.

**Variants that lost**, on top of that change (one writer, four writers, MB/s; client processor
seconds per GiB written):

| Write loop | write 1 | write 4 | s per GiB |
|---|---|---|---|
| as it is: read, cut and prepare n + 1 while n is sent | 458 | 840 | 6.5 |
| read and cut n + 1 on the sending thread while n is prepared | 395 to 449 | 722 to 808 | 8.1 |
| three threads: send n, prepare n + 1, read and cut n + 2 | 499 | 803 | 8.1 |

The second only moved the wait: reading and sending then shared a thread. The third gains 9% for
one writer and costs 25% more processor, 4% for four writers and one more segment in memory. Not
kept: on a link of 1 Gbit/s a write is bound by the link, and on a shared node the processor is
what four writers lack.

**Theory.** Gustafson's view of the same machine: with one writer the spare cores make a longer
pipeline pay, with four there are no spare cores and it costs. The numbers to keep are the four
clients', which is how a cluster is used.

**Checks**: the C++ tests (525), clang-tidy on the encoder, the harness's write cases.

## The batch's full check, and what it found

After iteration 7 the whole check was run on the batch: every preset from scratch, the sanitizers,
coverage, clang-tidy on every source, the Python tests, the seven scenario modules, the mount
test, a sample of the matrix, and the Windows build.

**Found.**

1. **A data race, by the thread sanitizer.** Iteration 2 fetches a segment's units on several
   threads, and each asks the router (POR) which holder to prefer. A client's router was behind a
   lock; a peer's, used by its repair, was not, since a repair read one unit at a time. The
   registry now wraps the router it builds for every role. The same run showed that a read looked
   ahead even over a transport that takes one call at a time (the in-process one of the tests);
   it now reads ahead only where calls may run at once.
2. **Coverage** at 99.99% of lines and 97.97% of branches: one reclaimed rewrite had turned an
   untested failure into a line of its own, another had left a function no test ran. Both shapes
   were put back, and the coded read test now covers a record that claims more bytes than its
   units hold, units of equal content, and the threaded fetch.
3. **Lines.** The seven iterations had taken `core/` 160 lines over the ceiling of 11,000. 181
   were reclaimed with nothing dropped (decisions.md); it is at 10,981.

**Result of the check on the final code**: gcc, clang, address and thread sanitizers 525 of 525
with no report; the fuzz targets build; coverage 100% of lines and 98.02% of branches; clang-tidy
clean but for `deploy/native/guildfs_mount.cpp`, whose findings predate the loop; every Python
test; the seven scenario modules; the mount test; the matrix sample 4 of 4; Windows 518 of 518
on the last commit. The Spark connector builds, and WordCount and PageRank on small inputs give
the same output through the connector and through the mount as on local files, within 3% of the
local times (`python -m tools.eval.spark`, small sizes). The whole matrix and the NAT scenario
were not run.

**The harness** was reworked for the cluster run: whatever is done on a machine (making a source,
a transfer, reading the processor time, the bytes sent and stored, killing a peer) is done by a
worker started on that machine, reached through a network namespace here and through
`--reach` (Slurm's `srun` by default) with `--hosts`. Sources are made from a seed on the machine
that needs them, so no machine has to see another's files. The cluster side ran the next day
without a change to the harness but the file sizes, which became settings.

## The same cases at 1 Gbit/s, iteration 4's code against the final code

Every machine's link limited to 1 Gbit/s (125 MB/s) by netem; medians.

| Use case | Iteration 4 | Final | What the links allow |
|---|---|---|---|
| write, 1 client, MB/s | 83 | 83 | 93: the writer sends 1.33 bytes per byte on one link |
| read, 1 client, MB/s | 259 | 370 | 500: four holders send a quarter each |
| write, 4 clients, MB/s | 178 to 264 | 241 | 372 |
| read, 4 clients, MB/s | 483 | 587 | |
| range of 4 MiB, ms | 78 | 68 | 34 for the bytes asked, 42 to 50 for the pieces fetched |
| read with a keeper down, MB/s | 192 | 272 | |
| sync of 1,000 small files, files/s | 168 | 802 | |
| repair, s (bytes lost) | 15.2 (243 MB) | 14.9 (495 MB) | |

The baseline's code was not measured at 1 Gbit/s; iteration 4 is the first run there. Writes were
bound by the writer's link from the start and stay at 89% of it. Reads gained from reading ahead.
A repair moves twice the bytes in the same time.

## The course cluster, 2026-12-13

The same harness with `--hosts`, through Slurm (`deploy/slurm/lan.sbatch`, jobs 12683 and 12685).

**Setup.** The six compute machines (containers on one server, two EPYC 7H12), 12 peers, two a
machine, all keepers, erasure 4 + 2, clients on the first four machines, data on each machine's
`/tmp` (memory). The course allows a user 16 processors and 16 GB in all, one job at a time, so
the job asks for 2 processors and 2.6 GB a machine, and the large files are half their usual
size (128 MiB, and 64 MiB each for the four clients). Slurm there limits memory but not
processors (`ConstrainCores=no`), so every step is pinned to its two (`deploy/slurm/confine.sh`):
the numbers are for 12 processors in all, 2 a machine for two peers and a client.

**Results**, one run, medians of its three rounds, every check passed (each file read back by
hash, ranges, listings, 1.5 bytes stored per byte, and the two keepers killed after the repair):

| Use case | Cluster, 6 machines of 2 processors | Here, 8 namespaces on 20 cores |
|---|---|---|
| write, 1 client, MB/s | 204 | 487 |
| read, 1 client, MB/s | 282 | 850 |
| write, 4 clients, MB/s | 627 | 766 |
| read, 4 clients, MB/s | 969 | 1,243 |
| range of 4 MiB, median (p95), ms | 24 (27) | 18 (20) |
| read with a keeper down, MB/s | 273 | 727 |
| sync of 1,000 small files, files/s | 438 | 922 |
| listing of 1,000 files, ms | 200 | 248 |
| small file read, median, ms | 1.2 | 1.3 |
| idle keeper, % of a processor | 2.0 | 2.2 |
| repair, s (bytes lost) | 11.6 (149 MB) | 11.1 (494 MB) |
| client processor, s per GiB written | 8.1 | 6.3 |
| client processor, s per GiB read | 6.2 | 6.5 |
| bytes stored per byte | 1.50 | 1.50 |

**Reading them.**

- One client is bound by its machine's two processors: a write costs 8.1 processor seconds per
  GiB, so two processors give about 250 MB/s at best, and it reaches 204. A read costs 6.2, so
  about 330 at best, and it reaches 282. Here the same client has spare cores.
- Four clients on four machines reach 3.1 times one writer and 3.4 times one reader: the work
  spreads over the machines, which is what the guild is for. Together they are within 20% of
  this PC's four clients, with 12 processors against 20.
- The costs per byte agree with the local ones (processor seconds per GiB, 1.5 bytes stored,
  0.8 to 1.3 bytes sent per byte), so the local loop measured the same system.
- The first job, before the steps were pinned, used the 32 processors each step sees: 400 MB/s
  written and 747 read by one client. Kept as a note, not a result: it used more than the job
  was allotted.

**Limits of this run.** One run, half-size files, a software bridge between containers on one
server (no real link to be bound by), 2 processors a machine. The network-bound behaviour is the
1 Gbit/s table above, from namespaces.

## The stable series on the cluster, 2026-12-13

For the report: the same job (`deploy/slurm/lan.sbatch`, six machines, 12 peers, 2 pinned
processors a machine, files of 128 and 64 MiB) run 5 times with the build the loop started from
(`f54b619`, with its own command) and 10 times with the final build, turn about, one job at a
time. Three cases were added first: the operations that move no byte (rename, delete, restore, a
snapshot), and one large file in each of the Swarm and Critical classes. Every one of the 15 runs
passed its 11 cases and every check. Median of the runs, with their range (`eval/cluster/base-*`
and `final-*`):

| Use case | Before the loop (5 runs) | Final (10 runs) |
|---|---|---|
| write, 1 client, MB/s | 129 (127 to 130) | 202 (200 to 204) |
| read, 1 client, MB/s | 180 (177 to 182) | 280 (278 to 285) |
| write, 4 clients, MB/s | 400 (394 to 412) | 626 (621 to 641) |
| read, 4 clients, MB/s | 572 (547 to 580) | 955 (931 to 971) |
| range of 4 MiB, ms | 175.5 (170.4 to 176.5) | 23.4 (23.0 to 23.9) |
| read with a keeper just killed, MB/s | 138 (115 to 159) | 273 (264 to 281) |
| repair, s from the loss to protected | 17.6 (17.3 to 19.3) | 12.9 (12.6 to 16.2) |
| sync of 1,000 small files, files/s | 164 (163 to 167) | 441 (438 to 447) |
| listing of 1,000 files, ms | 553 (466 to 618) | 201 (199 to 204) |
| small file read, ms | 1.9 (1.8 to 2.1) | 1.2 (1.2 to 1.2) |
| rename, ms | 4.4 (4.2 to 10.6) | 3.6 (3.5 to 3.7) |
| delete, ms | 1.9 (1.9 to 5.3) | 1.6 (1.1 to 2.1) |
| restore, ms | 14.5 (9.2 to 22.9) | 5.4 (4.8 to 8.0) |
| snapshot of 1,000 files, ms | 611 (481 to 650) | 202 (200 to 207) |
| Swarm file, write, MB/s | 148 (126 to 165) | 256 (217 to 275) |
| Swarm file, read, MB/s | 185 (159 to 232) | 340 (329 to 344) |
| Critical file, write, MB/s | 92 (88 to 100) | 198 (187 to 207) |
| Critical file, read, MB/s | 136 (117 to 165) | 279 (271 to 287) |
| idle keeper, % of a processor | 35.9 (34.9 to 37.0) | 2.6 (2.5 to 2.7) |
| idle guild, kB/s sent | 61,606 (58,588 to 62,779) | 8,082 (8,028 to 8,712) |
| client processor, s per GiB written | 9.1 (9.0 to 9.1) | 8.1 (8.1 to 8.2) |
| client processor, s per GiB read | 6.4 (6.4 to 6.5) | 6.2 (6.1 to 6.2) |
| bytes sent per byte of a range | 6.9 (6.9 to 6.9) | 1.0 (1.0 to 1.0) |

What the cluster says that this PC did not: with 2 pinned processors a machine, the OpenMP runtime
of the first build throttles its own spinning, so the processor time per byte hardly moves (9.1
to 8.1 s per GiB written) and the gain there is the waiting removed: units sent and fetched at
once, segments read ahead, pieces opened on several threads. An idle keeper of the first build
used 36% of a processor there.

**Each step on the cluster.** The build after each of the first six iterations (its commit, with
its own command) ran 3 times in the same job, an hour after the series; MB/s unless said
(`eval/cluster/it<n>-*`):

| Build | write 1 | read 1 | write 4 | read 4 | range, ms | sync, files/s | idle keeper, % |
|---|---|---|---|---|---|---|---|
| Start (f54b619) | 129 | 180 | 400 | 572 | 175 | 164 | 35.9 |
| After iteration 1 | 132 | 183 | 410 | 575 | 172 | 163 | 35.6 |
| After iteration 2 | 132 | 253 | 404 | 886 | 25 | 164 | 34.6 |
| After iteration 3 | 167 | 253 | 537 | 869 | 27 | 165 | 35.3 |
| After iteration 4 | 186 | 276 | 596 | 948 | 26 | 162 | 35.8 |
| After iteration 5 | 181 | 281 | 584 | 968 | 26 | 444 | 2.6 |
| After iteration 6 | 189 | 297 | 595 | 997 | 23 | 445 | 2.7 |
| Final | 202 | 280 | 626 | 955 | 23 | 441 | 2.6 |

Iteration 2 is the read path (one reader 183 to 253, four 575 to 886, a range 175 to 23 ms),
iteration 3 the parallel send and coding (one writer 132 to 167, four 404 to 537), iteration 4 the
copies, iteration 5 the small files and the idle cost, iteration 6 the read-ahead. Iteration 1
moves little there, as said above. The final build's reads are 4 to 6% under iteration 6's: the
two were measured an hour apart on a shared server, and the final build also holds the lock on
every role's router that the full check asked for; not told apart.

An HDFS job (`deploy/slurm/hdfs.sbatch`, a name node and six data nodes started for the job, 3
replicas and RS-3-2) ran once and passed; the user then asked for GuildFS's own use cases and no
baseline, so its file (`eval/cluster/hdfs-12695.json`) is kept and not used.

## What the loop leaves open

- **The cluster.** Done once (above). Left: several runs for a spread, Spark through the
  connector against HDFS, and a repair with the bytes lost varied.
- **The listing.** A keeper's full pass still lists every file from every keeper, and a listing
  costs a client a signature check per file the first time. Both grow with the files.
- **Ranges.** A range is fetched by whole pieces of 1 MiB, and a coded unit's pieces start at
  the unit: 5 to 6 MiB move for a range of 4.
- **Repair.** Its time is the delay, the time to see the loss and the rebuild, measured together
  here; the cluster run should vary the bytes lost to tell them apart.
- **Four writers on one machine** are bound by the processor here, which the cluster run will
  show or not.
