// the peer role (engine/roles.hpp): storage behind a Node, record replicas on keepers, a liveness
// view of the guild, and on keepers of a quorum_store guild a repairer, all served over the
// transport the registry opened
#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "engine/api.hpp"
#include "engine/roles.hpp"

namespace gfs{

namespace{

constexpr std::string_view STATE_FILE = "state";

// the peer's own calls: those to itself go straight to its handler with its own credential, as a
// session with oneself is refused as a reflection; the rest go to the network. Served before any
// call is made, so the handler needs no lock.
class SelfFirst final : public ITransport{
public:
	SelfFirst(ITransport &network, Credential self) : network_(&network), self_(std::move(self)) {}

	[[nodiscard]] Result<Bytes> call(const Call &call) override{
		return call.to == self_.subject ? handler_(self_, call.type, call.payload) : network_->call(call);
	}
	void serve(Handler handler) override{
		handler_ = handler;
		network_->serve(std::move(handler));
	}

private:
	ITransport *network_;
	Credential self_;
	Handler handler_;
};

// whether `ref`, stored with `size` bytes, is whole and matches its id, as a scrub would find it
bool intact(const IStorageBackend &storage, const UnitRef &ref, uint64_t size){
	const Result<Bytes> bytes = storage.read(ref, 0, size);
	return bytes.ok() && bytes.value().size() == size && unit_id(bytes.value()) == ref.id;
}

// tells what a maintenance step could not do on stderr: no caller waits for it
void complain(const PeerId &self, const std::string &what){
	(void)std::fputs(("guildfs peer " + short_hex(self) + ": " + what + "\n").c_str(), stderr);
}

// tells that `step` failed, if it did
void complain(const PeerId &self, const std::string &step, const Result<void> &done){
	if (!done.ok()){
		complain(self, step + ": " + done.error().message);
	}
}

}  // namespace

struct RunningPeer::Parts{
	Parts(const GuildFile &f, Machine m, std::unique_ptr<IRegistry> r)
		: registry(std::move(r)), file(f), machine(std::move(m)), keepers(keepers_of(f, layout_of(f))) {}
	Parts(const Parts &) = delete;
	Parts &operator=(const Parts &) = delete;
	~Parts(){
		{
			const std::scoped_lock lock(stop_mutex);
			stopping = true;
		}
		stop.notify_all();
		if (maintenance.joinable()){
			maintenance.join();
		}
		if (chains){
			chains->stop();  // its threads call the transport
		}
		algorithms.fetch.reset();  // joins the losers of hedged reads while their transport lives
	}

	Result<void> start(const PeerConfig &config);
	[[nodiscard]] Result<Identity> own_identity(const PeerConfig &config) const;
	Result<void> keep_records(const PeerConfig &config);
	Result<void> open_transport(const PeerConfig &config);
	Result<void> place_self(const PeerConfig &config, const Credential &credential);
	[[nodiscard]] Endpoint endpoint_of(const PeerConfig &config, const Credential &credential,
	                                   const std::function<Result<void>(const Credential &)> &admit) const;
	Result<void> open_quorum();
	void maintain(const KeyPair &self, const Credential &credential);
	void scan(const RepairInputs &repair, bool repairs);
	void scrub(const PeerId &self);
	[[nodiscard]] Result<void> own_certificate_holds(const Credential &own, bool keeper) const;
	[[nodiscard]] RepairInputs repair_inputs(const FileServices &files, const PeerId &self);
	[[nodiscard]] Result<Bytes> dispatch(const Credential &from, FrameType type, ByteView payload) const;

