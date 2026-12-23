// what app/ may call of the engine, the orchestration layer: it takes every module through its
// api.hpp, never names an implementation, and hands each one what it needs from the others.
// engine/standard/ implements it.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "chunking/api.hpp"
#include "cipher/api.hpp"
#include "codec/api.hpp"
#include "common/announcement.hpp"
#include "common/clock.hpp"
#include "common/crypto.hpp"
#include "control/api.hpp"
#include "fetch/api.hpp"
#include "guild/guild.hpp"
#include "identity/api.hpp"
#include "liveness/api.hpp"
#include "manifest/manifest.hpp"
#include "placement/api.hpp"
#include "redundancy/api.hpp"
#include "repair/api.hpp"
#include "routing/api.hpp"
#include "storage/api.hpp"
#include "transport/api.hpp"
#include "write/api.hpp"

namespace gfs{

// the algorithms a segment's write and read go through (Architecture §10.1)
struct Services{
	const IChunker *chunker = nullptr;
	const IPlacementStrategy *placement = nullptr;
	ISourceRouter *router = nullptr;
	const IRedundancyScheme *redundancy = nullptr;
	ICodec *codec = nullptr;
	ICipher *cipher = nullptr;
	ITransport *transport = nullptr;
	const IUnitWriter *writer = nullptr;
	const IPieceScheduler *fetch = nullptr;
	bool parallel = false;  // set only over a transport whose call() may run on several threads
	// signs chained writes (forward_chain); without it the writer sends every replica itself
	const Signer *signer = nullptr;
	// this machine's [tuning]
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	Tuning tuning{};
};

// whole files, streamed one segment at a time (Architecture §10.1, §11). Units are stored first and
// the manifest last (§11.2), so a crash leaves the previous version current. "head" holds a path's
// current versions, "version" every version ever written. A manifest not signed by an author holding
// WRITE when it signed is never trusted, nor a Critical deletion short of approvers (§11.3); a read
// then takes the newest trusted version in the history. Stateless.

// chosen per file (Architecture §9): the spec each storage class writes with, and the scheme that
// reads a spec back, or null when none can
struct RedundancyChoice{
	std::function<RedundancySpec(StorageClass)> spec_for;
	std::function<const IRedundancyScheme *(const RedundancySpec &)> scheme_for;
};

// the algorithms every role uses, as the registry built them. Every replication count up to
// MAX_REPLICAS and erasure code up to MAX_ERASURE_UNITS has a scheme, so a file reads back after
// guild.toml changes its class's redundancy.
struct Algorithms{
	std::unique_ptr<IChunker> chunker;
	std::unique_ptr<IPlacementStrategy> placement;
	std::unique_ptr<ISourceRouter> router;
	std::unique_ptr<IUnitWriter> writer;
	std::unique_ptr<IPieceScheduler> fetch;
	// NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
	std::vector<std::unique_ptr<IRedundancyScheme>> replication{};  // [R - 1]: R copies
	// [(k - 1) * MAX_ERASURE_UNITS + m - 1]: k + m units, null past MAX_ERASURE_UNITS
	std::vector<std::unique_ptr<IRedundancyScheme>> erasure{};
	std::array<RedundancySpec, STORAGE_CLASSES> specs{};  // what each class writes
	// NOLINTEND(readability-redundant-member-init)
	std::unique_ptr<ICodec> codec;
	std::unique_ptr<ICipher> cipher;
	Tuning tuning;  // handed on to every Services

