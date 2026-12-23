#include "registry/registry.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chunking/gear/gear.hpp"
#include "cipher/aead/aead.hpp"
#include "codec/raw/raw.hpp"
#include "common/clock.hpp"
#include "common/crypto.hpp"
#include "control/local_store/local_store.hpp"
#include "control/quorum_store/quorum_store.hpp"
#include "control/quorum_store/replica.hpp"
#include "discovery/rendezvous/rendezvous.hpp"
#include "discovery/static_address_book/static_address_book.hpp"
#include "fetch/dynamic/dynamic.hpp"
#include "file/api.hpp"
#include "identity/delegation_chain/delegation_chain.hpp"
#include "identity/delegation_chain/revocations.hpp"
#include "liveness/swim/swim.hpp"
#include "placement/gcrush/gcrush.hpp"
#include "redundancy/erasure/erasure.hpp"
#include "redundancy/replication/replication.hpp"
#include "repair/selective/selective.hpp"
#include "repair/standard/standard.hpp"
#include "routing/por/por.hpp"
#include "storage/local_disk/local_disk.hpp"
#include "transport/tcp_direct/tcp_direct.hpp"
#include "wire/bytes.hpp"
#include "write/chain/chain.hpp"

// what no default of guildfs.ini picks: the baselines kept for comparison. With
// GFS_BASELINES off (the submission) they are only declared, and invalid() refuses their names.
#ifdef GFS_BASELINES
#include "chunking/fixed/fixed.hpp"
#include "cipher/plain/plain.hpp"
#include "codec/lz4/lz4.hpp"
#include "fetch/static/static.hpp"
#include "identity/flat_acl/flat_acl.hpp"
#include "liveness/heartbeat/heartbeat.hpp"
#include "placement/round_robin/round_robin.hpp"
#include "repair/full/full.hpp"
#include "routing/greedy_nearest/greedy_nearest.hpp"
#include "storage/in_memory/in_memory.hpp"
#include "write/direct/direct.hpp"
#else
namespace gfs{
class DirectWriter;
class FixedChunker;
class FlatAcl;
class FullScan;
class GreedyNearest;
class Heartbeat;
class InMemoryStorage;
class Lz4Codec;
class PlainCipher;
class RoundRobin;
class StaticScheduler;
}  // namespace gfs
#endif