	// first: what the members below were built with, destroyed last
	std::unique_ptr<IRegistry> registry;
	GuildFile file;
	Machine machine;  // its data, identity file and where it listens
	Topology keepers;
	Algorithms algorithms;
	std::unique_ptr<IIdentityBackend> identity;
	// a shared mutex, not a queue: the dispatchers and the maintenance thread reach the node and
	// the replica; fetches share it, every other call holds it alone for one handler, which makes no
	// call of its own. Declared before the transport, whose destructor still runs queued calls.
	mutable std::shared_mutex handlers_mutex;
	std::unique_ptr<IStorageBackend> storage;
	std::set<UnitRef> damaged;  // units that failed the last scrub; under handlers_mutex
	uint64_t damage = 0;        // scrubs whose damaged units were not the last one's; same lock
	std::unique_ptr<Node> node;
	std::unique_ptr<IControlPlaneBackend> records;  // a keeper's replicas of path records
	Handler replica;
	// on disk on every peer: when it last scrubbed, the revocations it read, and when it first saw
	// each version a purge counts a retention from
	std::unique_ptr<IControlPlaneBackend> state;
	// what maintenance reads revocations and repairs through
	std::unique_ptr<IControlPlaneBackend> quorum;
	std::unique_ptr<ILiveness> liveness;
	std::unique_ptr<IRepair> repairer;     // the repair pass and purge
	std::unique_ptr<SelfFirst> own_calls;  // what liveness and repair call through
	KeyPair own_key;                       // this peer's key and chain, set before the transport serves
	Bytes own_proof;
	Announcement own_record;                // what it announces each scan, unsigned and undated
	std::atomic<uint64_t> charter_told{0};  // the newest charter the keepers' record told of
	std::optional<PeerId> relay_via;        // the relay guild.toml names, or the one it picked
	std::unique_ptr<Chains> chains;         // the chained puts passing through, made with the transport
	std::unique_ptr<ITransport> transport;  // its threads call into the members above
	uint16_t port = 0;                      // where the transport listens
	// a mutex and condition variable, not a queue: only the stop flag is shared, and the
	// maintenance thread waits on it between rounds
	std::mutex stop_mutex;
	std::condition_variable stop;
	bool stopping = false;
	std::thread maintenance;  // last: joined first
};

// every peer keeps its state in `<data>/state`, the charter it accepted included; a keeper of a
// quorum_store guild also keeps record replicas in `<data>/records`
Result<void> RunningPeer::Parts::keep_records(const PeerConfig &config){
	const bool keeps = file.config.control == "quorum_store" && config.keeper;
	Result<std::unique_ptr<IControlPlaneBackend>> kept = registry->store_in(machine.data, STATE_FILE);
	Result<std::unique_ptr<IControlPlaneBackend>> opened =
		keeps ? registry->store_in(machine.data, RECORDS_FILE) : std::unique_ptr<IControlPlaneBackend>();
	if (const Error *e = first_error(kept, opened)){
		return Error{e->message +
		             "; if the file is damaged, move it and its .log away and start again: a "
		             "keeper's records and a peer's state are read again from the other keepers"};
	}
	state = std::move(kept).value();
	records = std::move(opened).value();
	replica = keeps ? registry->replica(*identity, *records) : Handler{};
	return keep_charter(file, *state);
}

// the peer's key and chain: derived from the seed, or loaded from its identity file in a guild
// with a root key, which must hold the key guild.toml names for this peer
Result<Identity> RunningPeer::Parts::own_identity(const PeerConfig &config) const{
	if (!file.config.root){
		const KeyPair self = key_for(file.config, Role::peer, config.name);
		const Member member{.id = self.public_key,
		                    .capabilities = peer_capabilities(config.keeper, config.relays)};
		return Identity{.key = self, .chain = registry->credential_for(member).proof, .layer_secret = {}};
	}
	const std::string &path = machine.peer_identity;
	Result<Identity> me = path.empty() ? Result<Identity>(Error{"a guild with a root key needs --identity"})
	                                   : registry->load_identity(path);
	if (me.ok() && config.key != me.value().key.public_key){
		return Error{path + " holds key " + short_hex(me.value().key.public_key) +
		             ", not the one guild.toml names for this peer"};
	}
	return me;
}

// where `config` listens, or where guildfs.ini says, as `credential`, admitting only holders of
// READ from the guild root, relaying or relayed
Endpoint RunningPeer::Parts::endpoint_of(const PeerConfig &config, const Credential &credential,
                                         const std::function<Result<void>(const Credential &)> &admit) const{
	return {.self = own_key,
	        .credential = credential,
	        .host = machine.listen_host.empty() ? config.host : machine.listen_host,
	        .port = machine.listen_port == 0 ? config.port : machine.listen_port,
	        .admit = admit,
	        .relays = config.relays,
	        .relay_via = relay_via};
}

// sets what this peer announces and the relay it is reached through: the one guild.toml names,
// else for an unreachable peer the first member in key order granted RELAY that announces a direct
// address and answers a ping (Architecture §12.4)
Result<void> RunningPeer::Parts::place_self(const PeerConfig &config, const Credential &credential){
	own_record = announcement_of(file, config);
	own_record.proof = own_proof;
	const auto named = std::ranges::find(file.peers, config.relay, &PeerConfig::name);
	relay_via = named != file.peers.end() ? std::optional(peer_id(file, *named)) : std::nullopt;
	if (!config.relay.empty() || config.reachable){
		return {};
	}
	Result<OpenedTransport> probe =
		registry->transport({.self = own_key, .credential = credential, .admit = admit_nobody});
	GFS_TRY(probe);
	// it only reads, so it needs no writer id; and it asks only the keepers guild.toml says answer
	// directly: the others are behind NATs like this peer, and each would cost a connect timeout
	Topology open = keepers;
	std::erase_if(open.peers, [&](const PeerDescriptor &d){
		const auto id = [&](const PeerConfig &p) { return peer_id(file, p); };
		return !std::ranges::find(file.peers, d.id, id)->reachable;
	});
	const Result<std::unique_ptr<IControlPlaneBackend>> listed =
		registry->records({.transport = probe.value().transport.get(),
	                       .placement = algorithms.placement.get(),
	                       .keepers = open});
	const Result<std::vector<Announcement>> members =
		listed.ok() ? registry->members(*listed.value(), *identity) : listed.error();
	for (const Announcement &a : members.ok() ? members.value() : std::vector<Announcement>{}){
		const auto direct = std::ranges::find(a.addresses, PathKind::direct, &PeerAddress::kind);
		const Call ping{.to = a.id, .type = FrameType::ping, .payload = {}, .timeout = PING_TIMEOUT};
		if (direct != a.addresses.end() &&
		    identity->authorize({.subject = a.id, .proof = a.proof}, CLIENT_LAYER, Capability::relay).ok() &&
		    probe.value().transport->call(ping).ok()){
			relay_via = a.id;
			own_record.addresses.insert(
				own_record.addresses.begin(),
				{.kind = PathKind::relayed, .host = direct->host, .port = direct->port, .relay = a.id});
			return {};
		}
	}
	return Error{"cannot pick a relay: no member that relays answers" +
	             (members.ok() ? std::string() : ": " + members.error().message)};
}

Result<void> RunningPeer::Parts::open_transport(const PeerConfig &config){
	const Result<Identity> me = own_identity(config);
	GFS_TRY(me);
	const KeyPair self = me.value().key;
	own_key = self;
	own_proof = me.value().chain;
	const auto admit = [backend = identity.get()](const Credential &who){
		return backend->authorize(who, CLIENT_LAYER, Capability::read);
	};
	const Credential credential{.subject = self.public_key, .proof = me.value().chain};
	const Result<void> own = own_certificate_holds(credential, config.keeper);
	const Result<void> placed = own.ok() ? place_self(config, credential) : own;
	Result<OpenedTransport> opened =
		placed.ok() ? registry->transport(endpoint_of(config, credential, admit)) : placed.error();
	GFS_TRY(opened);
	port = opened.value().port;
	transport = std::move(opened).value().transport;
	chains = std::make_unique<Chains>(*transport, own_key);
	own_calls = std::make_unique<SelfFirst>(*transport, credential);
	GFS_TRY(open_quorum());
	std::vector<PeerId> members(file.peers.size());
	std::ranges::transform(file.peers, members.begin(),
	                       [&](const PeerConfig &p) { return peer_id(file, p); });
	liveness = registry->liveness(*own_calls, self.public_key, std::move(members));
	own_calls->serve([this](const Credential &from, FrameType type, ByteView payload){
		return dispatch(from, type, payload);
	});
	maintenance = std::thread([this, self, credential] { maintain(self, credential); });
	return {};
}

// a chain that expired, or grants less than guild.toml says, would only show as refusals later
Result<void> RunningPeer::Parts::own_certificate_holds(const Credential &own, bool keeper) const{
	const Result<void> holds =
		identity->authorize(own, CLIENT_LAYER, keeper ? Capability::keeper : Capability::store_plaintext);
	return holds.ok() ? Result<void>{}
	                  : Error{"its own certificate is refused (" + holds.error().message + ")" +
	                          renewal(holds.error())};
}

Result<Bytes> RunningPeer::Parts::dispatch(const Credential &from, FrameType type, ByteView payload) const{
	if (type == FrameType::probe_request){
		return liveness->handle(type, payload);
	}
	if (type == FrameType::shard_get || type == FrameType::shard_pieces || type == FrameType::shard_list){
		const std::shared_lock lock(handlers_mutex);
		return node->handle(from, type, payload);
	}
	if (type == FrameType::shard_put_chain){
		return chains->part(payload, [&](ByteView frame){
			const std::scoped_lock lock(handlers_mutex);
			return node->handle(from, type, frame);
		});
	}
	const std::scoped_lock lock(handlers_mutex);
	return replica && registry->replica_handles(type) ? replica(from, type, payload)
	                                                  : node->handle(from, type, payload);
}

// opens the path records of a quorum_store guild, read by every peer, written by keepers' repairs.
// The other keepers behind a NAT are taken as down at first, as none has announced its relay yet.
Result<void> RunningPeer::Parts::open_quorum(){
	if (file.config.control != "quorum_store"){
		return {};
	}
	std::vector<PeerId> others = hidden_keepers(file);
	std::erase(others, own_key.public_key);
	Result<std::unique_ptr<IControlPlaneBackend>> writer =
		registry->records({.transport = own_calls.get(),
	                       .placement = algorithms.placement.get(),
	                       .keepers = keepers,
	                       .state = state.get(),
	                       .signer = {.key = &own_key, .proof = own_proof},
	                       .unreached = std::move(others)});
	GFS_TRY(writer);
	quorum = std::move(writer).value();
	(void)registry->read_revocations(*state, nullptr);  // those kept before a restart
	return {};
}

// reads back every unit outside the handlers' lock, as a check only reads and a put renames a
// whole unit into place. A damaged unit stays: readers skip it, and the next repair pass rewrites
// its segment from the other holders.
void RunningPeer::Parts::scrub(const PeerId &self){
	const Result<std::vector<UnitRef>> bad = storage->scrub();
	if (!bad.ok()){
		complain(self, "scrub: " + bad.error().message);
		return;
	}
	const std::scoped_lock lock(handlers_mutex);
	std::set<UnitRef> found(bad.value().begin(), bad.value().end());
	damage += found != damaged ? 1 : 0;
	damaged = std::move(found);
	if (!damaged.empty()){
		complain(self, "scrub: " + std::to_string(damaged.size()) +
		                   " damaged units; repair rewrites their segments");
	}
}

// announces this peer, learns the members announced since, the revocations and whether a newer
// charter was sealed; then a keeper publishes its charter, repairs and purges. What fails is told
// and tried again at the next scan.
void RunningPeer::Parts::scan(const RepairInputs &repair, bool repairs){
	Announcement now = own_record;
	now.timestamp_us = registry->clock()();
	complain(repair.self, "announce", registry->announce(*quorum, *identity, std::move(now), own_key));
	warn_unlike(file, registry->members(*quorum, *identity));
	const std::string synced = registry->sync_revocations(*quorum, *state, repairs);
	if (!synced.empty()){
		complain(repair.self, synced);
	}
	complain(repair.self, "charter", repairs ? publish_charter(file, *quorum) : Result<void>{});
	(void)watch_charter(file, *quorum, charter_told);
	for (const auto step : {&IRepair::repair, &IRepair::purge}){
		const Topology live = registry->without_revoked(without_dead(*liveness, keepers));
		const Result<RepairReport> done =
			repairs ? (repairer.get()->*step)(repair, live, CLIENT_LAYER) : RepairReport{};
		for (const std::string &e : done.ok() ? done.value().errors : std::vector{done.error().message}){
			complain(repair.self, e);
		}
	}
}

// what a keeper's repair and purge run with: its file layer, its liveness view, its state, and
// which of its own units are damaged (its last scrub found them) or missing
RepairInputs RunningPeer::Parts::repair_inputs(const FileServices &files, const PeerId &self){
	RepairInputs in = gfs::repair_inputs(files, state.get(), self);
	in.policy = {.archive_delay = file.config.repair_delay_archive,
	             .critical_delay = file.config.repair_delay_critical,
	             .audit_odds = file.config.tuning.audit_odds,
	             .full_scan_every = file.config.tuning.full_scan_every};
	in.clock = [] { return std::chrono::steady_clock::now(); };
	in.stopped = [this]{
		const std::scoped_lock lock(stop_mutex);
		return stopping;
	};
	// a revoked holder's units are stored again at once, whether it still answers or not
	in.suspected_since = [this, view = liveness.get()](const PeerId &p){
		return registry->revoked(p) ? std::optional(OVERDUE) : view->suspected_since(p);
	};
	in.damage = [this]{
		const std::shared_lock held(handlers_mutex);
		return damage;
	};
	// every peer the guild names or that announced itself: any may hold a Default unit or a copy
	in.holders = [this] { return with_members(file, registry->members(*quorum, *identity), keepers).peers; };
	in.damaged = [this](const UnitRef &ref){
		// a unit the store no longer lists is gone too: a keeper whose disk was lost comes back
		// empty, and no scrub finds what is not there
		const std::scoped_lock held(handlers_mutex);
		const Result<UnitPieces> pieces = storage->pieces(ref);
		return !pieces.ok() || (damaged.contains(ref) && !intact(*storage, ref, pieces.value().size));
	};
	return in;
}

// one liveness round per GOSSIP_HEARTBEAT and, in a quorum_store guild, a scan at the first round
// then one per repair_scan; revocations are read every round until read once, so a peer that
// started before the keepers serves no revoked member
void RunningPeer::Parts::maintain(const KeyPair &self, const Credential &credential){
	const GuildConfig &c = file.config;
	const bool repairs = replica != nullptr;
	bool revocations_read = false;  // set once, by the first read that succeeds
	const FileServices files{.io = algorithms.services(own_calls.get(), StorageClass::swarm, true),
	                         .redundancy = algorithms.choice(),
	                         .control = quorum.get(),
	                         .author = {.key = &self, .proof = credential.proof},
	                         .identity = identity.get(),
	                         .critical_approvals = c.critical_approvals,
	                         .clock = registry->clock()};
	const RepairInputs repair = repair_inputs(files, self.public_key);
	auto next_scan = std::chrono::steady_clock::now();

	std::unique_lock lock(stop_mutex);
	while (!stop.wait_for(lock, c.tuning.heartbeat, [this] { return stopping; })){
		lock.unlock();
		if (!revocations_read && quorum){
			revocations_read = registry->read_revocations(*quorum, nullptr).ok();
		}
		liveness->round();
		if (quorum && std::chrono::steady_clock::now() >= next_scan){
			scan(repair, repairs);
			next_scan = std::chrono::steady_clock::now() + c.repair_scan;
		}
		if (scrub_due(*state, registry->clock()(), c.scrub_interval)){
			scrub(self.public_key);
		}
		lock.lock();
	}
}

Result<void> RunningPeer::Parts::start(const PeerConfig &config){
	algorithms = registry->algorithms({});
	identity = registry->identity(members_of(file));
	repairer = registry->repair();
	Result<std::unique_ptr<IStorageBackend>> made_storage =
		registry->storage(config.capacity_bytes, machine.data);
	GFS_TRY(made_storage);
	storage = std::move(made_storage).value();
	node = std::make_unique<Node>(*identity, *storage, registry->clock());
	const Result<void> kept = keep_records(config);
	return kept.ok() ? open_transport(config) : kept;
}

RunningPeer::RunningPeer(std::unique_ptr<Parts> parts) : parts_(std::move(parts)) {}
RunningPeer::~RunningPeer() = default;

uint16_t RunningPeer::port() const { return parts_->port; }

std::string RunningPeer::liveness(const PeerId &peer) const{
	const ILiveness &view = *parts_->liveness;
	if (view.dead(peer)){
		return "dead";
	}
	return view.suspected_since(peer) ? "suspected" : "alive";
}

Result<std::unique_ptr<RunningPeer>> start_peer(const GuildFile &file, const Machine &machine,
                                                std::unique_ptr<IRegistry> registry){
	if (const std::optional<std::string> why = invalid(file.config, joins(file))){
		return Error{*why};
	}
	const auto it = std::ranges::find(file.peers, machine.peer, &PeerConfig::name);
	if (it == file.peers.end()){
		return Error{"guild.toml has no peer named '" + machine.peer + "'"};
	}
	auto parts = std::make_unique<RunningPeer::Parts>(file, machine, std::move(registry));
	const Result<void> started = parts->start(*it);
	if (!started.ok()){
		return Error{"peer '" + machine.peer + "': " + started.error().message};
	}
	return std::make_unique<RunningPeer>(std::move(parts));
}

}  // namespace gfs