	// `parallel` only over a transport whose call() may run on several threads, as tcp_direct's
	[[nodiscard]] Services services(ITransport *transport, StorageClass storage_class,
	                                bool parallel = false) const;
	// the scheme that reads `spec`, or null
	[[nodiscard]] const IRedundancyScheme *scheme_for(const RedundancySpec &spec) const;
	// valid while this object lives where it is
	[[nodiscard]] RedundancyChoice choice() const;
};

struct FileServices{
	Services io;  // io.redundancy is replaced per file by `redundancy`
	RedundancyChoice redundancy;
	IControlPlaneBackend *control = nullptr;
	Signer author;                               // signs this writer's manifests and approvals
	const IIdentityBackend *identity = nullptr;  // judges the chains of authors and approvers
	uint32_t critical_approvals = CRITICAL_APPROVALS;
	WallClock clock;
};

// where a put's bytes come from: the bytes at `offset` that fill `into`, asked one segment at a
// time, so a put holds one segment, not the file, and written where the segment is cut, not copied
using FileSource = std::function<Result<void>(uint64_t offset, std::span<std::byte> into)>;
// where a get's bytes go: each segment in turn, once verified
using FileSink = std::function<Result<void>(ByteView segment)>;

struct FilePut{
	LayerId layer;
	std::string path;
	StorageClass storage_class = StorageClass::swarm;
	uint64_t size = 0;
	FileSource read;
};

[[nodiscard]] Result<Manifest> put_file(const FileServices &s, const Topology &eligible, const FilePut &put);
// what a get read: the version, and whether its record came from a quorum of its keepers; if not,
// a newer version may sit on keepers it could not reach
struct FileRead{
	Manifest manifest;
	bool complete = true;
	size_t versions = 1;  // current versions of the path: more than one is a conflict, the newest read
};

// `size` bytes at `offset` of a path's current version, fewer at its end; or of the version
// given, current or not, while its units last (§11.3)
struct FileGet{
	LayerId layer;
	std::string_view path;
	uint64_t offset = 0;
	uint64_t size = UINT64_MAX;
	uint64_t version = 0;
};

// streams the range to `write`, segment by segment, reading only the pieces that cover it
[[nodiscard]] Result<FileRead> get_file(const FileServices &s, const FileGet &get, const FileSink &write);
struct Removal{
	Manifest tombstone;
	size_t approvals = 0;  // for a Critical file: distinct entitled approvers who signed so far
	bool done = false;     // the tombstone is current: the file is deleted
};

// writes a tombstone; for a Critical file, adds this writer's approval to a pending one, current
// once `critical_approvals` distinct approvers holding APPROVE_CRITICAL_DELETE signed it (§11.3)
[[nodiscard]] Result<Removal> remove_file(const FileServices &services, LayerId layer, std::string_view path);
// brings back the version a tombstone deleted, as a new version, while its retention lasts
[[nodiscard]] Result<Manifest> restore_file(const FileServices &s, LayerId layer, std::string_view path);
// the file at `from` under `to`: its current version committed there with the same units, which
// paths share by content, then `from` deleted, so no byte moves; over a file at `to`, a new version
// of it. A Critical file is not renamed, as deleting it needs approvers.
[[nodiscard]] Result<Manifest> rename_file(const FileServices &services, LayerId layer, std::string_view from,
                                           std::string_view to);
// every version written, oldest first; with `whole`, an error unless every one was read from a quorum
[[nodiscard]] Result<std::vector<Manifest>> file_history(const FileServices &services, LayerId layer,
                                                         std::string_view path, bool whole = false);
// every path under `prefix` with a trusted current version (FileList, repair/api.hpp)
[[nodiscard]] Result<FileList> list_files(const FileServices &s, LayerId layer, std::string_view prefix);

// dynamic holders: copies every segment of `path`'s current version to `peer`, a reader's cache,
// and announces each copy in `holder/<layer>/<unit id>`, which a read tries once the recorded
// holders fail. Returns how many segments it copied.
[[nodiscard]] Result<size_t> cache_file(const FileServices &services, LayerId layer, std::string_view path,
                                        const PeerId &peer);

// snapshots (Architecture §11.5): one record `snapshot/<layer>/<name>` of (path, version) pairs,
// whose versions purge keeps. Wire: a varint count, then each path as a blob and its version as a
// varint; a dropped snapshot is an empty value. Stateless.

using Snapshot = std::map<std::string, uint64_t, std::less<>>;

// records the current version of every file under `prefix` and returns how many; refused if
// `name` is taken or the keepers could not list every path
[[nodiscard]] Result<size_t> take_snapshot(const FileServices &services, LayerId layer,
                                           std::string_view prefix, std::string_view name);
// commits again, as new versions, every version `name` names that is no longer current; returns
// how many
[[nodiscard]] Result<size_t> restore_snapshot(const FileServices &s, LayerId layer, std::string_view name);
[[nodiscard]] Result<void> drop_snapshot(const FileServices &services, LayerId layer, std::string_view name);
// each snapshot of `layer` that names a file: its name and how many files it names
[[nodiscard]] Result<std::vector<std::pair<std::string, size_t>>> list_snapshots(const FileServices &services,
                                                                                 LayerId layer);

// Node answers the shard frames addressed to one peer against its storage, after checking the
// caller's capability: WRITE to store, READ to fetch, DELETE to free (Architecture §12.2). A fetch
// is a unit reference then two u32, first piece and count; a removal's cutoff is u64 microseconds.
// Thread-safe as its storage is: a peer runs fetches together and every other frame alone, behind
// a shared lock.

// the chained puts passing through one peer, `self` (Architecture §11.2). A unit comes in parts:
// each is kept and, once the writer's signature holds, passed on to the next holder by a thread of
// its own, so its sender is answered at once and sends the next while this one travels on, as GFS
// pipelines data. The part that makes the unit whole waits for `store`, which stores the whole
// frame here, and for the next holders: its answer is this holder's chain_ack, then theirs.
// Thread-safe; called outside any lock the node is behind, as it waits for the next holder, and
// `store` takes its own. Stopped, or destroyed, before its transport goes.
struct ChainPut;

class Chains{
public:
	Chains(ITransport &transport, const KeyPair &self) : transport_(&transport), self_(self) {}
	[[nodiscard]] Result<Bytes> part(ByteView payload, const std::function<Result<Bytes>(ByteView)> &store);
	void stop();  // refuses the parts that follow, and waits for those on their way on

private:
	struct Flow;
	[[nodiscard]] std::shared_ptr<Flow> flow_of(const ChainPut &p);
	void pass(Flow &flow, Call next, const Bytes &part) const;

