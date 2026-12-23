# The local interface

How a client on the same machine (the `guildfs` command, the TUI, the Spark connector, the mount)
talks to the backend, `guildfsd` (`app/backend.hpp`). This file is the contract; `cli/guildfs/local.py` is
a short client of it in standard Python, and `tests/unit/app/test_backend.cpp` drives it
from C++.

## Finding and opening the backend

- One backend per state directory (`[machine] state` in guildfs.ini, or `--state`), which it
  holds with `<state>/backend.lock`. It listens on `127.0.0.1` only, on a port the system picks,
  and writes the port in decimal to `<state>/backend.port` and a random token of 64 hex digits to
  `<state>/backend.token`, a file only its user can read. It writes the token first, so a client
  that finds the port finds the token. Both files are removed when it stops; files a crash left
  are replaced at the next start, and a client that finds them meets a closed port.
- A client reads both files, connects, and sends a `hello` first. The backend compares tokens by
  their hashes, so the time it takes says nothing about the token, and never writes the token
  anywhere else.

## Frames

Every message, both ways, is a frame:

- a length: 4 bytes, big-endian, from 1 to 65536;
- a header of that length: keys and values in turn, each a UTF-8 string followed by a NUL byte,
  no key twice. A number is written in decimal, a boolean as `true` or `false`. No escapes: no
  key or value may hold a NUL byte;
- if the header has `bytes`, that many raw bytes, at most 1 MiB.

In Python, `struct.pack(">I", len(h)) + h` sends a header `h`, and `h.split(b"\0")` reads one; in
Java, `DataOutputStream.writeInt` and `DataInputStream.readInt` and `readFully` do the same.

A request is one frame whose `op` names the operation; a put follows it with data frames. An
answer is zero or more item frames, each with `item` naming its kind (`data`, `entry`, `peer`,
`vertex`, `edge`), then one last frame without `item`: `ok` = `true` and the result's fields, or
`ok` = `false` with `error` (a message for people) and `code`. Requests on one connection are
answered in turn; requests on several connections run at once, the backend's one client serving
them all together.

## Operations

`hello` must come first, with `token` and `version` = 1; its answer has `version`, `guild`,
`state`, `peer`, `user`, `identity` (as the backend runs) and `client` (whether it runs one).

| op | fields | items | last frame |
|---|---|---|---|
| `put` | `path`, `class` (swarm, archive, critical), `size` | | `version` |
| `read` | `path`, `offset` (0), `length` (to the end), `version` (0: the current one; else that version, current or not, while its units last) | `data` | `version`, `size` (bytes sent), `file_size`, `complete` |
| `open` | `path` | | as `read`, with `size` 0 |
| `ls` | `prefix` | `entry` | |
| `history` | `path` | `entry`, oldest first, `health` empty | |
| `rm` | `path` | | `version`, `approvals`, `required`, `deleted` |
| `restore` | `path` | | `version` |
| `rename` | `from`, `to` | | `version` (of `to`); no byte moves, the new path names the same units |
| `snapshot` | `name`, `prefix` | | `files` |
| `restore_snapshot` | `name` | | `restored` |
| `drop_snapshot` | `name` | | |
| `cache` | `path`, `peer` (a name or a key) | | `segments` |
| `revoke` | `name` (a name or a key), `at_us` (optional: from when it counts, microseconds since the Unix epoch; now if left out) | | |
| `status` | | `peer` | |
| `graph` | `prefix`, optional | `vertex`, `edge` | |
| `setup` | | `module` | the settings |
| `init` | `file` | | `key` |
| `invite` | `file`, `root`, `role` | | `key` |
| `stop` | | | |
| `events` | `since` (0), `count` (all), `follow` (false) | `event` | `last` |

- An `entry` has `path`, `version`, `kind` (file or tombstone), `storage_class`, `size`,
  `versions` (more than one is a conflict), `untrusted`, `complete` (read from a quorum of
  keepers), `health` (swarm, protected, at risk, unavailable), `holders` (the fewest
  peers any of its segments is on, what a class's copies count against; 0 in `history`) and `written_us` (when its writer signed it, by the writer's
  clock, in microseconds since 1970: the time the mount and the Spark connector give the file).
