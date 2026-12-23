# What the matrix certifies

GuildFS is a "big data distributed file system for the common folks". That sentence carries assumptions. Each one is written here as a property that must hold in every valid configuration, with the test that checks it. A matrix test never depends on a module's implementation: it drives the backend like a user does, and reads results back.

A property that a configuration cannot offer by nature is listed as not applicable for it, with the reason (the same function that refuses an invalid `guildfs.ini` gives it). Not applicable is never a silent skip: the report shows it.

The outcomes in the report:

- `pass`: the test ran and every check held;
- `skip: <reason>`: the configuration, or the system, cannot offer the property by nature; nothing is certified for it;
- `xfail: <what> (<numbers>): <the failed check>`: a known defect, found and written down but not fixed; the check still runs, and its failure message is kept;
- `fail`: a check failed; `fail: passed, though marked a known defect` means a known defect's check held, so the defect is gone or the test no longer sees it, and the mark must be removed.

A configuration is certified only if no property failed and at least one passed: a run where every test skipped certifies nothing and fails.

## The assumptions

- Common folks: machines of different sizes, owned by different people, at home behind NATs, on slow uplinks, switched off at night. Nobody is an administrator of the whole guild.
- Big data: files larger than memory, many files, many clients at once, data read by analytics jobs.
- Distributed file system: files with paths, versions, permissions, and durability that survives failures.

## Properties

### Data

| Id | Property | Test |
|---|---|---|
| D1 | What was written is what is read, byte for byte, whole and by range. | Put files of 0 bytes, 1 byte, one piece, one segment plus one byte, several segments; get whole and by ranges across piece and segment borders; compare hashes. |
| D2 | A file larger than the memory limit is written and read without holding it in memory. | Put and get a file above the segment memory limit; the process stays under the limit. |
| D3 | Corrupted stored data is never returned, and is repaired. | Flip bytes in a holder's stored unit; the read still returns the right bytes; after an audit the unit is whole again. |
| D4 | The same content stored twice costs its space once. | Put a file, put it again under another path and as a new version with a small edit; stored bytes grow by about the edit. |
| D5 | Many small files work as well as one large file. | Put, list and get 2,000 small files; every one is read back. |

### Durability and failures

| Id | Property | Test |
|---|---|---|
| F1 | An Archive file survives the loss of any `replicas - 1` holders (or `m` units with erasure). | Stop that many holders of a file; the read succeeds. |
| F2 | After a holder is gone longer than the repair delay, the file is back at its target on other peers. | Stop a holder, advance past the delay, scan; count the holders. |
| F3 | A peer that comes back before the delay causes no repair and is used again. | Stop a holder, restart it within the delay; no unit moved. |
| F4 | An owner leaving with all their machines loses no Archive or Critical file. | Stop every peer of one owner; every such file is read. |
| F5 | A Critical write succeeds only once its target is met, and fails cleanly otherwise. | With too few peers up, the put fails and leaves no version; with enough, it commits. |
| F6 | A Default file is best effort: readable while a holder lives, and no promise beyond. | Read with one holder up; the report states the class's promise, no repair expected. |
| F7 | A crash in the middle of a write leaves the previous version intact. | Kill the writer mid put; the old version is read; no partial version is listed. |
| F8 | A peer that lost its disk rejoins and is filled again. | Wipe a holder's data directory, restart; after a scan its files are back at target. |

### Versions and deletion

| Id | Property | Test |
|---|---|---|
| V1 | Every put makes a version; history lists them; an old one can be read and restored. | Three puts on one path; history shows three; get and restore the first. |
| V2 | Two writers at once both keep their version. | Two clients put the same path without seeing each other; both versions are listed as siblings. |
| V3 | A deleted file stays restorable for its retention, then its space is reclaimed. | Delete, restore within retention; delete again, pass retention, purge; stored bytes drop. |
| V4 | Deleting a Critical file needs its approvers. | Delete without approvals fails; with them it succeeds. |
| V5 | A snapshot keeps its files readable whatever happens to them after. | Snapshot, delete and purge; the snapshot still reads every file. |

### Members and trust