namespace gfs{

namespace{

// the baseline B built from `args`; every choice of one goes through here
template <typename I, typename B, typename... Args>
std::unique_ptr<I> baseline([[maybe_unused]] Args &&...args){
#ifdef GFS_BASELINES
	return std::make_unique<B>(std::forward<Args>(args)...);
#else
	return nullptr;
#endif
}

// the implementation named `name`: A if it is `a`, else B
template <typename I, typename A, typename B>
std::unique_ptr<I> one_of(std::string_view name, std::string_view a){
	if (name == a){
		return std::make_unique<A>();
	}
	return baseline<I, B>();
}

constexpr std::string_view WRITER_KEY = "quorum/writer";
constexpr std::string_view COUNTER_KEY = "quorum/counter";

// the salt of this state's writer id, drawn once
Result<Salt> writer_salt(IControlPlaneBackend &state){
	const Bytes key = text_bytes(WRITER_KEY);
	const Result<Versioned> stored = state.get(key);
	GFS_TRY(stored);
	Salt salt{};
	if (!stored.value().siblings.empty()){
		Reader r(stored.value().siblings[0]);
		r.fill(salt);
		return r.at_end() ? Result<Salt>(salt) : Result<Salt>(Error{"the state's writer id is damaged"});
	}
	random_bytes(salt);
	const Result<void> saved =
		state.put(key, ByteView(std::as_bytes(std::span(salt))), stored.value().context);
	return saved.ok() ? Result<Salt>(salt) : Result<Salt>(saved.error());
}

Result<uint64_t> next_counter(IControlPlaneBackend &state){
	const Bytes key = text_bytes(COUNTER_KEY);
	const Result<Versioned> stored = state.get(key);
	GFS_TRY(stored);
	const uint64_t next =
		(stored.value().siblings.empty() ? 0 : Reader(stored.value().siblings[0]).u64()) + 1;
	Bytes value;
	Writer(value).u64(next);
	const Result<void> saved = state.put(key, value, stored.value().context);
	return saved.ok() ? Result<uint64_t>(next) : Result<uint64_t>(saved.error());
}

// QuorumStore services that ask the keepers over `transport`, which must outlive them, and place a
// key as archive data with `placement`; with no writer, a store over them only reads
QuorumServices quorum_reader(ITransport &transport, const IPlacementStrategy &placement){
	return {.call = [&transport](const Call &call) { return transport.call(call); },
	        .place =
	            [&placement](const Topology &layout, const UnitId &seed, uint32_t count){
					return placement.place(
						layout, {.seed = seed, .units = count, .storage_class = StorageClass::archive});
				},
	        .append_only = history_key};
}

constexpr std::string_view REVOCATIONS = "revocations";

// the distinct encoded revocations the siblings of `record` hold, each of REVOCATION_BYTES; they
// always decode, only a signature can be wrong
std::set<Bytes> entries_of(const Versioned &record){
	std::set<Bytes> out;
	for (const Bytes &sibling : record.siblings){
		for (size_t at = 0; at + REVOCATION_BYTES <= sibling.size(); at += REVOCATION_BYTES){
			out.emplace(sibling.begin() + static_cast<std::ptrdiff_t>(at),
			            sibling.begin() + static_cast<std::ptrdiff_t>(at + REVOCATION_BYTES));
		}
	}
	return out;
}

// joins the stored revocations and the added ones into one value that replaces every sibling: one
// grow-only record (Architecture §6.3). Only entries a founder signed are kept, so junk cannot fill it.
Result<void> publish_revocations(IControlPlaneBackend &control, const std::vector<PeerId> &founders,
                                 std::span<const Revocation> added){
	const Bytes key = text_bytes(REVOCATIONS);
	const Result<Versioned> stored = control.get(key);
	GFS_TRY(stored);
	// the set's order makes every keeper join the same entries into the same value
	RevocationSet kept(founders);
	const auto keep = [&](const Revocation &r){
		if (std::ranges::find(founders, r.issuer) != founders.end()){
			(void)kept.add(r);
		}
	};
	std::ranges::for_each(added, keep);
	std::ranges::for_each(entries_of(stored.value()),
	                      [&](const Bytes &entry) { keep(decode_revocation(entry).value()); });
	Bytes joined;
	for (const Revocation &r : kept.entries()){
		std::ranges::copy(encode_revocation(r), std::back_inserter(joined));
	}
	return control.put(key, joined, stored.value().context);
}

// adds every well-signed revocation stored in `control` to `into`, and returns them; anyone with
// WRITE may store an entry, so only the signature makes it count
Result<std::vector<Revocation>> load_revocations(IControlPlaneBackend &control, RevocationSet &into){
	const Result<Versioned> record = control.get(text_bytes(REVOCATIONS));
	GFS_TRY(record);
	std::vector<Revocation> read;
	for (const Bytes &entry : entries_of(record.value())){
		const Revocation r = decode_revocation(entry).value();
		if (into.add(r).ok()){
			read.push_back(r);
		}
	}
	return read;
}

// what rendezvous is handed: the member records in `control`, whose chains `identity` checks
MemberRecords member_records(IControlPlaneBackend &control, const IIdentityBackend &identity){
	return {.read = [&control](ByteView prefix) -> Result<std::vector<Bytes>>{
				const Result<Scan> got = control.scan({.prefix = prefix});
				GFS_TRY(got);
				std::vector<Bytes> values;
				for (const Scanned &at : got.value().records){
					values.insert(values.end(), at.record.siblings.begin(), at.record.siblings.end());
				}
				return values;
			},
	        .write = [&control](ByteView key, ByteView value) -> Result<void>{
				const Result<Versioned> old = control.get(key);
				return old.ok() ? control.put(key, value, old.value().context) : old.error();
			},
	        .authorize = authorizer(identity)};
}

std::unique_ptr<ICipher> make_cipher(const GuildConfig &config, const std::optional<Secret> &secret){
	std::map<LayerId, Secret> secrets;
	if (secret.has_value()){
		secrets.emplace(CLIENT_LAYER, *secret);
	}
	if (config.cipher == "plain"){
		return baseline<ICipher, PlainCipher>();
	}
	const Aead pieces = config.cipher == "aegis" ? Aead::aegis : Aead::xchacha;
	return std::make_unique<AeadCipher>(pieces, std::move(secrets));
}

// every scheme a manifest may name, and the spec each class writes
void add_schemes(const GuildConfig &config, Algorithms &out){
	for (uint32_t r = 1; r <= MAX_REPLICAS; ++r){
		out.replication.push_back(std::make_unique<ReplicationScheme>(r));
	}
	for (uint32_t k = 1; k <= MAX_ERASURE_UNITS; ++k){
		for (uint32_t m = 1; m <= MAX_ERASURE_UNITS; ++m){
			out.erasure.push_back(k + m <= MAX_ERASURE_UNITS ? std::make_unique<ErasureScheme>(k, m)
			                                                 : nullptr);
		}
	}
	const RedundancySpec coded{.kind = RedundancyKind::erasure,
	                           .data_units = static_cast<uint8_t>(config.erasure_data),
	                           .parity_units = static_cast<uint8_t>(config.erasure_parity)};
	for (size_t i = 0; i < STORAGE_CLASSES; ++i){
		const bool durable = i != static_cast<size_t>(StorageClass::swarm);
		out.specs[i] = config.redundancy == "erasure" && durable
		                   ? coded
		                   : RedundancySpec{.data_units = static_cast<uint8_t>(config.replicas[i])};
	}
}

// an approval and a keeper's powers are votes, so they count only from a decider or keeper the
// guild names, or a member could invite the votes it needs (Architecture 0.1)
class NamedVotes final : public IIdentityBackend{
public:
	NamedVotes(std::unique_ptr<IIdentityBackend> chains, std::vector<PeerId> deciders,
	           std::vector<PeerId> keepers)
		: chains_(std::move(chains)), deciders_(std::move(deciders)), keepers_(std::move(keepers)) {}

