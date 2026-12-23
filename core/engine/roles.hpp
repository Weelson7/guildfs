// the two roles a process plays in a guild (app/setup.hpp): a peer, which stores units and answers
// calls (start_peer), and a client, which reads and writes files (Client). Path records live in the
// client's state directory under local_store, on the keepers under quorum_store. A client's
// certificate grants READ and WRITE; a peer's also STORE_PLAINTEXT, KEEPER and DELETE for keepers,
// and RELAY for relays.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "engine/api.hpp"
#include "guild/guild.hpp"

namespace gfs{

// the file of a peer's data directory or a client's state directory that holds its path records,
// or a client's writer id under quorum_store
inline constexpr std::string_view RECORDS_FILE = "records";

// where a role's transport listens and what it presents: the endpoint fields a role sets
// NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
struct Endpoint{
	KeyPair self;
	Credential credential;
	std::string host = "127.0.0.1";
	uint16_t port = 0;  // 0: any free port
	std::function<Result<void>(const Credential &)> admit = {};
	bool relays = false;
	std::optional<PeerId> relay_via = std::nullopt;
};
// NOLINTEND(readability-redundant-member-init)

// a transport the registry opened, and the port it listens on
struct OpenedTransport{
	std::unique_ptr<ITransport> transport;
	uint16_t port = 0;
};

// the path records on `keepers`, asked over `transport`, placed with `placement`; all three must
// outlive the store. Written under the writer id and counter `state` keeps, signed by `signer`;
// with no state, the store only reads.
struct KeeperRecords{
	ITransport *transport = nullptr;
	const IPlacementStrategy *placement = nullptr;
	Topology keepers{};
	IControlPlaneBackend *state = nullptr;
	Signer signer{};
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	std::vector<PeerId> unreached{};  // keepers taken as down at first (QuorumServices)
};

// IRegistry builds for one role the implementations guildfs.ini names (Architecture §3); the engine
// sees them through it only. It owns the role's trust (root, revocations, clock) and discovery.
// Every implementation must outlive whatever it built; the role owns it.
class IRegistry : public Interface{
public:
	// the root's key, known only in a guild of seed-derived keys; else null
	[[nodiscard]] virtual const KeyPair *root_key() const = 0;
	// whether `key` is a founder, a root of trust that holds every right
	[[nodiscard]] virtual bool founder(const PeerId &key) const = 0;
	[[nodiscard]] virtual WallClock clock() const = 0;

	// the identity backend; `members` are who flat_acl admits, delegation_chain admits whoever the
	// root certified. It reads the role's revocations and clock: the registry must outlive it.
	[[nodiscard]] virtual std::unique_ptr<IIdentityBackend> identity(
		const std::vector<Member> &members) const = 0;
	// what `member` presents to peers, issued by the root of a guild of seed-derived keys: for
	// delegation_chain, a chain from the guild root granting its capabilities in CLIENT_LAYER, valid
	// for CERTIFICATE_LIFETIME from now
	[[nodiscard]] virtual Credential credential_for(const Member &member) const = 0;
	[[nodiscard]] virtual Result<Identity> load_identity(const std::string &path) const = 0;
	// the chain of a founder opened as the root, issued afresh
	[[nodiscard]] virtual Bytes root_chain(const KeyPair &founder) const = 0;

	// reads the revocations in `from` into the role's set and, with `keep`, stores the ones it read
	// there too; a failed store is an error as well, though the set has what was read
	[[nodiscard]] virtual Result<void> read_revocations(IControlPlaneBackend &from,
	                                                    IControlPlaneBackend *keep) = 0;
	// reads the revocations from `control` into the role's set and keeps the set in `state`, so a
	// restart forgets none; with `heal`, puts back any founder's entry the record lost. Returns what
	// failed or was put back, for the log, or empty.
	[[nodiscard]] virtual std::string sync_revocations(IControlPlaneBackend &control,
	                                                   IControlPlaneBackend &state, bool heal) = 0;
	// `issuer`, a founder, revokes `member` from `since_us` on, whoever invited it: stored in
	// `control`, then in the role's set
	[[nodiscard]] virtual Result<void> revoke(IControlPlaneBackend &control, const KeyPair &issuer,
	                                          const PeerId &member, uint64_t since_us) = 0;
	// whether a founder revoked `member`, from whatever time: a peer on its way out
	[[nodiscard]] virtual bool revoked(const PeerId &member) const = 0;
	// `layout` with every revoked peer marked down, so no unit or repair goes to it
	[[nodiscard]] virtual Topology without_revoked(Topology layout) const = 0;

