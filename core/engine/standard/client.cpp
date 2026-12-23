#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <utility>
#include <vector>

#include "common/parallel.hpp"
#include "engine/api.hpp"
#include "engine/roles.hpp"
#include "engine/standard/versions.hpp"

namespace gfs{

namespace{

FileEntry entry_of(const Manifest &m){
	uint64_t size = 0;
	std::ranges::for_each(m.segments, [&size](const SegmentRecord &s) { size += s.plain_bytes; });
	return FileEntry{.path = m.path,
	                 .version = m.version,
	                 .kind = m.kind == ManifestKind::file ? "file" : "tombstone",
	                 .storage_class = std::string(name_of(m.storage_class)),
	                 .size = size,
	                 .written_us = m.timestamp_us};
}

// pings `peers` on up to `width` threads at a time, so a caller waits one PING_TIMEOUT per batch
// of peers that are down, not one each; each thread writes only its own peer's answer
std::map<PeerId, bool> ping_all(ITransport &transport, const std::set<PeerId> &peers,
                                size_t width = MAX_PARALLEL_CALLS){
	const std::vector<PeerId> each(peers.begin(), peers.end());
	std::vector<uint8_t> answered(each.size(), 0);
	for_each_parallel(each.size(), width, [&](size_t i){
		const Call ping{.to = each[i], .type = FrameType::ping, .payload = {}, .timeout = PING_TIMEOUT};
		answered[i] = transport.call(ping).ok() ? 1 : 0;
	});
	std::map<PeerId, bool> out;
	for (size_t i = 0; i < each.size(); ++i){
		out.emplace(each[i], answered[i] != 0);
	}
	return out;
}

// whether each holder of `m`'s units answers
std::string health_of(const Manifest &m, const std::function<bool(const PeerId &)> &answers){
	if (m.storage_class == StorageClass::swarm){
		return "swarm";
	}
	bool all = true;
	for (const SegmentRecord &s : m.segments){
		const auto live = std::ranges::count_if(s.holders, answers);
		if (live == 0){
			return "unavailable";
		}
		all = all && static_cast<size_t>(live) == s.holders.size();
	}
	return all ? "protected" : "at risk";
}

// what is wrong with how the member was named: --as and --identity each fit one kind of guild
std::string naming_error(bool rooted, bool user_given){
	if (!rooted){
		return "--identity is for a guild whose [guild] names a root";
	}
	return user_given ? "a guild with a root key takes --identity, not --as"
	                  : "a guild with a root key needs --identity FILE, the member's identity file "
	                    "(guildfs invite)";
}

// the key of the peer or user `name` names in guild.toml, or `name` read as a key
Result<PeerId> key_named(const GuildFile &file, const std::string &name){
	const auto peer = std::ranges::find(file.peers, name, &PeerConfig::name);
	const auto user = std::ranges::find(file.users, name, &UserConfig::name);
	if (peer != file.peers.end()){
		return peer_id(file, *peer);
	}
	const Result<PeerId> key = user != file.users.end() ? user_member(file, *user).id : parse_key(name);
	return key.ok() ? key
	                : Result<PeerId>(Error{"guild.toml has no peer or user named '" + name +
	                                       "', and it is no key of 64 hex digits"});
}

}  // namespace

struct Client::Parts{
	Parts(GuildFile f, std::unique_ptr<IRegistry> r)
		: registry(std::move(r)),
		  file(std::move(f)),
		  layout(std::make_shared<const Topology>(layout_of(file))),
		  keepers(keepers_of(file, *layout)),
		  self(key_for(file.config, Role::client)),
		  member{.id = self.public_key, .capabilities = CLIENT_CAPABILITIES} {}

	[[nodiscard]] IControlPlaneBackend &control() const{
		return quorum ? static_cast<IControlPlaneBackend &>(*quorum) : *state;
	}

	// the services of every file operation; first, and again each repair_scan, it reads the
	// revocations so manifests are judged against them (Architecture §6.3), keeping them in the state
	// directory for when the keepers are out of reach
	[[nodiscard]] FileServices files(){
		const auto now = std::chrono::steady_clock::now();
		const bool due = now >= revocations_due.load();
		const Result<void> read =
			due ? registry->read_revocations(control(), quorum ? state.get() : nullptr) : Result<void>{};
		if (due && read.ok()){
			revocations_due = now + file.config.repair_scan;
		}
		if (quorum && now >= members_due.load()){
			read_members(now);
		}
		FileServices out{.io = algorithms.services(transport.get(), StorageClass::swarm, true),
		                 .redundancy = algorithms.choice(),
		                 .control = &control(),
		                 .author = {.key = &self, .proof = credential.proof},
		                 .identity = identity.get(),
		                 .critical_approvals = file.config.critical_approvals,
		                 .clock = registry->clock()};
		return out;
	}

