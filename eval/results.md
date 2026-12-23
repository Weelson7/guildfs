# P6 results

Date: night of 2026-11-24 to 25. Commits: 3f6bedc for the data-center tables (benches, throughput, repair delay, scaling, tuning, COST), 2195d6b for the WAN ones (relay, uplinks, concurrent clients, declustered repair), which holds the transport fix the first WAN run asked for.
Machine: Intel i7-13650HX (20 threads), 15 GiB, WSL2 Ubuntu 22.04, gcc preset (g++ 12). Nothing else ran on the machine for the data-center tables; two builds at `-j6` ran during part of the WAN ones, which the emulated links bound.

Each cell: median (min to max) of 5 runs (results.json counts). Command: `python -m tools.eval.run_all` (about 100 minutes), or `--only <experiment>` for one. Variants are interleaved within each run. "Before" lines give the results of 2026-10-29 (commit 038060b) where they compare.

The NAT scenario table just below is from the afternoon of 2026-11-24 (3 rounds, before the night's changes); the scenario's later numbers are in the relay and concurrent clients tables.

## NAT scenario, `python -m tools.matrix.network` (3 MB file, 3 rounds)

| mode | passed | put_s | get_s |
|---|---|---|---|
| relayed | 3 of 3 | 0.56 (0.47 to 1.78) | 0.30 (0.28 to 0.34) |
| join | 0 of 3 | | |
| slow (relayed, 20mbit) | 3 of 3 | 4.26 (4.23 to 4.31) | 0.28 (0.22 to 0.32) |

join fails: the client's put returns `{"error": "put doc: gcrush: unit a07fd2f0 needs 3 peers, 1 are alive with room"}`, and `status` lists a and b from their member records with `"keeper": false`. In join mode the client's guild file names only the relay, and since c16fb5c ("keepers and deciders count only when the guild names them") a member record cannot make a keeper, so three Archive replicas cannot be placed. Built at cf729eb (the parent), join passes twice (put 0.65 and 0.54 s, get 0.41 and 0.46 s); at c16fb5c it fails twice. The script hides the error: the put's JSON goes to /dev/null and the run exits 1 with no message. Reproduce: `GFS_NAT_MODE=join deploy/nat/run.sh build/gcc/deploy/native/guildfsd`. The full check runs only the default relayed mode, which is why it passed.

## Placement, routing and identity (bench programs)

| bench | placement | router | rate | fraction | ideal | fair | share_fast | seconds | median_ns | runs |
|---|---|---|---|---|---|---|---|---|---|---|
| spread_5_of_6_regions | gcrush |  | 1 (1 to 1) |  |  |  |  |  |  |  |
| remap_one_peer_added | gcrush |  |  | 0.064 (0.064 to 0.064) | 0.0476 (0.0476 to 0.0476) |  |  |  |  |  |
| spread_5_of_6_regions | round_robin |  | 0 (0 to 0) |  |  |  |  |  |  |  |
| remap_one_peer_added | round_robin |  |  | 0.956 (0.956 to 0.956) | 0.0476 (0.0476 to 0.0476) |  |  |  |  |  |
| split_100_50 |  | por |  |  |  | 0.667 (0.667 to 0.667) | 0.667 (0.667 to 0.667) |  |  |  |
| burst_makespan |  | por |  |  | 10.5 (10.5 to 10.5) |  |  | 10.5 (10.5 to 10.5) |  |  |
| decision_10_candidates |  | por |  |  |  |  |  |  | 588 (577 to 599) |  |
| split_100_50 |  | greedy_nearest |  |  |  | 0.667 (0.667 to 0.667) | 0.998 (0.998 to 0.998) |  |  |  |
| burst_makespan |  | greedy_nearest |  |  | 10.5 (10.5 to 10.5) |  |  | 41.1 (41.1 to 41.1) |  |  |
| decision_10_candidates |  | greedy_nearest |  |  |  |  |  |  | 195 (194 to 197) |  |
| chain_verify_depth_8_warm |  |  |  |  |  |  |  |  | 67 (63 to 73) | 2e+03 (2e+03 to 2e+03) |
| chain_verify_depth_8_cold |  |  |  |  |  |  |  |  | 2.62e+05 (2.62e+05 to 2.63e+05) | 2e+03 (2e+03 to 2e+03) |

Placement and routing give the same results as on 2026-10-29. The timed rows are in the table: a POR decision 588 ns, a chain verified warm 67 ns and cold 262 µs.

## Throughput and storage per scheme and cipher (loopback)

48 MiB file, 6 peers. aegis is new.

| variant | get_MBps | put_MBps | stored_per_byte |
|---|---|---|---|
| replication x3, plain | 85 (68.7 to 89.3) | 91 (74.7 to 104) | 3 (3 to 3) |
| replication x3, xchacha | 81.8 (70.4 to 93.5) | 96.9 (92.9 to 105) | 3 (3 to 3) |
| replication x3, aegis | 88.2 (73.3 to 95.4) | 94.5 (83.6 to 106) | 3 (3 to 3) |
| erasure 4+2, xchacha | 70.2 (66.4 to 80.9) | 100 (84.3 to 104) | 1.5 (1.5 to 1.5) |

## Time to protect a lost holder's files again per delay

| delay_s | after_delay_s | detected_s | protected_again_s |
|---|---|---|---|
| 2 | 3.29 (2.97 to 3.39) | 0.181 (0.171 to 0.239) | 5.29 (4.97 to 5.39) |
| 5 | 3 (2.96 to 3.23) | 0.167 (0.164 to 0.214) | 8 (7.96 to 8.23) |
| 10 | 3.2 (3.12 to 3.28) | 0.17 (0.151 to 0.197) | 13.2 (13.1 to 13.3) |

## Relayed against direct, through two emulated NATs

8 MB file, cipher xchacha, the client behind b's NAT.

| rate | mode | bytes | get_MBps | get_s | put_MBps | put_s | ready_s |
|---|---|---|---|---|---|---|---|
| 20mbit | direct | 8e+06 (8e+06 to 8e+06) | 21.6 (20 to 23.5) | 0.37 (0.34 to 0.4) | 1.1 (0.761 to 1.11) | 7.24 (7.18 to 10.5) | 0.67 (0.6 to 0.77) |
| 20mbit | relayed | 8e+06 (8e+06 to 8e+06) | 25.8 (24.2 to 29.6) | 0.31 (0.27 to 0.33) | 0.761 (0.759 to 1.12) | 10.5 (7.16 to 10.5) | 0.65 (0.6 to 0.67) |
| 100mbit | direct | 8e+06 (8e+06 to 8e+06) | 23.5 (18.2 to 25) | 0.34 (0.32 to 0.44) | 3.11 (3.02 to 4.49) | 2.57 (1.78 to 2.65) | 0.67 (0.55 to 0.79) |
| 100mbit | relayed | 8e+06 (8e+06 to 8e+06) | 26.7 (23.5 to 29.6) | 0.3 (0.27 to 0.34) | 3.16 (3.12 to 3.2) | 2.53 (2.5 to 2.56) | 0.67 (0.57 to 0.69) |

## Repair over home uplinks against Architecture §14

| rate | delay_s | estimate_s | file_bytes | files | keepers | lost_bytes | measured_over_estimate | repair_s | transfer_s |
|---|---|---|---|---|---|---|---|---|---|
| 20mbit | 2 (2 to 2) | 4.83 (1.63 to 6.43) | 4e+06 (4e+06 to 4e+06) | 4 (4 to 4) | 5 (5 to 5) | 1.21e+07 (4.08e+06 to 1.61e+07) | 2.3 (1.69 to 4.46) | 12.8 (9.28 to 13.1) | 10.8 (7.28 to 11.1) |

Before (2026-10-29): repair_s 10.8 (9.22 to 14.1), measured_over_estimate 1.83 (1.38 to 2.52). This run is not faster: 12.8 s (9.28 to 13.1), within the earlier range.

## Repair window against the guild's MTBF (model, nothing measured)

| scenario | peers | TB_per_peer | uplink_Mbps | senders | repair_h | guild_mtbf_h | q_one_peer | p_loss_2_copies | p_loss_3_copies | p_loss_erasure_4_2 | p_any_second_failure |
|---|---|---|---|---|---|---|---|---|---|---|---|
| §14 home, one uplink | 10 | 4.0 | 20.0 | 1 | 444.0 | 1000.0 | 0.0435 | 0.0435 | 0.00189 | 0.0173 | 0.33 |
| §14 home, declustered | 10 | 4.0 | 20.0 | 9 | 49.4 | 1000.0 | 0.00493 | 0.00493 | 2.43e-05 | 0.00024 | 0.0435 |
| home, 100 peers, declustered | 100 | 4.0 | 20.0 | 99 | 4.49 | 100.0 | 0.000449 | 0.000449 | 2.01e-07 | 2.01e-06 | 0.0435 |
| data center (hw3 Q1) | 1000 | 100.0 | 1000.0 | 999 | 0.222 | 10.0 | 2.22e-05 | 2.22e-05 | 4.95e-10 | 4.95e-09 | 0.022 |
| data center, throttled (hw3 Q2) | 1000 | 100.0 | 100.0 | 999 | 2.22 | 10.0 | 0.000222 | 0.000222 | 4.95e-08 | 4.94e-07 | 0.199 |

Model (L3, hw3 part 2): repair_h is the bytes of one peer over `senders` uplinks; guild_mtbf_h is the peer MTBF (10,000 h, assumed) over the peers; q is one peer's chance to fail inside the window; p_loss is the chance that enough other holders of one unit fail inside it (any 1 of 1 for 2 copies, 2 of 2 for 3, 2 of 5 for erasure 4+2), and p_any_second_failure that any other peer does. Failures are taken as independent and exponential; owners leaving are not independent, which is why owner is a failure domain.

Reading: in §14's home case one uplink makes the window 444 h (18.5 days), 44% of the guild's 1,000 h MTBF, the RAID 5 rebuild problem of L3 and hw3 Q4; a unit with 2 copies is then lost with probability 0.044 per failure, and since GCRUSH spreads a peer's units over all the others, a second failure anywhere (0.33) hits some unit. Declustering over the 9 survivors' uplinks cuts the window ninefold and the loss for 3 copies from 1.9e-3 to 2.4e-5; erasure 4+2 sits between 2 and 3 copies at half the storage of 3.

## Scaling over clients in the data center (bench_guild)

| variant | scaling | phase | measure | p=1 | p=2 | p=4 | p=8 | p=16 |
|---|---|---|---|---|---|---|---|---|
| plain, replication | strong | write | MB/s | 154 (147 to 156) | 263 (256 to 279) | 444 (429 to 476) | 567 (553 to 590) | 531 (517 to 554) |
| plain, replication | strong | write | speedup | 1.0 | 1.71 | 2.89 | 3.69 | 3.45 |
| plain, replication | strong | write | serial fraction (Amdahl) |  | 0.169 | 0.128 | 0.167 | 0.242 |
| plain, replication | strong | read | MB/s | 401 (396 to 582) | 747 (698 to 754) | 959 (795 to 1.07e+03) | 1.5e+03 (1.41e+03 to 1.58e+03) | 1.47e+03 (1.39e+03 to 1.54e+03) |
| plain, replication | strong | read | speedup | 1.0 | 1.86 | 2.39 | 3.74 | 3.67 |
| plain, replication | strong | read | serial fraction (Amdahl) |  | 0.0727 | 0.224 | 0.163 | 0.224 |
| plain, replication | weak | write | MB/s | 126 (114 to 136) | 186 (171 to 214) | 431 (393 to 438) | 568 (547 to 586) | 590 (534 to 609) |
| plain, replication | weak | write | speedup | 1.0 | 1.48 | 3.43 | 4.52 | 4.69 |
| plain, replication | weak | write | serial fraction (Gustafson) |  | 0.518 | 0.19 | 0.497 | 0.754 |
| plain, replication | weak | read | MB/s | 348 (343 to 423) | 648 (647 to 711) | 1.06e+03 (850 to 1.1e+03) | 1.43e+03 (1.38e+03 to 1.5e+03) | 1.56e+03 (1.54e+03 to 1.59e+03) |
| plain, replication | weak | read | speedup | 1.0 | 1.86 | 3.05 | 4.11 | 4.48 |
| plain, replication | weak | read | serial fraction (Gustafson) |  | 0.139 | 0.317 | 0.556 | 0.768 |
| aegis, replication | strong | write | MB/s | 153 (150 to 156) | 272 (253 to 276) | 430 (407 to 454) | 562 (539 to 616) | 536 (499 to 549) |
| aegis, replication | strong | write | speedup | 1.0 | 1.78 | 2.82 | 3.68 | 3.51 |
| aegis, replication | strong | write | serial fraction (Amdahl) |  | 0.123 | 0.14 | 0.168 | 0.237 |
| aegis, replication | strong | read | MB/s | 389 (387 to 393) | 740 (714 to 750) | 1.13e+03 (1.08e+03 to 1.2e+03) | 1.44e+03 (1.39e+03 to 1.48e+03) | 1.4e+03 (1.34e+03 to 1.5e+03) |
| aegis, replication | strong | read | speedup | 1.0 | 1.91 | 2.9 | 3.69 | 3.61 |
| aegis, replication | strong | read | serial fraction (Amdahl) |  | 0.0496 | 0.127 | 0.167 | 0.229 |
| aegis, replication | weak | write | MB/s | 123 (119 to 130) | 199 (171 to 225) | 413 (411 to 449) | 567 (541 to 598) | 578 (575 to 610) |
| aegis, replication | weak | write | speedup | 1.0 | 1.62 | 3.36 | 4.61 | 4.7 |
| aegis, replication | weak | write | serial fraction (Gustafson) |  | 0.38 | 0.213 | 0.484 | 0.753 |
| aegis, replication | weak | read | MB/s | 365 (355 to 392) | 666 (654 to 698) | 888 (708 to 922) | 1.44e+03 (1.4e+03 to 1.46e+03) | 1.55e+03 (1.46e+03 to 1.56e+03) |
| aegis, replication | weak | read | speedup | 1.0 | 1.82 | 2.43 | 3.94 | 4.24 |
| aegis, replication | weak | read | serial fraction (Gustafson) |  | 0.177 | 0.523 | 0.58 | 0.784 |
| plain, erasure | strong | write | MB/s | 204 (199 to 204) | 345 (328 to 353) | 578 (570 to 595) | 768 (735 to 797) | 799 (778 to 822) |
| plain, erasure | strong | write | speedup | 1.0 | 1.69 | 2.84 | 3.77 | 3.92 |
| plain, erasure | strong | write | serial fraction (Amdahl) |  | 0.182 | 0.137 | 0.161 | 0.206 |
| plain, erasure | strong | read | MB/s | 311 (250 to 317) | 517 (500 to 528) | 880 (872 to 915) | 1.15e+03 (1.13e+03 to 1.18e+03) | 1.17e+03 (1.12e+03 to 1.2e+03) |
| plain, erasure | strong | read | speedup | 1.0 | 1.66 | 2.83 | 3.7 | 3.78 |
| plain, erasure | strong | read | serial fraction (Amdahl) |  | 0.202 | 0.137 | 0.166 | 0.216 |
| plain, erasure | weak | write | MB/s | 145 (135 to 151) | 249 (247 to 280) | 505 (487 to 523) | 756 (749 to 785) | 918 (904 to 927) |
| plain, erasure | weak | write | speedup | 1.0 | 1.72 | 3.49 | 5.22 | 6.34 |
| plain, erasure | weak | write | serial fraction (Gustafson) |  | 0.279 | 0.17 | 0.397 | 0.644 |
| plain, erasure | weak | read | MB/s | 290 (260 to 293) | 475 (473 to 485) | 857 (800 to 889) | 1.16e+03 (1.08e+03 to 1.18e+03) | 1.27e+03 (1.23e+03 to 1.32e+03) |
| plain, erasure | weak | read | speedup | 1.0 | 1.64 | 2.96 | 3.99 | 4.39 |
| plain, erasure | weak | read | serial fraction (Gustafson) |  | 0.364 | 0.348 | 0.573 | 0.774 |
| aegis, erasure | strong | write | MB/s | 201 (201 to 202) | 342 (338 to 355) | 561 (555 to 608) | 752 (744 to 763) | 807 (747 to 822) |
| aegis, erasure | strong | write | speedup | 1.0 | 1.7 | 2.79 | 3.74 | 4.01 |
| aegis, erasure | strong | write | serial fraction (Amdahl) |  | 0.175 | 0.145 | 0.163 | 0.199 |
| aegis, erasure | strong | read | MB/s | 292 (237 to 306) | 509 (504 to 517) | 862 (854 to 896) | 1.13e+03 (1.12e+03 to 1.14e+03) | 1.14e+03 (1.12e+03 to 1.14e+03) |
| aegis, erasure | strong | read | speedup | 1.0 | 1.74 | 2.95 | 3.86 | 3.9 |
| aegis, erasure | strong | read | serial fraction (Amdahl) |  | 0.149 | 0.119 | 0.153 | 0.207 |
| aegis, erasure | weak | write | MB/s | 139 (133 to 144) | 262 (237 to 285) | 503 (497 to 506) | 750 (714 to 786) | 922 (893 to 932) |
| aegis, erasure | weak | write | speedup | 1.0 | 1.89 | 3.63 | 5.41 | 6.65 |
| aegis, erasure | weak | write | serial fraction (Gustafson) |  | 0.109 | 0.124 | 0.37 | 0.623 |
| aegis, erasure | weak | read | MB/s | 290 (252 to 300) | 465 (455 to 480) | 842 (808 to 880) | 1.15e+03 (1.11e+03 to 1.18e+03) | 1.27e+03 (1.06e+03 to 1.31e+03) |
| aegis, erasure | weak | read | speedup | 1.0 | 1.6 | 2.9 | 3.97 | 4.37 |
| aegis, erasure | weak | read | serial fraction (Gustafson) |  | 0.395 | 0.365 | 0.576 | 0.775 |

Model: strong scaling (16 files in all, split among p clients) is read with Amdahl's law, f = (1/S - 1/p) / (1 - 1/p); weak scaling (the same files per client, so the bytes grow with p, as bench_guild does by default) with Gustafson's, f = (p - S) / (p - 1). S is the median MB/s at p over the median at one client. Six peers and the clients share one process and one machine, so p clients also share its cores.

Reading: all of this is one process on one machine (six peers and the clients as threads, TCP on loopback, storage on tmpfs where a flush costs nothing), with files of 8 MiB, one segment each, so the overlap of segments on the write path never runs here. It shows how the engine behaves when clients are added on one machine, not how a data center scales. Strong scaling gains up to 8 clients, 3.7 to 3.9 times one client for writes and reads in every variant, and stops: 3.5 to 4.0 at 16, and under replication the throughput falls a little between 8 and 16 (writes 567 to 531 MB/s, reads 1.50 to 1.47 GB/s). No single serial fraction describes the curves. For writes Amdahl's formula gives 0.12 to 0.18 from 2 to 8 clients and 0.20 to 0.24 at 16; for reads under replication it gives 0.05 to 0.07 at 2 clients and 0.13 to 0.22 at 4 and 8. A fraction that grows with p, and a throughput that falls, are not what Amdahl's law describes: it has no term for contention. The weak scaling rows say the same: the Gustafson fraction is not constant along a row (0.52, 0.19, 0.50, 0.75 for plain replicated writes). What limits the curves is not established. Candidates: the 20 hardware threads shared by everything (each client hashes on 8 threads); each peer's exclusive lock around a store or a record put, which also blocks reads (`core/engine/standard/peer.cpp`); memory bandwidth. No run recorded CPU use or a profile per client count, so none is shown. Erasure writes reach further than three replicas (800 against 535 MB/s at 16 clients); they move half the bytes.


## Single-thread references against the guild (not yet a COST)

| reference | MB | MBps | plain, replication write | plain, replication read | aegis, replication write | aegis, replication read | plain, erasure write | plain, erasure read | aegis, erasure write | aegis, erasure read |
|---|---|---|---|---|---|---|---|---|---|---|
| copy in tmpfs (cp) | 134.2 | 2.68e+03 (1.62e+03 to 2.74e+03) | never (to 16) | never (to 16) | never (to 16) | never (to 16) | never (to 16) | never (to 16) | never (to 16) | never (to 16) |
| BLAKE2b (b2sum) | 134.2 | 1.02e+03 (830 to 1.08e+03) | never (to 16) | p=8 | never (to 16) | p=4 | never (to 16) | p=8 | never (to 16) | p=8 |
| one client writing (plain, replication) | 134.2 | 150 (145 to 152) | p=1 | p=1 | p=1 | p=1 | p=1 | p=1 | p=1 | p=1 |

What this is and is not: McSherry's COST asks how many cores a system needs before it beats one thread doing the same task. This table does less. The references are one thread doing a part of the task (a copy; hashing alone), not the whole of it (read, hash, seal, write three copies), and the crossing is counted in clients, where one client already uses several threads and six peers work in the same process. The third row is the system itself with one client, there for scale: it crosses at p=1 by construction. Each crossing column is the fewest clients of the strong scaling table whose median MB/s reaches the reference, or never in the measured range.

Reading: one `cp` in tmpfs (2.7 GB/s) is never reached, by writes or reads, up to 16 clients. One thread of BLAKE2b (`b2sum`, 1.0 GB/s) is reached by reads at 4 to 8 clients (1.1 to 1.5 GB/s) and never by writes (535 to 800 MB/s at 16 clients). These bound the engine from above with tasks that are cheaper than its own; they are not its COST. A reference that does the whole task on one thread is the measurement still to make.

## Concurrent clients through one emulated uplink (NAT scenario, relayed)

| rate | clients | bytes | get_MBps | get_s | measured_over_share | put_MBps | put_MBps_per_client | put_s | ready_s | uplink_share_MBps |
|---|---|---|---|---|---|---|---|---|---|---|
| 20mbit | 1 | 8e+06 (8e+06 to 8e+06) | 26.7 (25.8 to 28.6) | 0.3 (0.28 to 0.31) | 0.304 (0.3 to 0.305) | 0.76 (0.751 to 0.762) | 0.76 (0.751 to 0.762) | 10.5 (10.5 to 10.7) | 0.63 (0.59 to 0.71) | 2.5 (2.5 to 2.5) |
| 20mbit | 2 | 8e+06 (8e+06 to 8e+06) | 66.7 (66.7 to 72.7) | 0.24 (0.22 to 0.24) | 0.384 (0.372 to 0.567) | 0.961 (0.929 to 1.42) | 0.48 (0.465 to 0.709) | 16.6 (11.3 to 17.2) | 0.63 (0.61 to 0.68) | 1.25 (1.25 to 1.25) |
| 20mbit | 4 | 8e+06 (8e+06 to 8e+06) | 133 (3.88 to 133) | 0.24 (0.24 to 8.24) | 0.448 (0.318 to 0.482) | 1.12 (0.796 to 1.21) | 0.28 (0.199 to 0.301) | 28.5 (26.6 to 40.2) | 0.65 (0.63 to 0.72) | 0.625 (0.625 to 0.625) |
| 100mbit | 1 | 8e+06 (8e+06 to 8e+06) | 26.7 (25 to 29.6) | 0.3 (0.27 to 0.32) | 0.255 (0.251 to 0.36) | 3.19 (3.14 to 4.49) | 3.19 (3.14 to 4.49) | 2.51 (1.78 to 2.55) | 0.64 (0.59 to 0.71) | 12.5 (12.5 to 12.5) |
| 100mbit | 2 | 8e+06 (8e+06 to 8e+06) | 66.7 (66.7 to 72.7) | 0.24 (0.22 to 0.24) | 0.376 (0.323 to 0.422) | 4.71 (4.04 to 5.28) | 2.35 (2.02 to 2.64) | 3.4 (3.03 to 3.96) | 0.71 (0.61 to 0.78) | 6.25 (6.25 to 6.25) |
| 100mbit | 4 | 8e+06 (8e+06 to 8e+06) | 145 (139 to 160) | 0.22 (0.2 to 0.23) | 0.448 (0.421 to 0.506) | 5.59 (5.26 to 6.32) | 1.4 (1.32 to 1.58) | 5.72 (5.06 to 6.08) | 0.72 (0.64 to 0.84) | 3.12 (3.12 to 3.12) |

Model: every client behind b's NAT sends through b's one uplink, so the uplink bounds the sum and each client gets rate / clients (uplink_share_MBps). put_MBps counts the bytes of every client.

Reading: the model is too simple for a chained put, and the table was measured before the chain was ordered by nearness. A chained put stores the whole unit at each hop before it forwards it, and an 8 MB file is one unit, so a put is one serial transfer per shaped link on its chain: two for the chain b, relay, a (about 6.4 s at 20mbit), more when the chain starts elsewhere. That is why one client takes 7.2 or 10.5 s here and why the sum stays at 0.30 to 0.45 of the uplink. After the chain-order change (decisions.md, 2026-11-25, six interleaved runs) one relayed put takes 7.0 s in every run and four at once 23 s instead of 26 to 39 s; this table has not been rerun since. No put failed in 5 runs of 4 clients; before the transport fix of this night one in three did. Reads take 0.2 to 0.3 s whatever the rate: the fetch reads the copy on b, beside the client, so reads through the relay are not measured here.

## Declustered repair over 4, 6 and 8 keepers (20mbit uplinks)

| keepers | declustered_s | delay_s | file_bytes | files | lost_bytes | measured_over_declustered | one_uplink_s | repair_s | transfer_s |
|---|---|---|---|---|---|---|---|---|---|
| 4 | 11.8 (10.2 to 13.9) | 2 (2 to 2) | 4e+06 (4e+06 to 4e+06) | 32 (32 to 32) | 8.84e+07 (7.63e+07 to 1.04e+08) | 4.04 (3.06 to 4.2) | 35.3 (30.5 to 41.7) | 46.2 (38.1 to 58.3) | 44.2 (36.1 to 56.3) |
| 6 | 5.48 (3.88 to 6.12) | 2 (2 to 2) | 4e+06 (4e+06 to 4e+06) | 32 (32 to 32) | 6.85e+07 (4.85e+07 to 7.65e+07) | 4.94 (4.49 to 5.8) | 27.4 (19.4 to 30.6) | 29.1 (20.9 to 33) | 27.1 (18.9 to 31) |
| 8 | 2.77 (1.63 to 3.23) | 2 (2 to 2) | 4e+06 (4e+06 to 4e+06) | 32 (32 to 32) | 4.85e+07 (2.85e+07 to 5.65e+07) | 10.5 (7.16 to 14.2) | 19.4 (11.4 to 22.6) | 26.4 (23.5 to 32) | 24.4 (21.5 to 30) |

Model (hw3, declustered recovery): each segment's primary rewrites its lost unit, so the survivors send in parallel and the time is the lost bytes over the aggregate uplink of the keepers - 1 survivors (declustered_s); one_uplink_s is Architecture §14's estimate, over one uplink. transfer_s is repair_s less the 2 s repair delay.

Reading: the repair is not declustered, and why is not established. The model gives 11.8, 5.5 and 2.8 s for 4, 6 and 8 keepers; the measured transfer is 44, 27 and 24 s, 4 to 10 times more, and close to what one uplink would take (35, 27 and 19 s). One avoidable cost was found and removed afterwards: a repairer whose id is above the other holders' fetched each unit from another survivor instead of reading its own copy (3.1 s against 0.05 s per read on that keeper). Two runs after that give 37.5, 21.8 and 20.7 s: 15 to 20% better at 4 and 6 keepers, inside the earlier range at 8, and still at the one-uplink estimate. So that fetch was a cost, not the cause. What is known: the primaries are spread evenly (each survivor has its share of 3,000 segments in a test) and so are the new holders. What is not measured: the bytes each survivor sends, and the 5 to 10 s between the loss and the first rewrite, which alone is several times the model at 8 keepers. Until those are measured, Architecture §14's single-uplink estimate is the one to use.

Why, measured on 2026-11-25 with the bytes each survivor sent (`sent_bytes`, and samples every half second on stderr; one traced run per size):

| keepers | lost MB | sent by each survivor, MB | busiest share | busiest over one uplink, s | first repair bytes, s | repair_s |
|---|---|---|---|---|---|---|
| 4 | 92.3 | 25.6, 40.8, 39.4 | 0.39 | 16.3 | 4.5 (the last survivor: 11) | 35.9 |
| 6 | 64.5 | 15.8, 7.4, 10.3, 14.8, 31.0 | 0.39 | 12.4 | 5 to 8 | 21.8 |
| 8 | 28.5 | 3.3, 12.3, 1.2, 8.3, 1.0, 0, 4.9 (less 3.5 each of background) | 0.43 | 4.9 | 6.5 | 17.7 |

The repair is declustered in bytes and not in time. The survivors send about the lost bytes between them, so no unit crosses an uplink twice; but the time is set by the survivor that finishes last, and two things the model leaves out decide which one that is. The split is uneven: a segment's primary is its first holder not suspected, and gcrush lists holders in a random order, so with 7 to 23 lost units the busiest survivor sends 39 to 43% of them where the model gives each 1 / (keepers - 1), 33, 20 and 14%; the shares even out only when the lost units far outnumber the survivors (3,000 segments in the unit test). And each survivor starts when it has seen the loss: 4.5 to 8 s after it here, of which the experiment subtracts only the 2 s repair delay, and at 4 keepers one survivor started at 11 s and was still sending at the end. A survivor rewrites its files one after the other at 60 to 90% of its uplink, the rest taken by the command's polling and the guild's own traffic (about 0.2 MB/s a peer). The start plus the busiest survivor's bytes over one uplink account for part of the time, not all: at 8 keepers they give about 11.4 s against 17.7 s traced and 24.4 s median, and at 4 and 8 keepers the measured median is above even the one-uplink estimate (44.2 s against 35.3 s, 24.4 s against 19.4 s), and at 6 keepers just below it (27.1 s against 27.4 s). Each primary repairs its files one after the other and commits each with a quorum write; how much of the remaining 5 to 15 s that takes, and why one survivor sees the loss 6 s after the others, is not measured.

## What they show

On one machine (six peers and the clients in one process, loopback, tmpfs): one client writes 150 to 200 MB/s and reads 290 to 400; eight clients write 560 to 770 and read 1.1 to 1.5 GB/s, 3.7 to 3.9 times one client, and sixteen add nothing. What stops the gain is not established (the reading under the scaling table lists the candidates). None of this is a data center: the scaling on the cluster's nodes is still to run. Through the command an operation carries a fixed cost, the start of the command and its connection (about 0.1 to 0.3 s), so the throughput table's 48 MiB file mostly measures that; one run with a 256 MiB file gave 197 MB/s written and 343 read.

Over emulated WAN links: reads no longer cross the slow uplink in this scenario (the fetch reads the nearest copy: 3.6 s to 0.3 s for 8 MB at 20mbit), four puts at once through one uplink no longer fail, and a joiner behind a NAT is ready in about 7 s (`ready_s` of the NAT scenario's join mode, in decisions.md; no table here). Puts are bounded by the chain: one serial transfer per shaped link. Repair over home uplinks is not faster than on 2026-10-29 (12.8 s against 10.8 s, ranges overlapping), and repair is declustered in bytes but not in time: 4 to 10 times the model, set by the survivor that starts last or carries most (39 to 43% of the lost units here), as the traced runs show.

The tuning sweep was run on loopback only: there, no value of a `[tuning]` key gains for one shape of load without losing for the other beyond the spread, so the defaults stay. It says nothing about the WAN.

## The tuning keys that bear on throughput, one at a time (bench_guild)

| key | value | default | write MB/s, 1 clients | read MB/s, 1 clients | write MB/s, 4 clients | read MB/s, 4 clients |
|---|---|---|---|---|---|---|
| piece_threads | 2 |  | 169 (166 to 174) | 531 (507 to 581) | 512 (487 to 549) | 1.39e+03 (1.26e+03 to 1.49e+03) |
| piece_threads | 4 |  | 183 (159 to 191) | 522 (504 to 562) | 557 (501 to 591) | 1.39e+03 (1.34e+03 to 1.45e+03) |
| piece_threads | 8 | yes | 185 (185 to 189) | 538 (519 to 561) | 593 (581 to 595) | 1.44e+03 (1.38e+03 to 1.47e+03) |
| piece_threads | 16 |  | 186 (181 to 193) | 531 (483 to 557) | 576 (553 to 582) | 1.4e+03 (1.36e+03 to 1.45e+03) |
| sessions_per_peer | 1 |  | 186 (183 to 189) | 527 (456 to 574) | 577 (549 to 587) | 1.38e+03 (1.36e+03 to 1.43e+03) |
| sessions_per_peer | 2 |  | 188 (184 to 190) | 523 (481 to 595) | 573 (566 to 584) | 1.37e+03 (1.26e+03 to 1.41e+03) |
| sessions_per_peer | 4 | yes | 187 (185 to 191) | 527 (514 to 563) | 570 (548 to 584) | 1.42e+03 (1.37e+03 to 1.45e+03) |
| sessions_per_peer | 8 |  | 184 (182 to 192) | 520 (504 to 558) | 563 (555 to 608) | 1.39e+03 (1.35e+03 to 1.41e+03) |
| parallel_calls | 8 |  | 181 (180 to 193) | 522 (518 to 574) | 585 (544 to 623) | 1.41e+03 (1.39e+03 to 1.44e+03) |
| parallel_calls | 32 | yes | 189 (184 to 192) | 541 (515 to 569) | 603 (541 to 615) | 1.4e+03 (1.39e+03 to 1.41e+03) |
| parallel_calls | 128 |  | 188 (186 to 193) | 529 (504 to 597) | 577 (555 to 595) | 1.36e+03 (1.21e+03 to 1.45e+03) |
| write_spares | 0 |  | 192 (187 to 195) | 525 (492 to 530) | 578 (524 to 586) | 1.33e+03 (1.3e+03 to 1.41e+03) |
| write_spares | 2 | yes | 186 (184 to 190) | 533 (509 to 564) | 561 (544 to 575) | 1.4e+03 (1.32e+03 to 1.44e+03) |
| hedge_floor_ms | 10 |  | 188 (185 to 194) | 538 (514 to 574) | 573 (548 to 606) | 1.37e+03 (1.25e+03 to 1.39e+03) |
| hedge_floor_ms | 50 | yes | 191 (184 to 195) | 539 (531 to 615) | 573 (541 to 577) | 1.38e+03 (1.31e+03 to 1.4e+03) |
| hedge_floor_ms | 200 |  | 187 (183 to 190) | 540 (527 to 559) | 572 (554 to 604) | 1.38e+03 (1.34e+03 to 1.41e+03) |

Each key of [tuning] is moved alone around its default, the others at theirs. A default stays unless another value gains for one shape of load and loses for none, beyond the spread of the runs.