	[[nodiscard]] Result<void> authorize(const Credential &who, LayerId layer,
	                                     Capability capability) const override{
		const Result<void> named = decides(who, capability);
		return named.ok() ? chains_->authorize(who, layer, capability) : named;
	}
	[[nodiscard]] Result<void> authorize_at(const Credential &who, LayerId layer, Capability capability,
	                                        uint64_t at_us) const override{
		const Result<void> named = decides(who, capability);
		return named.ok() ? chains_->authorize_at(who, layer, capability, at_us) : named;
	}

private:
	[[nodiscard]] Result<void> decides(const Credential &who, Capability capability) const{
		const bool keeps = capability == Capability::keeper || capability == Capability::remove;
		const std::vector<PeerId> &named = keeps ? keepers_ : deciders_;
		if ((!keeps && capability != Capability::approve_critical_delete) ||
		    std::ranges::find(named, who.subject) != named.end()){
			return {};
		}
		return Error{"member " + short_hex(who.subject) + " is not a " + (keeps ? "keeper" : "decider") +
		             " the guild names"};
	}

	std::unique_ptr<IIdentityBackend> chains_;
	std::vector<PeerId> deciders_;
	std::vector<PeerId> keepers_;
};

// the registry of one role: its trust and discovery, and the implementations its config names,
// which passed invalid() (guild/guild.hpp)
class Registry final : public IRegistry{
public:
	// the discovery guildfs.ini names: the guild file's addresses in a StaticAddressBook, alone or
	// under Rendezvous
	explicit Registry(const GuildFile &file)
		: config_(file.config),
		  root_(config_.root ? std::nullopt : std::optional(key_for(config_, Role::root))),
		  root_id_(root_of(config_)),
		  founders_(founders_of(config_)),
		  revocations_(founders_),
		  clock_(config_.clock),
		  book_(std::make_unique<StaticAddressBook>(address_book(file))){
		if (config_.discovery == "rendezvous"){
			auto rendezvous = std::make_unique<Rendezvous>(std::move(book_), CLIENT_LAYER);
			rendezvous_ = rendezvous.get();
			book_ = std::move(rendezvous);
		}
	}