	// the algorithms every role uses; under a cipher that seals, `secret` is CLIENT_LAYER's, and a
	// member without it stores and repairs sealed units but can neither read nor write a file
	[[nodiscard]] virtual Algorithms algorithms(const std::optional<Secret> &secret) const = 0;
	[[nodiscard]] virtual Result<std::unique_ptr<IStorageBackend>> storage(uint64_t capacity_bytes,
	                                                                       const std::string &data) const = 0;
	// a local store in the file `name` of `dir`, made if missing; in memory when `dir` is empty
	[[nodiscard]] virtual Result<std::unique_ptr<IControlPlaneBackend>> store_in(
		const std::string &dir, std::string_view name) const = 0;
	[[nodiscard]] virtual Result<std::unique_ptr<IControlPlaneBackend>> records(
		const KeeperRecords &on) const = 0;
	// a keeper's replica of the path records in `records`, which must outlive it, and whether a
	// frame is one it answers
	[[nodiscard]] virtual Handler replica(const IIdentityBackend &identity,
	                                      IControlPlaneBackend &records) const = 0;
	[[nodiscard]] virtual bool replica_handles(FrameType type) const = 0;
	// the repair pass and purge, with the scan that orders a pass
	[[nodiscard]] virtual std::unique_ptr<IRepair> repair() const = 0;
	// the liveness view of `members` as `self` sees them, probing over `transport`, which must
	// outlive it
	[[nodiscard]] virtual std::unique_ptr<ILiveness> liveness(ITransport &transport, const PeerId &self,
	                                                          std::vector<PeerId> members) const = 0;
	// a transport at `endpoint`, finding peers through the role's discovery
	[[nodiscard]] virtual Result<OpenedTransport> transport(const Endpoint &endpoint) const = 0;

	// where discovery says `peer` listens
	[[nodiscard]] virtual std::vector<PeerAddress> addresses(const PeerId &peer) const = 0;
	// the members announced since; none under the static book alone
	[[nodiscard]] virtual Result<std::vector<Announcement>> members(
		IControlPlaneBackend &control, const IIdentityBackend &identity) const = 0;
	// stores `record`, signed with `key`, as this peer's member record, under rendezvous only
	[[nodiscard]] virtual Result<void> announce(IControlPlaneBackend &control,
	                                            const IIdentityBackend &identity, Announcement record,
	                                            const KeyPair &key) const = 0;
};

// NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
struct FileEntry{
	std::string path;
	uint64_t version = 0;
	std::string kind;           // "file" or "tombstone"
	std::string storage_class;  // "swarm", "archive" or "critical"
	uint64_t size = 0;
	uint64_t versions = 1;   // current versions of the path; more than one is a conflict
	uint64_t untrusted = 0;  // current records dropped as undecodable or unsigned
	bool complete = true;    // read from a quorum of keepers; if not, it may be out of date
	// from ls only: "swarm" for Default files; else "protected" while every holder answers, "at risk"
	// while every segment still has one that does, "unavailable" once one has none (Instructions §8)
	std::string health{};
	std::set<PeerId> holders{};  // from ls only: the peers its manifest names for its units
	// from ls only: for each holder, the plain bytes of the segments it keeps a unit of
	std::map<PeerId, uint64_t> held{};
	// from ls only: each segment's plain bytes and the holders of its units, in file order
	std::vector<std::pair<uint64_t, std::vector<PeerId>>> segments{};
	uint64_t written_us = 0;  // when the writer signed the version, by its clock
};

struct Download{
	uint64_t size = 0;
	bool complete = true;  // read from a quorum of keepers; if not, a newer version may exist
	uint64_t version = 0;  // the version read
	uint64_t file_size = 0;
	uint64_t versions = 1;  // current versions of the path; more than one is a conflict
};

struct Deletion{
	uint64_t version = 0;    // of the tombstone
	uint64_t approvals = 0;  // for a Critical file: distinct approvers so far
	uint64_t required = 0;   // and how many it needs
	bool deleted = false;
};

struct PeerStatus{
	std::string name;
	std::string id;  // the peer's key, in short hex
	std::string address;
	bool keeper = false;
	bool reachable = false;
	std::string via{};     // the relay a call to it goes through now, in short hex; empty: direct
	Measured measured{};   // what this client's router measured of transfers from it
	bool revoked = false;  // a founder revoked it, from whatever time
};
// NOLINTEND(readability-redundant-member-init)

// thread-safe: the backend's connections share one Client. Two puts of one path at once are two
// writers, both versions kept as siblings.
class Client{
public:
	// with its records and writer state in `machine.state`, acting as `machine.user` in a guild of
	// seed-derived keys, else as the member whose identity file is `machine.identity`
	[[nodiscard]] static Result<Client> open(const GuildFile &file, const Machine &machine,
	                                         std::unique_ptr<IRegistry> registry);
	Client(Client &&) noexcept;
	Client &operator=(Client &&) noexcept;
	Client(const Client &) = delete;
	Client &operator=(const Client &) = delete;
	~Client();