- A `peer` has `name`, `id` (its key in short hex), `address`, `keeper`, `reachable`, `revoked`
  (a founder revoked it, from whatever time, as the client last read the revocations), and what
  the client measured of it: `path`, `direct` or `relayed` (the path its transport takes to it
  now, or would take), `via` (the relay's short key, when relayed), and once its router has a
  sample of a transfer from that peer, `bytes_per_s` and `delay_us` (POR: discounted means of the
  rate and of the time a transfer took; greedy_nearest: the last transfer's time, no rate).
- A put's bytes follow its request in data frames (`item` = `data`, `bytes`, then the bytes)
  that add up to `size`, each of 1 byte to 1 MiB. If the put fails before it took them all, the
  backend reads and drops the rest, so the connection goes on; a frame of another kind, or more
  bytes than announced, ends the connection.
- A `read` sends the range in data frames, a segment at a time; the backend reads the next segment
  while it sends one, `READ_AHEAD` (2) of them, so it holds three at most (64 MiB each at most) and
  the client one frame. Each `read` reads the version current at that moment, and its last
  frame names it, with `versions`, how many versions of the path are current (more than one is a
  conflict, and the newest was read): a reader that opened version `v` and is answered another opens again. Reading a
  given version directly needs a core change (below).
- `graph` gives what this machine knows of the guild, nothing fetched for it but the pings of
  `status` and, with `prefix`, the listing of `ls`. Vertices: the `root`; each `peer` of
  guild.toml with `name`, `address`, `keeper`, `relays`, `region`, `owner`, `capacity` and
  `reachable` as this machine sees it, the `path`, `via`, `bytes_per_s` and `delay_us` of
  `status`, and where the backend runs a peer, `liveness` (`alive`, `suspected` or `dead`, as
  that peer's liveness module sees it); then each peer the client learnt from its member record
  when it opened, which guild.toml does not list, with `learnt` = `true`, its short key as `id`,
  `name` empty, `address`, `keeper`, `reachable` and the fields of `status`; each `user` with `name`, `approver` and `revoked`; with
  `prefix`, each `file` (`id` = `file:<path>`) with `version`, `size`, `storage_class`, `health`.
  Edges: `delegates` from the root to each member, `relayed_by` from a peer to the relay
  guild.toml names for it, `holds` from a file to each peer its manifest names, by its full key
  (a learnt peer's is the one its short key starts), with `held_bytes`, the plain bytes of the
  file's segments that peer keeps a unit of. What is absent is unknown: no `liveness` on a machine
  that runs no peer or for a learnt peer, no rate or delay before a transfer from that peer.
  `guildfs graph --json` and the TUI also give each peer `holds_bytes`, the sum of its `held_bytes`,
  when files were listed.
- `snapshots` gives each snapshot that names a file as a `snapshot` item with its `name` and
  `files`, how many files it names.
- `blocks` with `path` gives the file's segments in order, each a `block` item with its plain
  `offset` and `length` and `holders`, the full keys of the peers its manifest names for its units,
  comma separated: what the Spark connector reports as block locations.
- `events` gives what the backend saw happen, oldest first, from the last 256 it keeps in memory:
  each `event` has `seq` (from 1 since the backend started), `time_ms` (Unix time) and `kind`:
  `put` or `get` it served (`path`, `size` in bytes, `us` it took), `reachable` or `unreachable`
  (`peer`, its short key, and `name`), a peer whose reachability changed since a `status` or
  `graph` last found it, or the first time one found it, `refused` (`op`, `error`: a request
  refused as unknown or for want of a client, or a hello refused) and `failed` (`op`, `error`).
  It sends those after `since`, at most `count`; with `follow` = `true` it then waits for more
  until it sent `count`, the client closes the connection, or the backend stops. The last frame's
  `last` is the `seq` of the last event sent, the `since` of a later request. It needs no client.
- `setup` gives this machine's setup as the backend runs it, and needs no client: an item
  `module` per module with `name` and `implementation`, then `swarm_replicas`,
  `archive_replicas`, `critical_replicas`, `erasure_data`, `erasure_parity`,
  `critical_approvals`, `repair_scan`, `archive_delay`, `critical_delay` and `scrub` (seconds),
  and `data`, the peer's data directory.
- `init` and `invite` make identity files as `guildfs init` and `guildfs invite` do; give
  absolute paths, since the backend's working directory is not the client's.
- `stop` answers, then the backend closes every connection, so a transfer in flight fails
  cleanly, stops its client and its peer, and removes its port and token files.

## Errors

| code | meaning | connection |
|---|---|---|
| `refused` | the first frame was no hello of this version with the token | closed |
| `frame` | a frame after the hello was too long, had a bad header, or did not arrive in time (a first frame like that is `refused`, as it is no hello) | closed |
| `unknown` | no operation of that name | goes on |
| `no_client` | a peer's backend whose client could not open, and why | goes on |
| `failed` | the operation failed; `error` says why, as the guildfs command prints it | goes on |

A field that is no whole number where one is expected counts as absent.

## Limits

A hello must arrive within 2 s of connecting. Once a frame's length arrived, the rest of it must
arrive within 30 s, and each frame the backend sends must leave within 30 s; a connection idle
for an hour is closed. At most 32 connections at once: past them a connection is closed at once.
A client that stops reading or writing in the middle of a transfer holds the backend's client
until those 30 s pass; `status` still answers meanwhile.

## Not yet, and what it needs

- In `graph`: the paths between other peers (only this machine's path to each is known), the
  revocations this client holds (an accessor of `Client`), the bytes each peer stores in all (a
  field of the member record), and units per segment rather than per file (an accessor of the
  manifest's segments).
- In `events`: changes of reachability nobody asked about; the backend polls nothing itself.
- Reading a given version (`get_file` of a manifest in `core/engine`), so a ranged read skips the
  quorum read of the head and never mixes versions.