| Id | Property | Test |
|---|---|---|
| T1 | A member does only what their delegation allows. | A reader cannot write; a writer cannot invite; an approver can approve. |
| T2 | A revoked member is shut out everywhere, and what it wrote before stays. | Revoke; their reads, writes and sessions are refused by every peer; another member still reads the file they wrote. |
| T3 | Someone outside the guild learns nothing and changes nothing. | A stranger's key is refused at the handshake; with a cipher, stored units and the wire show no plaintext. |
| T4 | A peer cannot pass for another, a relay included. | A session whose key does not match the expected peer is refused. |
| T5 | A new member joins knowing one keeper's address. | A peer and a client start with the keeper only, and read and write files. |
| T6 | A keeper is retired without losing a file. | Revoke a keeper from a time ahead; its units are stored again on others while it still answers; no new unit goes to it. |
| T7 | The guild's rules are a charter that only a quorum of its founders seals or changes. | A charter with too few seals, or edited after sealing, is refused at start; the next one is taken with a quorum of seals and not with fewer; a member never goes back to an older one. |
| T8 | Any founder acts for the guild. | A member one founder invited is revoked by another; what it wrote stays. |

### Network

| Id | Property | Test |
|---|---|---|
| N1 | Peers behind different NATs exchange files through a relay. | The namespace scenario with two NATs, one symmetric. |
| N2 | A direct path is used when there is one, and a relayed session moves to it without failing a read. | Open the direct path during a read; the read completes; later calls are direct. |
| N3 | A slow uplink slows a transfer, it does not break it. | Rate-limit a holder's uplink; reads complete and prefer faster holders. |
| N4 | A peer that stops answering is routed around within a call's deadline. | Freeze a holder during a read; the read completes from the others. |

### Scale and clients

| Id | Property | Test |
|---|---|---|
| S1 | Many clients at once all succeed, and none corrupts another's file. | 16 clients write and read their own files and one shared path together. |
| S2 | Load spreads as the placement promises. | After many puts, each peer's stored bytes stay within a bound of its share by capacity. |
| S3 | The CLI, the TUI's calls, the mount and the Spark connector see the same files. | Write through one, read through each of the others. |
| S4 | Spark gets the same results on GuildFS as on local files, through the connector and through the mount. | WordCount on a few MB each way; compare outputs. |
| S5 | A member's graph of the guild matches what the guild is, as far as that member can know. | Compare the graph's members, paths and placements with the scenario's ground truth. |

### Platforms and configurations

| Id | Property | Test |
|---|---|---|
| P1 | Every property above holds on Linux and on Windows. | The suite runs on both. |
| P2 | Linux and Windows peers work in one guild. | A mixed guild runs D1, F1, V1 and T2. |
| P3 | Every valid `guildfs.ini` runs; every invalid one is refused at start with the reason. | Each configuration of the matrix starts or is refused; nothing half starts. |
| P4 | In a standard guild, members whose settings disagree are told so, and no data is harmed. | Start a member with another cipher or seed; it is refused or warned, files stay readable by the others. |

## What the suite holds

`suite.py` certifies these properties, each in the test named by its id; `python -m tools.matrix`
writes the outcome of each on each configuration to `build/matrix/report.md`.