	ITransport *transport_;
	KeyPair self_;
	// a mutex, not a queue: it guards the flows and what arrived of each
	std::mutex mutex_;
	std::map<UnitRef, std::shared_ptr<Flow>> flows_;
	bool stopping_ = false;
};

class Node{
public:
	// `clock` is the wall clock a purge's cutoff is bounded by
	Node(const IIdentityBackend &identity, IStorageBackend &storage,
	     std::function<uint64_t()> clock = wall_us)
		: identity_(&identity), storage_(&storage), clock_(std::move(clock)) {}

	[[nodiscard]] Result<Bytes> handle(const Credential &from, FrameType type, ByteView payload);

private:
	[[nodiscard]] Result<Bytes> put(const Credential &from, ByteView payload);
	[[nodiscard]] Result<Bytes> get(const Credential &from, ByteView payload);
	[[nodiscard]] Result<Bytes> pieces(const Credential &from, ByteView payload);
	[[nodiscard]] Result<Bytes> remove(const Credential &from, ByteView payload);
	[[nodiscard]] Result<Bytes> list(const Credential &from, ByteView payload) const;
	[[nodiscard]] uint64_t cutoff(ByteView payload) const;
	[[nodiscard]] Result<Bytes> chained(const Credential &from, ByteView payload);
	[[nodiscard]] Result<UnitRef> unit_request(const Credential &from, ByteView payload, Capability needed,
	                                           size_t extra = 0) const;

