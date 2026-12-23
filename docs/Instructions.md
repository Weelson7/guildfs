# GuildFS Development Instructions

These rules are strict. A change that breaks a rule is not merged, whatever it adds.

The priorities, in order:

1. **Correct:** a read returns exactly what was durably written, or a clear error, never silently wrong or partial data.
2. **Reliable:** no crash, hang, leak or data race, under any input or any peer failure.
3. **Modular:** every algorithm lives behind its interface; nothing outside a module depends on its internals.
4. **Small:** the least code that meets the spec.
5. **Fast:** only after 1 to 4, and only when measured.

---

## 0. Take what already works

Before designing a mechanism, find the system that already does it in production or in a measured publication, and adopt its design. `Architecture.md` §2 maps every mechanism to its source; keep that table current.

- **A new mechanism needs a reason.** A pull request that introduces a mechanism not in §2 names the systems it considered and why none fits, and records that in `docs/decisions.md`.
- **Cite, then adapt.** Code implementing an adopted design says where it comes from in its header comment (one line: "CRUSH straw2 (Weil et al., SC 2006)"), so a reader can check it against the original.
- **Keep the original's parameters until measured otherwise.** Defaults taken from a source (GFS's 64 MiB, a 15 minute repair delay from Google's availability study, quorums of 2 out of 3) change only with a benchmark or measurement recorded in `docs/decisions.md`.
- **Claims follow the source's conditions.** A guarantee proven under assumptions GuildFS does not meet (known costs, independent failures) is stated as inspiration and measured, never claimed.

## 1. Module boundaries

This is the most-checked rule in review, because the whole point of the architecture is that any module in the `IPlacementStrategy` / `ISourceRouter` / `IRedundancyScheme` / `ICodec` / `IIdentityBackend` / `IControlPlaneBackend` / `IStorageBackend` / `ITransport` / `IPeerDiscovery` / `ICipher` table (`Architecture.md` §3) can be replaced without touching anything else.

- **A module's public surface is its `api.hpp`.** It is the only file at the top of a pluggable module's directory; each implementation lives one level down (`core/placement/round_robin/`). A CI lint (`tools/lint_includes.py`) fails the build on any include that crosses the module graph below.
- **The module graph.** A module never includes another module, or modularity is pointless (the user, 2026-11-24). An `api.hpp` includes only `common/` and the shared formats `wire/` and `manifest/`. An implementation includes its own directory, its own `api.hpp`, and what lies below every module: `common/`, `wire/` and `manifest/` (shared formats) and the OS modules' `api.hpp` (`file/`, `net/`). What a module needs from another, whoever builds it (the registry, `core/registry/`) hands it as small functions whose types the receiving module declares (`QuorumServices::call` and `place`, `RecordReplica::Authorize`, `MemberRecords`, `TcpDirect::Addresses`), each called once per call or record, never per byte. Types two modules both speak live in `common/`, one header per concern (`call.hpp`: `Call`, `FrameType`; `capability.hpp`; `address.hpp`: `PeerAddress`, `PathKind`), as vocabulary, never behaviour. Fixed modules include: `wire/` → `common/`; `manifest/` → `common/`, `wire/`; `engine/` → any fixed module below it and any `api.hpp`. Only `engine/`, the registry and tests include several modules. The engine's public surface is `engine/api.hpp` and `engine/roles.hpp` (the client and peer roles, and `IRegistry`, what a role is built with), alone at the top of `engine/`, with the implementation one level down (`engine/standard/`). The layers talk in one direction: the clients (the `guildfs` command, the TUI) talk to the backend only; the backend, `app/`, talks to the engine and the registry only, and of `core/` includes the engine's two public headers, `registry/registry.hpp`, `guild/`, `charter/`, `common/`, `file/api.hpp` and `net/api.hpp`, nothing else; the registry names implementations and builds each role's `IRegistry` (`open_client`, `start_peer`); the engine orchestrates through interfaces. An OS module (`file/`, `net/`) is an `api.hpp` over what each OS does its own way, with one implementation per OS below it (`posix/`, `windows/`) chosen by the build, never by configuration; it follows the rules of a pluggable module, and only its implementations include a system header (`<unistd.h>`, `<sys/socket.h>`, `<windows.h>`, any C header no whitelisted dependency ships, or `<cerrno>`), so nothing above it depends on one OS. Tests follow the same rule: what they need from the OS is in `tests/support/posix/` and `tests/support/windows/`, and cases only Linux can run are in `*_posix.cpp` files that only the Linux build compiles. CMake mirrors this: each interface is an INTERFACE target and each implementation its own library, which links only its interface and the layers below every module (`gfs_implementation` refuses any other target), and `engine` links interfaces only, so a hidden dependency on another module or on a concrete class also fails at link time.
- **Concrete implementations never include each other.** `gcrush/` and `round_robin/` both implement `placement/api.hpp`; neither includes the other.
- **Only composition roots name concrete classes:** the registry (`core/registry/`), and tests, which build their own fixtures. Every other file obtains an implementation through the interface, injected at construction, never through a global registry looked up ad hoc in business logic.
- **Every interface ships a conformance test suite** (`tests/conformance/test_<module>.cpp`) that is implementation-agnostic and runs against every implementation listed in its `implementations()` table. A new implementation is not done until it is added to that table and passes the existing suite unmodified.
- **Adding an implementation must not require editing another module.** If it does, the interface is wrong and is fixed first, as its own pull request.
- **No leaking implementation types through an interface's methods.** Parameters and return types of an `api.hpp` method are either primitives, or types owned by that same interface header, or types from `common/`.