	// the layout as the member records last said; a caller keeps the one it took while another
	// reads the records again
	[[nodiscard]] std::shared_ptr<const Topology> members() const{
		const std::scoped_lock lock(layout_mutex);
		return layout;
	}

	// reads the member records into a new layout, so peers that joined or got a relay are found,
	// and checks for a newer charter; on a failed read it keeps the last layout
	void read_members(std::chrono::steady_clock::time_point now){
		members_due = now + file.config.repair_scan;
		const Result<std::vector<Announcement>> read = registry->members(*quorum, *identity);
		warn_unlike(file, read);
		(void)watch_charter(file, *quorum, charter_told);
		if (read.ok()){
			auto next = std::make_shared<const Topology>(with_members(file, read, keepers).peers);
			const std::scoped_lock lock(layout_mutex);
			layout = std::move(next);
		}
	}

	// shared by every caller: what open sets is only read after, but for the layout; the stores,
	// the router and the revocations take locks of their own. First, so it is destroyed last.
	std::unique_ptr<IRegistry> registry;
	GuildFile file;
	// a mutex around a shared pointer, not a lock held while reading: the layout is swapped whole,
	// and a put goes on with the one it took
	mutable std::mutex layout_mutex;
	std::shared_ptr<const Topology> layout;  // under layout_mutex
	Topology keepers;
	KeyPair self;
	Member member;                               // what the root grants this client or user
	Credential credential;                       // what it presents to peers and in manifests
	std::optional<Secret> secret;                // CLIENT_LAYER's, if this member reads it
	std::unique_ptr<IIdentityBackend> identity;  // judges the chains in manifests
	// before the algorithms, so it outlives the fetch scheduler, which joins the losers of hedged
	// reads still calling through it
	std::unique_ptr<ITransport> transport;
	Algorithms algorithms;
	// the path records under local_store, else the writer's
	std::unique_ptr<IControlPlaneBackend> state;
	std::unique_ptr<IControlPlaneBackend> quorum;  // under quorum_store
	// the next read of the revocations, and of the member records; any caller sets them
	std::atomic<std::chrono::steady_clock::time_point> revocations_due;
	std::atomic<std::chrono::steady_clock::time_point> members_due;
	std::atomic<uint64_t> charter_told{0};  // the newest charter the keepers' record told of