	const IIdentityBackend *identity_;
	IStorageBackend *storage_;
	std::function<uint64_t()> clock_;
};

// what repair is handed of this peer's file layer `files`, which must outlive it (Architecture
// §13.5). `seen` is this peer's state, where purge notes when it first saw each version; null
// trusts the timestamps alone. The peer sets the rest: policy, clock and liveness view.
[[nodiscard]] RepairInputs repair_inputs(const FileServices &files, IControlPlaneBackend *seen,
                                         const PeerId &self);

// `layout` with every dead member marked not alive
[[nodiscard]] Topology without_dead(const ILiveness &liveness, Topology layout);

// the guild as the engine runs it (Architecture §13.3, §13.4): the layouts, keepers and members
// its description gives, and the member records announced since. Stateless.

// the layout the peers of `file` form, all alive; each peer's liveness view marks the ones it
// suspects (Architecture §13.3)
[[nodiscard]] Topology layout_of(const GuildFile &file);

// a hash of the settings every member must share: seed and root, redundancy and its parameters,
// placement, cipher, identity and control
[[nodiscard]] uint64_t settings_of(const GuildConfig &config);

// warns on stderr of each member whose record says it runs other settings than `file`, in a guild
// without a charter, where nothing else checks them; refuses nothing
void warn_unlike(const GuildFile &file, const Result<std::vector<Announcement>> &members);

// the keepers guild.toml marks not reachable with no relay: their path is known only from their
// member records, so until those are read each call to them waits a connect timeout
[[nodiscard]] std::vector<PeerId> hidden_keepers(const GuildFile &file);

// the member record `peer` announces, unsigned: its descriptor, the hash of its settings and the
// addresses guild.toml gives it
[[nodiscard]] Announcement announcement_of(const GuildFile &file, const PeerConfig &peer);

// the layout and keepers of `file` plus every announced member it does not list, so members join
// without a restart (Architecture §13.4). Both carry the epoch of `keepers`, the keepers in use.
struct Layouts{
	Topology peers;
	Topology keepers;
};
[[nodiscard]] Layouts with_members(const GuildFile &file, const Result<std::vector<Announcement>> &members,
                                   const Topology &keepers);

// where each peer of `file` listens
[[nodiscard]] std::map<PeerId, std::vector<PeerAddress>> address_book(const GuildFile &file);

// the peers of `layout` that `file` marks as keepers: where durable units and path records go
// (Architecture §8)
[[nodiscard]] Topology keepers_of(const GuildFile &file, const Topology &layout);

// whether `key` is a path's history record, which keepers keep append only (Architecture §13.2)
[[nodiscard]] bool history_key(ByteView key);

// what the root grants a user: READ and WRITE, and APPROVE_CRITICAL_DELETE to an approver
[[nodiscard]] Member user_member(const GuildFile &file, const UserConfig &user);

// the client, every peer and every user, with what the root grants each
[[nodiscard]] std::vector<Member> members_of(const GuildFile &file);

// `identity`'s answer to whether a credential holds a capability in a layer, for the modules that
// check rights
[[nodiscard]] std::function<Result<void>(const Credential &, LayerId, Capability)> authorizer(
	const IIdentityBackend &identity);

// whether `interval` passed since the last scrub, by the wall clock kept in `state`, so a peer
// restarted more often still scrubs; notes the time if so
[[nodiscard]] bool scrub_due(IControlPlaneBackend &state, uint64_t now_us, std::chrono::seconds interval);

// keeps the charter of `file` in `state`, a role's own store (Architecture 0.1): the first one it
// meets, then only the same one or its successor, which replaces it
[[nodiscard]] Result<void> keep_charter(const GuildFile &file, IControlPlaneBackend &state);

// a keeper's round: stores its sealed charter under `charter` in `control`, unless the record
// holds that one or the next, sealed by a quorum of its founders
[[nodiscard]] Result<void> publish_charter(const GuildFile &file, IControlPlaneBackend &control);

// a member's round: says on stderr, once per version above `told`, that the guild sealed a newer
// charter or one it cannot check, and returns the line or empty. A member adopts a charter at its
// restart; from the round it sees the next one sealed until then, it reads and writes the records
// on that charter's keepers too (`control` takes them as its next layout, §13.4).
std::string watch_charter(const GuildFile &file, IControlPlaneBackend &control, std::atomic<uint64_t> &told);
// what a member whose own certificate was refused for `why` is told to do, where renewing helps
[[nodiscard]] std::string renewal(const Error &why);

// the admission check of an endpoint that serves no calls, such as a client's
[[nodiscard]] Result<void> admit_nobody(const Credential &who);

}  // namespace gfs