	// returns the new version; Archive and Critical units go to keepers only. `read` is asked for
	// `size` bytes one segment at a time, in order.
	[[nodiscard]] Result<uint64_t> put_from(const std::string &storage_class, const std::string &path,
	                                        uint64_t size, FileSource read);
	// the range `what` names, in the client's layer, handed to `write` one segment at a time; a
	// size of 0 reads only which version is current
	[[nodiscard]] Result<Download> read(FileGet what, const FileSink &write);
	// the current version of every file under `prefix` but deleted ones, with its health; each holder
	// is pinged once
	[[nodiscard]] Result<std::vector<FileEntry>> ls(const std::string &prefix);
	// deletes `path`; for a Critical file, records this user's approval and deletes it once enough
	// approvers did
	[[nodiscard]] Result<Deletion> rm(const std::string &path);
	// undoes a deletion while its retention lasts and returns the restored version
	[[nodiscard]] Result<uint64_t> restore(const std::string &path);
	// `from` under `to` with no byte moved, and the new path's version
	[[nodiscard]] Result<uint64_t> rename(const std::string &from, const std::string &to);
	[[nodiscard]] Result<std::vector<FileEntry>> history(const std::string &path);
	// snapshots of every file under `prefix`: taken, restored (how many files changed) or dropped
	// by name
	[[nodiscard]] Result<size_t> snapshot(const std::string &name, const std::string &prefix);
	[[nodiscard]] Result<size_t> restore_snapshot(const std::string &name);
	[[nodiscard]] Result<void> drop_snapshot(const std::string &name);
	[[nodiscard]] Result<std::vector<std::pair<std::string, size_t>>> snapshots();
	// a reader's cache: copies `path` to `peer`, by name or key, which serves it when its recorded
	// holders do not; returns how many segments it copied
	[[nodiscard]] Result<size_t> cache(const std::string &path, const std::string &peer);
	// this founder revokes the peer or user `name` from `at_us` on, now if left out, under
	// quorum_store only (Architecture §6.3). What it signed before stays trusted, so no file is
	// lost; a time ahead retires a peer, which serves reads until then.
	[[nodiscard]] Result<void> revoke(const std::string &name, uint64_t at_us = UINT64_MAX);
	[[nodiscard]] std::vector<PeerStatus> status();
	// whether a founder revoked the member `key`, as this client last read the revocations
	[[nodiscard]] bool revoked(const PeerId &key) const;

	struct Parts;  // defined in client.cpp

private:
	explicit Client(std::unique_ptr<Parts> parts);
	std::unique_ptr<Parts> parts_;
};

// a peer of the guild, serving from start_peer until destroyed
class RunningPeer{
public:
	struct Parts;  // defined in peer.cpp

	explicit RunningPeer(std::unique_ptr<Parts> parts);
	RunningPeer(const RunningPeer &) = delete;
	RunningPeer &operator=(const RunningPeer &) = delete;
	~RunningPeer();

	// the port it listens on: its configured one, or the one the system chose for port 0
	[[nodiscard]] uint16_t port() const;
	// how this peer's liveness view sees `peer`: "alive", "suspected" or "dead"
	[[nodiscard]] std::string liveness(const PeerId &peer) const;

private:
	std::unique_ptr<Parts> parts_;
};

// starts the peer `machine.peer` names, its data in `machine.data`, listening where guild.toml
// says unless `machine` overrides it. With a root key, `machine.peer_identity` must hold the key
// guild.toml names for it.
[[nodiscard]] Result<std::unique_ptr<RunningPeer>> start_peer(const GuildFile &file, const Machine &machine,
                                                              std::unique_ptr<IRegistry> registry);

}  // namespace gfs