	Result<void> open_quorum();
	Result<void> use_identity(const std::string &path);
	Result<void> ready(bool quorum_store);
	// parts for the member `user` or `identity` names (Client::open)
	static Result<std::unique_ptr<Parts>> as(const GuildFile &file, const std::string &user,
	                                         const std::string &identity,
	                                         std::unique_ptr<IRegistry> registry);
};

// a member of guild.toml, or the root, whose key and chain the identity file holds
Result<void> Client::Parts::use_identity(const std::string &path){
	const Result<Identity> me = registry->load_identity(path);
	GFS_TRY(me);
	const std::vector<Member> members = members_of(file);
	const auto known = std::ranges::find(members, me.value().key.public_key, &Member::id);
	const bool root = registry->founder(me.value().key.public_key);  // a founder holds every right
	if (known == members.end() && !root){
		return Error{path + ": key " + hex_of(me.value().key.public_key) +
		             " is no member of guild.toml; add it as a [[user]] key"};
	}
	self = me.value().key;
	secret = me.value().layer_secret;
	member = root ? Member{.id = self.public_key, .capabilities = UINT16_MAX} : *known;
	// the root's chain is its own certificate, issued afresh, so it never expires
	credential =
		Credential{.subject = self.public_key, .proof = root ? registry->root_chain(self) : me.value().chain};
	return {};
}

Result<std::unique_ptr<Client::Parts>> Client::Parts::as(const GuildFile &file, const std::string &user,
                                                         const std::string &identity,
                                                         std::unique_ptr<IRegistry> registry){
	auto parts = std::make_unique<Parts>(file, std::move(registry));
	if (file.config.root.has_value() != !identity.empty() || (!identity.empty() && !user.empty())){
		return Error{naming_error(file.config.root.has_value(), !user.empty())};
	}
	if (!identity.empty()){
		const Result<void> used = parts->use_identity(identity);
		return used.ok() ? Result<std::unique_ptr<Parts>>(std::move(parts)) : used.error();
	}
	const auto named = std::ranges::find(file.users, user, &UserConfig::name);
	if (!user.empty() && named == file.users.end()){
		return Error{"guild.toml has no user named '" + user + "'"};
	}
	parts->secret = seed_secret(file.config);
	if (!user.empty()){
		parts->self = key_for(file.config, Role::user, user);
		parts->member = user_member(file, *named);
	}
	parts->credential = parts->registry->credential_for(parts->member);
	return parts;
}

// refuses a member whose own certificate its guild would refuse, then takes the revocations the
// state directory kept and opens the path records on the keepers if there are some
Result<void> Client::Parts::ready(bool quorum_store){
	const Result<void> own = identity->authorize(credential, CLIENT_LAYER, Capability::read);
	if (!own.ok()){
		return Error{"this member's own certificate is refused (" + own.error().message + ")" +
		             renewal(own.error())};
	}
	(void)registry->read_revocations(*state, nullptr);  // those kept last time
	return quorum_store ? open_quorum() : Result<void>{};
}

// opens the path records on the keepers under this state directory's writer id; member records are
// read first from the reachable keepers, so the first calls do not wait on the ones behind a NAT
Result<void> Client::Parts::open_quorum(){
	const std::vector<PeerId> hidden = hidden_keepers(file);
	Topology open = keepers;
	std::erase_if(open.peers, [&](const PeerDescriptor &d) { return std::ranges::count(hidden, d.id) > 0; });
	if (!hidden.empty() && !open.peers.empty()){
		const Result<std::unique_ptr<IControlPlaneBackend>> first = registry->records(
			{.transport = transport.get(), .placement = algorithms.placement.get(), .keepers = open});
		(void)registry->members(*first.value(), *identity);  // a store that only reads always opens
	}
	Result<std::unique_ptr<IControlPlaneBackend>> opened =
		registry->records({.transport = transport.get(),
	                       .placement = algorithms.placement.get(),
	                       .keepers = keepers,
	                       .state = state.get(),
	                       .signer = {.key = &self, .proof = credential.proof}});
	GFS_TRY(opened);
	quorum = std::move(opened).value();
	// peers that joined since guild.toml was written take writes too; the keepers stay those it
	// names
	read_members(std::chrono::steady_clock::now());
	return {};
}

Client::Client(std::unique_ptr<Parts> parts) : parts_(std::move(parts)) {}
Client::Client(Client &&) noexcept = default;
Client &Client::operator=(Client &&) noexcept = default;
Client::~Client() = default;

Result<Client> Client::open(const GuildFile &file, const Machine &machine,
                            std::unique_ptr<IRegistry> registry){
	if (const std::optional<std::string> why = invalid(file.config, joins(file))){
		return Error{*why};
	}
	Result<std::unique_ptr<Parts>> made =
		Parts::as(file, machine.user, machine.identity, std::move(registry));
	GFS_TRY(made);
	std::unique_ptr<Parts> parts = std::move(made).value();
	const IRegistry &built = *parts->registry;
	parts->identity = built.identity(members_of(file));
	parts->algorithms = built.algorithms(parts->secret);
	Result<std::unique_ptr<IControlPlaneBackend>> control = built.store_in(machine.state, RECORDS_FILE);
	Result<OpenedTransport> transport =
		built.transport({.self = parts->self, .credential = parts->credential, .admit = admit_nobody});
	if (const Error *e = first_error(control, transport)){
		return *e;
	}
	parts->state = std::move(control).value();
	parts->transport = std::move(transport).value().transport;
	GFS_TRY(keep_charter(file, *parts->state));  // in the state directory, beside the records
	const Result<void> ready = parts->ready(file.config.control == "quorum_store");
	return ready.ok() ? Result<Client>(Client(std::move(parts))) : Result<Client>(ready.error());
}

Result<uint64_t> Client::put_from(const std::string &storage_class, const std::string &path, uint64_t size,
                                  FileSource read){
	const auto *const it = std::ranges::find(STORAGE_CLASS_NAMES, storage_class);
	if (it == STORAGE_CLASS_NAMES.end()){
		return Error{"unknown storage class '" + storage_class + "'"};
	}
	const auto c = static_cast<StorageClass>(it - STORAGE_CLASS_NAMES.begin());
	// read after files(), which reads the revocations the eligible peers are filtered by, and the
	// member records when due
	const FileServices files = parts_->files();
	const std::shared_ptr<const Topology> layout = parts_->members();
	const Topology &listed = c == StorageClass::swarm ? *layout : parts_->keepers;
	if (listed.peers.empty()){
		return Error{"put " + path + ": " +
		             (c == StorageClass::swarm ? "guild.toml lists no peers"
		                                       : "no peer in guild.toml is a keeper, and " + storage_class +
		                                             " units go to keepers only")};
	}
	const Topology eligible = parts_->registry->without_revoked(listed);
	const Result<Manifest> m = put_file(
		files, eligible,
		{.layer = CLIENT_LAYER, .path = path, .storage_class = c, .size = size, .read = std::move(read)});
	if (!m.ok()){
		// a holder out of reach may have announced a new path: read the records at the next call
		parts_->members_due = std::chrono::steady_clock::time_point{};
	}
	return m.ok() ? Result<uint64_t>(m.value().version) : Result<uint64_t>(m.error());
}

Result<Download> Client::read(FileGet what, const FileSink &write){
	uint64_t written = 0;
	what.layer = CLIENT_LAYER;
	const Result<FileRead> m = get_file(parts_->files(), what, [&](ByteView segment){
		written += segment.size();
		return write(segment);
	});
	GFS_TRY(m);
	return Download{.size = written,
	                .complete = m.value().complete,
	                .version = m.value().manifest.version,
	                .file_size = entry_of(m.value().manifest).size,
	                .versions = m.value().versions};
}

// a holder that is silent or revoked gives way to one a repair or a cache announced since, pinged
// when first met
Result<std::vector<FileEntry>> Client::ls(const std::string &prefix){
	const FileServices files = parts_->files();
	const Result<FileList> listed = list_files(files, CLIENT_LAYER, prefix);
	GFS_TRY(listed);
	std::set<PeerId> holders;
	for (const Listing &l : listed.value().files){
		for (const SegmentRecord &s : l.current.segments){
			holders.insert(s.holders.begin(), s.holders.end());
		}
	}
	std::map<PeerId, bool> pinged =
		ping_all(*parts_->transport, holders, parts_->file.config.tuning.parallel_calls);
	const auto answers = [&pinged](const PeerId &peer) { return pinged.at(peer); };
	const LiveHolder live = [&](const UnitRef & /*ref*/, const PeerId &p, bool /*announced*/){
		if (!pinged.contains(p)){
			pinged.emplace(p, ping_all(*parts_->transport, {p}).at(p));
		}
		return pinged.at(p) && !parts_->registry->revoked(p);
	};
	std::vector<FileEntry> out;
	for (const Listing &l : listed.value().files){
		if (l.current.kind == ManifestKind::file){
			const Result<Manifest> now = placed(files, l.current, live);
			const Manifest &m = now.ok() ? now.value() : l.current;
			FileEntry &e = out.emplace_back(entry_of(m));
			e.versions = l.versions;
			e.untrusted = l.untrusted;
			e.health = health_of(m, answers);
			e.complete = l.complete;
			for (const SegmentRecord &s : m.segments){
				e.holders.insert(s.holders.begin(), s.holders.end());
				e.segments.emplace_back(s.plain_bytes, s.holders);
				for (const PeerId &h : std::set<PeerId>(s.holders.begin(), s.holders.end())){
					e.held[h] += s.plain_bytes;
				}
			}
		}
	}
	return out;
}

Result<Deletion> Client::rm(const std::string &path){
	const uint32_t required = parts_->file.config.critical_approvals;
	const Result<Removal> removal = remove_file(parts_->files(), CLIENT_LAYER, path);
	GFS_TRY(removal);
	const Manifest &t = removal.value().tombstone;
	return Deletion{.version = t.version,
	                .approvals = removal.value().approvals,
	                .required = t.storage_class == StorageClass::critical ? required : 0,
	                .deleted = removal.value().done};
}

Result<uint64_t> Client::restore(const std::string &path){
	const Result<Manifest> restored = restore_file(parts_->files(), CLIENT_LAYER, path);
	return restored.ok() ? Result<uint64_t>(restored.value().version) : Result<uint64_t>(restored.error());
}

Result<uint64_t> Client::rename(const std::string &from, const std::string &to){
	const Result<Manifest> moved = rename_file(parts_->files(), CLIENT_LAYER, from, to);
	return moved.ok() ? Result<uint64_t>(moved.value().version) : Result<uint64_t>(moved.error());
}

Result<size_t> Client::snapshot(const std::string &name, const std::string &prefix){
	return take_snapshot(parts_->files(), CLIENT_LAYER, prefix, name);
}

Result<size_t> Client::restore_snapshot(const std::string &name){
	return gfs::restore_snapshot(parts_->files(), CLIENT_LAYER, name);
}

Result<size_t> Client::cache(const std::string &path, const std::string &peer){
	const Result<PeerId> id = key_named(parts_->file, peer);
	return id.ok() ? cache_file(parts_->files(), CLIENT_LAYER, path, id.value())
	               : Result<size_t>(Error{"cache: " + id.error().message});
}

Result<void> Client::drop_snapshot(const std::string &name){
	return gfs::drop_snapshot(parts_->files(), CLIENT_LAYER, name);
}

Result<std::vector<std::pair<std::string, size_t>>> Client::snapshots(){
	return list_snapshots(parts_->files(), CLIENT_LAYER);
}

Result<std::vector<FileEntry>> Client::history(const std::string &path){
	const Result<std::vector<Manifest>> manifests = file_history(parts_->files(), CLIENT_LAYER, path);
	GFS_TRY(manifests);
	if (manifests.value().empty()){
		// the head tells a path nobody wrote from one whose keepers are out of reach
		const FileGet none{.layer = CLIENT_LAYER, .path = path, .size = 0};
		const Result<Download> head = read(none, {});  // of no byte: the sink is never asked
		const bool unknown = !head.ok() && head.error().message.ends_with("no such file");
		return Error{
			"history " + path + ": " +
			(unknown ? "no such file" : "no version of it could be read from the keepers that answered")};
	}
	std::vector<FileEntry> out(manifests.value().size());
	std::ranges::transform(manifests.value(), out.begin(), entry_of);
	return out;
}

// peers and users are revoked by name; the client's own key is every client's, so it is not
Result<void> Client::revoke(const std::string &name, uint64_t at_us){
	if (!parts_->quorum){
		return Error{"revoke: needs control quorum_store, where peers read revocations"};
	}
	// by name, or by key: a member gone from guild.toml, or whose key was replaced, still holds a
	// certificate until it is revoked
	const Result<PeerId> id = key_named(parts_->file, name);
	IRegistry &registry = *parts_->registry;
	if (!id.ok() || registry.founder(id.value())){
		return Error{"revoke: " + (id.ok() ? "a founder cannot be revoked" : id.error().message)};
	}
	// the root's key, derived from the seed, or this client's own when it opened as a founder; any
	// founder revokes any member
	const KeyPair *issuer = registry.founder(parts_->self.public_key) ? &parts_->self : nullptr;
	issuer = registry.root_key() != nullptr ? registry.root_key() : issuer;
	if (issuer == nullptr){
		return Error{"revoke: only a founder revokes; open with a founder's identity file"};
	}
	const uint64_t since = at_us == UINT64_MAX ? registry.clock()() : at_us;
	const Result<void> published = registry.revoke(parts_->control(), *issuer, id.value(), since);
	return published.ok() ? Result<void>{} : Error{"revoke " + name + ": " + published.error().message};
}

// guild.toml's peers, then the members it does not list that the client learnt from their member
// records when it last read them, unnamed (none under the static book). Reads no record, so it
// needs no turn at the client's stores and waits for no transfer.
std::vector<PeerStatus> Client::status(){
	const GuildFile &file = parts_->file;
	std::vector<PeerId> ids;
	std::vector<PeerStatus> out;
	for (const PeerConfig &p : file.peers){
		ids.push_back(peer_id(file, p));
		out.push_back({.name = p.name,
		               .id = short_hex(ids.back()),
		               .address = p.host + ":" + std::to_string(p.port),
		               .keeper = p.keeper});
	}
	const std::shared_ptr<const Topology> layout = parts_->members();
	for (const PeerDescriptor &d : std::span(layout->peers).subspan(ids.size())){
		ids.push_back(d.id);
		std::string addresses;
		for (const PeerAddress &at : parts_->registry->addresses(d.id)){
			addresses += " " + at.host + ":" + std::to_string(at.port);
		}
		out.push_back({.name = "",
		               .id = short_hex(d.id),
		               .address = addresses.substr(std::min<size_t>(1, addresses.size())),
		               .keeper = std::ranges::find(parts_->keepers.peers, d.id, &PeerDescriptor::id) !=
		                         parts_->keepers.peers.end()});
	}
	const std::map<PeerId, bool> pinged =
		ping_all(*parts_->transport, std::set<PeerId>(ids.begin(), ids.end()),
	             parts_->file.config.tuning.parallel_calls);
	for (size_t i = 0; i < out.size(); ++i){
		out[i].reachable = pinged.at(ids[i]);
		const std::optional<PeerId> via = parts_->transport->relay_of(ids[i]);
		out[i].via = via ? short_hex(*via) : "";
		out[i].measured = parts_->algorithms.router->measured(ids[i]);
		out[i].revoked = revoked(ids[i]);
	}
	return out;
}

bool Client::revoked(const PeerId &key) const { return parts_->registry->revoked(key); }

}  // namespace gfs