	[[nodiscard]] const KeyPair *root_key() const override{
		return root_.has_value() ? &root_.value() : nullptr;
	}
	[[nodiscard]] bool founder(const PeerId &key) const override{
		return std::ranges::find(founders_, key) != founders_.end();
	}
	[[nodiscard]] WallClock clock() const override { return clock_; }

	[[nodiscard]] std::unique_ptr<IIdentityBackend> identity(
		const std::vector<Member> &members) const override;
	[[nodiscard]] Credential credential_for(const Member &member) const override;
	[[nodiscard]] Result<Identity> load_identity(const std::string &path) const override{
		return gfs::load_identity(path);
	}
	[[nodiscard]] Bytes root_chain(const KeyPair &founder) const override{
		return gfs::root_chain(founder, root_id_, clock_());
	}

	[[nodiscard]] Result<void> read_revocations(IControlPlaneBackend &from,
	                                            IControlPlaneBackend *keep) override;
	[[nodiscard]] std::string sync_revocations(IControlPlaneBackend &control, IControlPlaneBackend &state,
	                                           bool heal) override;
	[[nodiscard]] Result<void> revoke(IControlPlaneBackend &control, const KeyPair &issuer,
	                                  const PeerId &member, uint64_t since_us) override;
	[[nodiscard]] bool revoked(const PeerId &member) const override{
		return std::ranges::any_of(founders_, [&](const PeerId &f){
			return revocations_.since(f, serial_of(f, member)) != NOT_REVOKED;
		});
	}
	[[nodiscard]] Topology without_revoked(Topology layout) const override{
		std::ranges::for_each(layout.peers,
		                      [this](PeerDescriptor &p) { p.alive = p.alive && !revoked(p.id); });
		return layout;
	}

	[[nodiscard]] Algorithms algorithms(const std::optional<Secret> &secret) const override;
	[[nodiscard]] Result<std::unique_ptr<IStorageBackend>> storage(uint64_t capacity_bytes,
	                                                               const std::string &data) const override;
	[[nodiscard]] Result<std::unique_ptr<IControlPlaneBackend>> store_in(
		const std::string &dir, std::string_view name) const override;
	[[nodiscard]] Result<std::unique_ptr<IControlPlaneBackend>> records(
		const KeeperRecords &on) const override;
	[[nodiscard]] Handler replica(const IIdentityBackend &identity,
	                              IControlPlaneBackend &records) const override;
	[[nodiscard]] bool replica_handles(FrameType type) const override { return RecordReplica::handles(type); }
	[[nodiscard]] std::unique_ptr<IRepair> repair() const override{
		if (config_.repair == "full"){
			return std::make_unique<StandardRepair>(baseline<IRepairScan, FullScan>());
		}
		return std::make_unique<StandardRepair>(std::make_unique<SelectiveScan>());
	}
	[[nodiscard]] std::unique_ptr<ILiveness> liveness(ITransport &transport, const PeerId &self,
	                                                  std::vector<PeerId> members) const override{
		const MonoClock now = [] { return std::chrono::steady_clock::now(); };
		CallPeer call = [&transport](const Call &c) { return transport.call(c); };
		if (config_.liveness == "heartbeat"){
			return baseline<ILiveness, Heartbeat>(std::move(call), self, std::move(members), now);
		}
		return std::make_unique<Swim>(std::move(call), self, std::move(members), now);
	}
	[[nodiscard]] Result<OpenedTransport> transport(const Endpoint &endpoint) const override;