| Id | In the suite | Skipped where |
|---|---|---|
| D1, D4, D5 | yes | D4: in_memory storage |
| D2 | yes: a file of ten segments and a byte (640 MiB, one copy) is written by one backend and read whole and by range by another; the peak memory of each (VmHWM on Linux, the peak working set on Windows) stays under MEM_LIMIT (512 MiB), below the file's size. Measured on 2026-11-25: a writer 411 to 461 MiB and a reader 197 MiB for 640 MiB, and 410 and 204 MiB for 1.28 GB, so what a backend holds does not grow with the file; before the allocator was told to give freed segments back (decisions.md) a writer held 886 MiB for 1.28 GB | |
| D3 | yes: the read returns the right bytes with every unit damaged that it may lose, and with a scrub every second each damaged unit is whole again within the test, in place or on another keeper the file then names | in_memory storage |
| F1, F2, F3, F4, F5, F6 | yes | |
| F7 | yes: the writing backend is killed once the first units of a two segment put land (after one second under in_memory) | |
| F8 | yes | in_memory storage |
| V1, V2, V3, V5 | yes; the purge of V3 and V5 in a test of its own: after a deletion every keeper is restarted with its clock 38 days ahead (`[machine] clock_ahead_seconds`), the deleted file's units are freed, those a snapshot names are kept and restored | the purge: in_memory storage |
| V4, T1, T2, T5 | yes, in a guild with a root key; T5 as a user invited by a member | flat_acl identity |
| T3 | yes: junk, a made-up hello with a forged auth, and a client of another seed are refused; no unit file holds a marker of the file | units: in_memory storage, and cipher = plain (units in the clear by definition) |
| T4 | yes: a genuine keeper key whose own guild.toml names it k3 is never reachable as k3 and holds nothing | flat_acl identity |
| T6, T7, T8 | yes, in a guild of three founders whose charter is sealed through `guildfs seal` | flat_acl identity |
| N4 | yes: as many holders as a read may lose are frozen with SIGSTOP; the read must end within 20 s on every configuration. Until 2026-11-25 a slow read with two frozen (three copies) was skipped as a known defect; it took 13.2 s and 13.3 s that day, so the bound is now enforced there too | Windows (no SIGSTOP) |
| S1, S2 | yes | S2: in_memory storage |
| S3 | yes, without Spark: a file put through the command is listed and read through the TUI's link (guildfs.tui.link, no terminal UI); where guildfs_mount is built and FUSE is there, read through the mount, and a file written through the mount is read through the command and the TUI's link | the mount part: no guildfs_mount or no FUSE |
| S5 | yes: the graph a reader gets names every keeper and no other, and the holders it gives a new file are the keepers whose disks grew | the disks: in_memory storage |
| P3 | yes, three invalid setups | |
| P4 | yes: a keeper restarted with another cipher and one Archive copy harms no file of the others, and another keeper says on stderr that it runs with other settings | the warning: static_address_book discovery (no member records) |
| N1, N3 | outside the suite: `python -m tools.matrix.network [--config NAME]` runs deploy/nat/run.sh relayed, join, relayed at 20mbit, and four puts of 8 MB at once at 20mbit (Linux, namespaces), on the script's own guildfs.ini or on a configuration of the matrix | join: static_address_book discovery, flat_acl identity |
| P1 | yes: the same suite and runner on Windows, with the Windows Python and the mingw build (`python -m tools.matrix`); every OS difference is in `tests/os_support.py`. On 2026-11-25 the whole matrix ran there at commit `624485a`: 11 of 12 configurations certified at once (31 properties passed on `submitted`, `advanced`, `aegis` and `pair-6`), and on `pair-3` F7 could not place its kill, the put ending first under fixed chunking; with a file of two segments and more it passed there three times of three | Windows: N4 (no SIGSTOP); N1, N3 (network namespaces) |
| P2 | yes: `python -m tools.matrix.mixed` (from Windows, with a Linux guildfsd built in WSL) runs three Linux peers in WSL and two Windows peers in one keyed guild, keepers on both sides, the Windows peers relayed through a Linux one; D1 written on each side and read whole and by range on the other, F1 with a Windows holder then a Linux holder stopped and the file read on both sides, V1 with versions from both sides, T2 with a member revoked from Linux refused on both; outcomes in `build/matrix/mixed.json` | the relay l1 is never the holder stopped; the default configuration only |
| N2 | outside the suite: the `upgrade` mode of `python -m tools.matrix.network` reads a Default file that the peer behind the first NAT alone holds, through the relay at 20mbit, opens a direct path to that peer one second into the read, and requires the read to complete with the right bytes and the path to that peer to be direct afterwards (the member's graph says which path a call takes) | Windows (network namespaces) |
| S4 | yes: Spark's WordCount (`spark/jobs/wordcount.py`, local mode) on a text of 4 MB read from and written to local files, `gfs://` through the connector (`spark/`, built if needed) and `file://` through `guildfs_mount`; each output must equal the words counted in Python, and the connector's is read back with the command | no Java, no Spark (`SPARK_HOME`, else `~/spark-4.2.0-bin-hadoop3`); the mount part: no guildfs_mount or no FUSE |

`python -m tools.matrix --quick` runs every configuration with only the properties of `QUICK` in `__main__.py`, those whose tests took under 5 s in a full run (`build/matrix/<name>.seconds.json`).

## Which configurations run

Since any implementation works with any other, the matrix does not run every combination:

- pairwise: every pair of choices of two different modules appears in at least one configuration;
- the submitted configuration;
- edge cases: every baseline together, every advanced implementation together, the smallest and the largest value of each setting that changes behaviour;
- `aegis`: the advanced configuration with `cipher = aegis`, the third cipher, which runs beside the pairwise ones and is not one of their choices.

On 2026-11-25 the whole matrix ran on Linux at commit `451c23f`: 12 of 12 configurations certified, 33 properties passed on `submitted`, `advanced`, `aegis` and `pair-6`, and nothing failed (the others skip what in_memory storage or flat_acl identity cannot offer). The network modes ran on every configuration the same day (`python -m tools.matrix.network --config NAME`): 58 of 60 passed at once, with the join mode skipped where a peer cannot join; the two that failed, `crowd` on `pair-1` (one of four puts at once) and `upgrade` on `pair-7` (no Default file on the peer behind the NAT in 12 tries, since raised to 24), passed three times of three when run again with less else on the machine. A sampled form (the submitted configuration and a few pairs) runs in the full check. The whole matrix runs before a release of `main` that changes a module's interface or the engine.