## 2. Less code

- **Build only what `Architecture.md` specifies.** No speculative features, no "might need later" hooks, no unused parameters or configuration.
- **Line budget.** A configuration's non-test C++ in `core/` stays under **11,000 lines** total. The course's limit for the submission is 7,500; the user set this working ceiling on 2026-11-24 (10,000, then 11,000 that night, so that the charter, selective repair and what clients still miss could go in). A configuration is what one `guildfs.ini` builds on: the code every configuration shares (`common`, `wire`, `manifest`, `engine`, each `api.hpp`) plus one implementation of each module, with the implementation it is built over where it has one (`erasure` over `replication`, `rendezvous` over `static_address_book`, `quorum_store` over `local_store`, `selective` or `full` over `standard`). Two are counted, and each must stay under the limit: the submitted one, which the `[modules]` of `guildfs.ini` at the root names, and the largest any `guildfs.ini` can pick. Baselines kept for comparison are therefore outside the submitted count, but no choice of modules can pass the limit. `app/` has a budget of its own in the table, outside that total, the backend included; `deploy/native/` is glue over `app/` (the backend's `main`, the mount), outside it too. The TUI, the Python package `cli/guildfs/tui/`, stays within its own **2,000 TUI lines**, counted the same way (docstrings are comments). Each module has a budget, summed across its `api.hpp` and all its implementations, but for an OS module, whose `api.hpp` counts with its larger implementation only, since a build compiles one; `tools/check_budget.py` counts code lines, those neither blank nor only a `//` comment, and parses this table. Comments never count, and deleting them is never a way to make room:

  | Module | Budget |
  |---|---|
  | common | 793 |
  | file | 193 |
  | net | 193 |
  | wire | 173 |
  | identity | 717 |
  | manifest | 364 |
  | charter | 238 |
  | placement | 153 |
  | redundancy | 223 |
  | codec | 103 |
  | cipher | 148 |
  | routing | 301 |
  | storage | 366 |
  | control | 1,029 |
  | transport | 1,019 |
  | discovery | 200 |
  | chunking | 65 |
  | liveness | 159 |
  | write | 65 |
  | fetch | 278 |
  | repair | 558 |
  | guild | 234 |
  | registry | 584 |
  | engine | 3,297 |
  | app | 1,407 |

  Exceeding a budget requires deleting code elsewhere or a written justification in the pull request.
- **Delete before adding.** When changing behaviour, remove the old path in the same change. No dead code, no commented-out code, no `#if 0`.
- **A baseline implementation stays deliberately naive.** `RoundRobin` and `GreedyNearest` exist to be simple oracles for comparison, not to be optimised; do not improve them past what §Architecture.md specifies.
- **Functions:** at most 40 lines and at most 4 parameters. Split or introduce a struct otherwise.
- **Dependencies are a whitelist:** zstd, lz4, xxHash, libsodium, doctest (libsodium from P1, for signatures, key exchange and encryption), and OpenMP, the compiler's own (GCC, Clang and MinGW). Python: Typer, Rich, Textual (the TUI), HiGHS (if used for placement-quality LP bounds), matplotlib. Anything else requires an explicit decision recorded in `docs/decisions.md`.

## 3. Language and style

- C++20. GCC 12+ and Clang 15+ must both compile the code.
- Flags: `-Wall -Wextra -Wpedantic -Werror -Wconversion -Wshadow`.
- **Layout.** Tabs for indentation, shown 4 wide, and lines of at most 110 columns. A brace that opens a block follows what it belongs to with no space: `f(){`, `if (x){`, `} else{`, `struct Edge{`. Every `if`, `for` and `while` has braces. A pointer or reference sign binds to the name: `FILE *in`, `const Bytes &data`. `.clang-format` holds the layout and `tools/style.py` runs it and then attaches the braces, which clang-format cannot do: `python -m tools.style` rewrites the sources, `python -m tools.style --check` runs in the full check and in CI. Shell scripts take tabs and `name(){` from the same tool. Python is `ruff format`'s, 110 columns. Formatting is never discussed in review.
- **Names.** snake_case for functions, variables, parameters and files; CamelCase for types; UPPER_CASE for constants; a private member ends in `_`. clang-tidy checks them (`readability-identifier-naming` in `.clang-tidy`), ruff's `N` rules the Python.
- **Comments.** Short, plain and lowercase. One above a function, a type or a constant says what it does or is, in a few words: `// opens the input graph`, `// first pass: counts the edges and the in-degree of every vertex`. Inside a body, a comment only where what happens, or why, is not obvious from the code. One sentence where possible, with no final period; a comment that needs several sentences ends each with a period. It starts with a capital only when its first word is a name (`TcpDirect`, `CRUSH`). No dashes. A file starts with at most 5 lines saying what it holds, where an adopted design comes from, and who owns or locks what. Reasons that take more room are in `docs/Architecture.md` or `docs/decisions.md`, and the comment names the section. Python docstrings follow the same rules; a module's docstring stays where it is the command's help.
- **Forbidden:**
  - raw `new` and `delete`; use values, `std::unique_ptr`, or containers;
  - exceptions; errors are returned as `Result<T>` (defined in `common/`);
  - global mutable state, including singletons — implementations are owned and injected via `app/`;
  - `reinterpret_cast` outside `wire/`;
  - magic numbers: every constant is named in `config.hpp`;
  - `using namespace` in headers;
  - virtual dispatch anywhere except across an `api.hpp` boundary (interfaces are the only place polymorphism is allowed, so it stays legible where modularity actually requires it).
- **Every `Result` is checked.** `Result` is `[[nodiscard]]`.
- **Integer sizes are explicit** on the wire and in offsets: `uint32_t`, `uint64_t`. Never `int` or `long` for sizes or offsets.
- **Names state units:** `capacity_weight`, `lease_ttl_ms`, `size_bytes`.

## 4. Concurrency

- **Single-writer rule.** Every piece of shared state has exactly one writing thread or one writing role (e.g. "the current controller"), documented in a comment at its declaration.
- Cross-peer control-plane state changes only through `IControlPlaneBackend`: records on the keepers, merged by version vectors (Architecture §13.2); no peer changes another's state any other way.
- **Allowed synchronisation primitives:** the bounded queue in `common/` (added with their first user, P3), `std::atomic` for counters, `std::mutex` only where a comment explains why a queue cannot be used.
- **Every wait has a timeout.** No unbounded blocking call anywhere — every peer RPC, lease renewal, and shard fetch has an explicit deadline.
- **Every queue is bounded.** An unbounded queue is a memory leak waiting for a slow consumer.

## 5. Reliability

- **Untrusted input.** Every byte from the network is hostile, including from a fellow guild member whose key may be compromised. `wire/` and `identity/` check every length, offset, signature and timestamp before use; malformed input is dropped and counted, never asserted on.
- **Assertions** (`GFS_ASSERT`) check internal invariants only, stay enabled in release builds, and abort with the file, line and message.
- **Bounded resources.** Memory, file descriptors, threads, and queue sizes all have explicit limits from `config.hpp`.
- **Determinism.** All randomness (GCRUSH's weighted sampling, erasure coding, dataset/topology generators) comes from a seeded generator passed in explicitly. Simulations and tests must be reproducible bit for bit.
- **Erasure coding determinism is a correctness requirement,** because a repaired fragment is regenerated, never diffed against the original. A codec or erasure-matrix change requires re-running the determinism test before merge.
- **Failure is explicit.** Every failure path produces a specific error naming the file, shard, peer, or certificate involved. No silent retries without a limit, no swallowed errors.

## 6. Testing

- **No code without a test.** Every pull request that adds or changes behaviour includes the test that proves it.
- **Required per module:**
  - unit tests for every public function;
  - the interface's conformance suite, for every implementation (§1);
  - property tests for the erasure code and codecs: `decode(encode(x)) == x` over randomised inputs and fragment-loss patterns;
  - a fuzz target for every parser: certificate decoder, manifest decoder, wire frame decoder.
- **Integration tests** bring up a local multi-process guild (several `guildfs` processes over loopback) and check that files round-trip byte-identically, that Critical writes block until placed, and that killing a peer triggers repair.
- **Cluster tests** (P4 onward) run the same integration scenarios across real nodes on the course Slurm cluster.
- **Sim tests** (`tests/sim/`) play whole use cases through the `guildfs` command, as a user would type it, against a guild of `guildfs serve` processes on loopback: torrent-like sharing, GFS-like large files and logs, a decentralised cloud with keys, approvals and revocation, personal backup across devices, a cold archive, churn, full disks, a guild with a charter (three founders who seal it through `guildfs seal`, a keeper retired without losing a file, a charter changed only by a quorum), and the edges of everyday use (odd names and sizes, every keeper restarted in turn and all at once). They name no baseline module, so they also run against the submission's build. They check the tool is usable end to end, not one module; each new kind of use gets a scenario.
- **Flaky tests are bugs.** A test that fails once is investigated immediately, never re-run until green.
- CI runs the full suite under ASan + UBSan, and separately under TSan, on every pull request.
- **Coverage.** `python -m tools.coverage` (gcov, `coverage` preset) must report, over `core/` and `app/`: 100% of lines, every function run, and at least 98% of branches. Not counted: lines holding only a closing brace, branches that exist only for exception unwinding, branches on a line holding a `GFS_ASSERT` (its failing side aborts; `tests/unit/common/test_assert_posix.cpp` checks that it does), and `assert_fail` itself. A line holding a `GFS_TRY` (the early return on a failed `Result`, `common/result.hpp`) is covered only once both its sides ran. An error path that no baseline implementation can trigger is reached with a refusing test double behind the same interface (`tests/support/refusing.hpp`), not left uncovered.

## 7. Performance work

- **Measure first.** No optimisation without a benchmark showing the problem.
- **Every optimisation pull request** includes before-and-after numbers from `bench/` (median of at least 5 runs, same machine) and is rejected if the gain is within noise.
- **Readability wins ties.** If two implementations of the same interface perform within 5%, the simpler one is kept as the default.

## 8. Python CLI

- The CLI contains **no storage, placement, or routing logic**. It parses arguments, talks to the backend over the local interface (`docs/LocalInterface.md`), and renders progress and health state (`Swarm`, `Protected`, `At risk`, `Unavailable`, per the vision document).
- All CLI output uses Rich. Colours carry meaning only: red for at-risk/unavailable, yellow for degraded redundancy, green for protected.
- Every command supports `--json` for machine-readable output, used by the evaluation scripts; with it the CLI needs only the standard library, so it runs where Rich is not installed.
- Type hints everywhere; `mypy --strict` and `ruff` pass in CI.

## 9. Workflow

- **One change per pull request.** One feature, one fix, or one refactor. Never mixed.
- **Pull request size:** at most 400 changed lines, tests excluded. Larger changes are split.
- **Commit messages:** `module: imperative summary` on the first line, then why the change was made. Example: `placement: fail closed when fewer than R domains are eligible`.
- **Main is always green.** A red main branch blocks every other merge until fixed.
- **Every pull request is self-reviewed** against the checklist below before merge (solo project: this replaces peer review, and is not skipped because there is no one else to catch it).

## 10. Documentation

- `Architecture.md` is the source of truth. If code and document disagree, one of them is a bug, and it is fixed in the same pull request.
- Every `api.hpp` begins with a comment of at most 5 lines: what the interface decides, and its invariants (what every implementation must guarantee).
- Comments follow section 3: a few lowercase words above a function saying what it does, and inside a body only what is not obvious. Code that needs a paragraph to explain what it does is rewritten.
- Design decisions that deviate from the architecture, and anything ported from Scavenger, are recorded in `docs/decisions.md` with date, decision, and reason.

## 11. Definition of done

A change is done when **all** of the following hold:

- [ ] It implements exactly what the spec says, and nothing more.
- [ ] It touches only its own module's implementation files and, if needed, that module's `api.hpp`.
- [ ] It has tests, including the interface conformance suite where applicable, and they pass under ASan, UBSan and TSan.
- [ ] No warnings; format, lint, and the include-path linter pass.
- [ ] The module's line budget is respected.
- [ ] Every new wait has a timeout and every new queue has a bound.
- [ ] Every new constant is named in `config.hpp`.
- [ ] Every new error path has a specific message.
- [ ] `python -m tools.coverage` passes.
- [ ] Performance claims include benchmark numbers.
- [ ] `Architecture.md` still matches the code.