	[[nodiscard]] std::vector<PeerAddress> addresses(const PeerId &peer) const override{
		return book_->addresses(peer);
	}
	[[nodiscard]] Result<std::vector<Announcement>> members(IControlPlaneBackend &control,
	                                                        const IIdentityBackend &identity) const override{
		return rendezvous_ != nullptr
		           ? rendezvous_->refresh(member_records(control, identity))
		           : Result<std::vector<Announcement>>(Error{"static_address_book reads no member records"});
	}
	[[nodiscard]] Result<void> announce(IControlPlaneBackend &control, const IIdentityBackend &identity,
	                                    Announcement record, const KeyPair &key) const override{
		return rendezvous_ != nullptr ? Rendezvous::announce(member_records(control, identity),
		                                                     signed_by(std::move(record), key))
		                              : Result<void>{};
	}

private:
	GuildConfig config_;
	// the trust, before anything built from it: the identity backend reads the revocations and the
	// clock, so the registry must outlive it
	std::optional<KeyPair> root_;
	PeerId root_id_;                // the key the guild is named after
	std::vector<PeerId> founders_;  // the roots of trust: the charter's, or the root alone
	RevocationSet revocations_;
	WallClock clock_;
	std::unique_ptr<IPeerDiscovery> book_;  // what the transport asks
	Rendezvous *rendezvous_ = nullptr;      // the same book, under rendezvous
};

std::unique_ptr<IIdentityBackend> Registry::identity(const std::vector<Member> &members) const{
	if (config_.identity == "delegation_chain"){
		const auto approve = static_cast<uint16_t>(Capability::approve_critical_delete);
		const auto keeper = static_cast<uint16_t>(Capability::keeper);
		std::vector<PeerId> deciders = founders_;
		std::vector<PeerId> keepers;
		for (const Member &m : members){
			if ((m.capabilities & approve) != 0){
				deciders.push_back(m.id);
			}
			if ((m.capabilities & keeper) != 0){
				keepers.push_back(m.id);
			}
		}
		return std::make_unique<NamedVotes>(
			std::make_unique<DelegationChain>(GuildRoots{guild_of(root_id_), founders_}, revocations_, clock_,
		                                      config_.tuning.chain_cache_entries),
			std::move(deciders), std::move(keepers));
	}
#ifdef GFS_BASELINES  // its entries are a type of the baseline's own
	std::vector<AclEntry> acl;
	std::ranges::transform(members, std::back_inserter(acl), [](const Member &m){
		return AclEntry{.subject = m.id, .layer = CLIENT_LAYER, .capabilities = m.capabilities};
	});
	return baseline<IIdentityBackend, FlatAcl>(std::move(acl));
#else
	return nullptr;
#endif
}

// the chain is the member's certificate, then the self-signed root; only a guild of seed-derived
// keys issues chains here, any other loads them from identity files
Credential Registry::credential_for(const Member &member) const{
	if (config_.identity != "delegation_chain"){
		return Credential{.subject = member.id, .proof = {}};
	}
	GFS_ASSERT(root_.has_value(), "only a guild of seed-derived keys issues chains at run time");
	return Credential{.subject = member.id,
	                  .proof = member_chain(*root_, member.id, member.capabilities, clock_())};
}

Result<void> Registry::read_revocations(IControlPlaneBackend &from, IControlPlaneBackend *keep){
	const Result<std::vector<Revocation>> read = load_revocations(from, revocations_);
	GFS_TRY(read);
	return keep != nullptr ? publish_revocations(*keep, founders_, read.value()) : Result<void>{};
}

std::string Registry::sync_revocations(IControlPlaneBackend &control, IControlPlaneBackend &state,
                                       bool heal){
	const Result<std::vector<Revocation>> read = load_revocations(control, revocations_);
	const std::vector<Revocation> known = revocations_.entries();
	const Result<void> kept = publish_revocations(state, founders_, known);
	const std::string unkept = kept.ok() ? "" : "revocations: not kept: " + kept.error().message;
	const auto also = [&](const std::string &what){
		return unkept.empty() || what.empty() ? unkept + what : unkept + "; " + what;
	};
	if (!read.ok()){
		return also("revocations: " + read.error().message);
	}
	const auto roots = [&](const std::vector<Revocation> &set){
		return std::ranges::count_if(set, [&](const Revocation &r) { return founder(r.issuer); });
	};
	if (!heal || roots(read.value()) >= roots(known)){
		return also("");
	}
	const Result<void> healed = publish_revocations(control, founders_, known);
	return also(healed.ok() ? "revocations: put back what the record lost"
	                        : "revocations: " + healed.error().message);
}

Result<void> Registry::revoke(IControlPlaneBackend &control, const KeyPair &issuer, const PeerId &member,
                              uint64_t since_us){
	if (!founder(issuer.public_key)){
		return Error{"only a founder revokes"};
	}
	const Revocation revocation = revocation_of(issuer, member, since_us);
	const Result<void> published = publish_revocations(control, founders_, std::span(&revocation, 1));
	return published.ok() ? revocations_.add(revocation) : published;
}

// the router every caller of a role shares: a client's requests, and the units a read or a repair
// fetches at once. They share what it learns, one call at a time.
class SharedRouter final : public ISourceRouter{
public:
	explicit SharedRouter(std::unique_ptr<ISourceRouter> router) : router_(std::move(router)) {}

	[[nodiscard]] Result<PeerId> choose(std::span<const PeerId> candidates, uint64_t bytes) override{
		const std::scoped_lock lock(mutex_);
		return router_->choose(candidates, bytes);
	}
	void route(const PeerId &peer, const std::optional<PeerId> &via) override{
		const std::scoped_lock lock(mutex_);
		router_->route(peer, via);
	}
	void observe(const TransferSample &sample) override{
		const std::scoped_lock lock(mutex_);
		router_->observe(sample);
	}
	[[nodiscard]] Measured measured(const PeerId &peer) const override{
		const std::scoped_lock lock(mutex_);
		return router_->measured(peer);
	}

private:
	// a mutex, not a queue: a caller waits for the router's choice; it guards what the router learnt
	mutable std::mutex mutex_;
	std::unique_ptr<ISourceRouter> router_;
};

Algorithms Registry::algorithms(const std::optional<Secret> &secret) const{
	auto placement = one_of<IPlacementStrategy, Gcrush, RoundRobin>(config_.placement, "gcrush");
	std::unique_ptr<ISourceRouter> router;
	if (config_.routing == "por"){
		router = std::make_unique<Por>(config_.tuning.eta_scale);
	} else{
		router = baseline<ISourceRouter, GreedyNearest>();
	}
	auto chunker = one_of<IChunker, GearChunker, FixedChunker>(config_.chunking, "gear");
	auto writer = one_of<IUnitWriter, ChainWriter, DirectWriter>(config_.write, "chain");
	std::unique_ptr<IPieceScheduler> fetch;
	if (config_.fetch == "dynamic"){
		fetch = std::make_unique<DynamicScheduler>(
			Hedge{.factor = config_.tuning.hedge_factor, .floor = config_.tuning.hedge_floor});
	} else{
		fetch = baseline<IPieceScheduler, StaticScheduler>();
	}
	std::unique_ptr<ICipher> cipher = make_cipher(config_, secret);
	auto codec = one_of<ICodec, RawCodec, Lz4Codec>(config_.codec, "raw");
	Algorithms out{.chunker = std::move(chunker),
	               .placement = std::move(placement),
	               .router = std::make_unique<SharedRouter>(std::move(router)),
	               .writer = std::move(writer),
	               .fetch = std::move(fetch),
	               .codec = std::move(codec),
	               .cipher = std::move(cipher),
	               .tuning = config_.tuning};
	add_schemes(config_, out);
	return out;
}

Result<std::unique_ptr<IStorageBackend>> Registry::storage(uint64_t capacity_bytes,
                                                           const std::string &data) const{
	if (config_.storage == "in_memory"){
		return baseline<IStorageBackend, InMemoryStorage>(capacity_bytes);
	}
	if (data.empty()){
		return Error{"local_disk needs a data directory, guildfs.ini's [machine] data"};
	}
	Result<std::unique_ptr<LocalDisk>> disk = LocalDisk::open(data, capacity_bytes);
	GFS_TRY(disk);
	return std::unique_ptr<IStorageBackend>(std::move(disk).value());
}

// a LocalStore in the file `name` of `dir`, the directory made if missing; in memory when `dir`
// is empty
Result<std::unique_ptr<IControlPlaneBackend>> Registry::store_in(const std::string &dir,
                                                                 std::string_view name) const{
	if (dir.empty()){
		return std::unique_ptr<IControlPlaneBackend>(std::make_unique<LocalStore>());
	}
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);  // a failure shows when the store opens
	Result<std::unique_ptr<LocalStore>> opened = LocalStore::open(std::filesystem::path(dir) / name);
	GFS_TRY(opened);
	return std::unique_ptr<IControlPlaneBackend>(std::move(opened).value());
}

// a QuorumStore over the keepers; with no state it only reads, with one its writer id and counter
// live there, the counter saved before each use (Architecture §13.2). Keepers are asked in
// parallel, so the transport must take calls from several threads.
Result<std::unique_ptr<IControlPlaneBackend>> Registry::records(const KeeperRecords &on) const{
	QuorumServices services = quorum_reader(*on.transport, *on.placement);
	services.unreached = on.unreached;
	// where records live, from what the charter seals alone (keys, owners, regions; equal weights, no
	// host), so every member computes the same replicas for a key (Architecture §13.2)
	Topology layout = on.keepers;
	for (PeerDescriptor &d : layout.peers){
		d.capacity_weight = 1.0;
		d.domains.back() = 0;
	}
	if (on.state != nullptr){
		const Result<Salt> salt = writer_salt(*on.state);
		GFS_TRY(salt);
		services.signer = on.signer.key;
		services.proof = on.signer.proof;
		services.salt = salt.value();
		services.next_counter = [state = on.state] { return next_counter(*state); };
		services.parallel = true;
	}
	services.down_memory = config_.tuning.keeper_down;
	services.parallel_calls = config_.tuning.parallel_calls;
	return std::unique_ptr<IControlPlaneBackend>(
		std::make_unique<QuorumStore>(std::move(services), std::move(layout)));
}

Handler Registry::replica(const IIdentityBackend &identity, IControlPlaneBackend &records) const{
	auto replica = std::make_shared<RecordReplica>(authorizer(identity), records, CLIENT_LAYER, history_key);
	return [replica](const Credential &from, FrameType type, ByteView payload){
		return replica->handle(from, type, payload);
	};
}

// the transport is handed the book's addresses of a peer
Result<OpenedTransport> Registry::transport(const Endpoint &endpoint) const{
	Result<std::unique_ptr<TcpDirect>> opened =
		TcpDirect::open({.self = endpoint.self,
	                     .credential = endpoint.credential,
	                     .host = endpoint.host,
	                     .port = endpoint.port,
	                     .admit = endpoint.admit,
	                     .relays = endpoint.relays,
	                     .relay_via = endpoint.relay_via,
	                     .upgrade_every = config_.tuning.relay_upgrade,
	                     .sessions_per_peer = config_.tuning.sessions_per_peer,
	                     .piece_threads = config_.tuning.piece_threads},
	                    [book = book_.get()](const PeerId &peer) { return book->addresses(peer); });
	GFS_TRY(opened);
	const uint16_t port = opened.value()->port();
	return OpenedTransport{.transport = std::move(opened).value(), .port = port};
}

}  // namespace

std::unique_ptr<IRegistry> make_registry(const GuildFile &file) { return std::make_unique<Registry>(file); }

Result<Client> open_client(const GuildFile &file, const Machine &machine){
	release_freed_buffers();
	return Client::open(file, machine, make_registry(file));
}

Result<std::unique_ptr<RunningPeer>> start_peer(const GuildFile &file, const Machine &machine){
	release_freed_buffers();
	return start_peer(file, machine, make_registry(file));
}

// never over an existing file: that would destroy a root key, and with it the guild
Result<PeerId> init_root(const std::string &file){
	std::error_code ec;
	if (std::filesystem::exists(file, ec) || ec){
		return Error{"init: " + file + " exists; a guild's root is made once"};
	}
	const Identity root = new_root(wall_us());
	const Result<void> saved = save_identity(file, root);
	return saved.ok() ? Result<PeerId>(root.key.public_key) : Error{"init: " + saved.error().message};
}

Result<PeerId> invite_member(const std::string &root_file, const std::string &file, const std::string &role){
	const Result<Identity> root = load_identity(root_file);
	std::error_code ec;
	const Result<Identity> kept =
		(std::filesystem::exists(file, ec) || ec)
			? load_identity(file)
			: Result<Identity>(Identity{.key = new_key(), .chain = {}, .layer_secret = {}});
	const Result<Identity> issued = root.ok() && kept.ok()
	                                    ? invite(root.value(), role, kept.value().key, wall_us())
	                                    : Error{(root.ok() ? kept : root).error().message};
	GFS_TRY(issued.ok() ? save_identity(file, issued.value()) : issued.error());
	return issued.value().key.public_key;
}

}  // namespace gfs
