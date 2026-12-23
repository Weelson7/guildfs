#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "engine/api.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr std::string_view SCRUBBED_KEY = "scrubbed";
constexpr std::string_view CHARTER_KEY = "charter";

// two peers on one machine share its host domain, whatever order the file lists them in
uint32_t host_domain(const std::string &host){
	return static_cast<uint32_t>(prefix64(hash_bytes(std::as_bytes(std::span(host)))));
}

// the version of the charter in `sibling` if a member that kept `kept` may trust it, else 0: the
// same charter or the next, sealed by a quorum of the kept one's founders, as only seals count
uint64_t vouched(const Charter &kept, ByteView sibling){
	const Result<SealedCharter> read = decode_sealed(sibling);
	const bool trusted = read.ok() && takes(kept, read.value().charter, read.value().seals).ok() &&
	                     sealed(read.value().charter, read.value().seals, kept).ok();
	return trusted ? read.value().charter.version : 0;
}

// a member that sees charter `next` sealed reads and writes the records on its keepers too until
// it is restarted with it, so members on either charter see each other's writes (§13.4): `control`
// takes them, keys, owners and regions alone, as its next layout, and one scan of every record
// puts each on its replicas there
void take_keepers(IControlPlaneBackend &control, const Charter &next){
	Topology layout{.epoch = control.layout().epoch + 1, .peers = {}};
	for (const CharterKeeper &k : next.keepers){
		layout.peers.push_back(
			{.id = k.key, .domains = {k.region, k.owner, 0}, .capacity_weight = 1.0, .alive = true});
	}
	if (control.publish_layout(layout).ok()){
		(void)control.scan({});
	}
}

}  // namespace

Topology layout_of(const GuildFile &file){
	Topology t{.epoch = FIRST_EPOCH, .peers = {}};
	for (const PeerConfig &p : file.peers){
		t.peers.push_back(PeerDescriptor{.id = peer_id(file, p),
		                                 .domains = {p.region, p.owner, host_domain(p.host)},
		                                 .capacity_weight = static_cast<double>(p.capacity_bytes),
		                                 .free_bytes = p.capacity_bytes,
		                                 .alive = true});
	}
	return t;
}

// the guild's client exists only in a guild without a root key: with one, every member is named
std::vector<Member> members_of(const GuildFile &file){
	std::vector<Member> out;
	if (!file.config.root){
		out.push_back(
			Member{.id = key_for(file.config, Role::client).public_key, .capabilities = CLIENT_CAPABILITIES});
	}
	std::ranges::transform(file.peers, std::back_inserter(out), [&](const PeerConfig &p){
		return Member{.id = peer_id(file, p), .capabilities = peer_capabilities(p.keeper, p.relays)};
	});
	std::ranges::transform(file.users, std::back_inserter(out),
	                       [&](const UserConfig &u) { return user_member(file, u); });
	return out;
}

// a peer behind a relay is reached through it: its own host is not reachable from outside
std::map<PeerId, std::vector<PeerAddress>> address_book(const GuildFile &file){
	std::map<PeerId, std::vector<PeerAddress>> book;
	for (const PeerConfig &p : file.peers){
		const auto relay = std::ranges::find(file.peers, p.relay, &PeerConfig::name);
		std::vector<PeerAddress> &at = book[peer_id(file, p)];
		if (relay != file.peers.end()){
			at.push_back({.kind = PathKind::relayed,
			              .host = relay->host,
			              .port = relay->port,
			              .relay = peer_id(file, *relay)});
		}
		at.push_back({.kind = PathKind::direct, .host = p.host, .port = p.port, .relay = {}});
	}
	return book;
}

std::vector<PeerId> hidden_keepers(const GuildFile &file){
	std::vector<PeerId> out;
	for (const PeerConfig &p : file.peers){
		if (p.keeper && !p.reachable && p.relay.empty()){
			out.push_back(peer_id(file, p));
		}
	}
	return out;
}

uint64_t settings_of(const GuildConfig &c){
	std::string all = std::to_string(c.seed) + " " + (c.root ? hex_of(*c.root) : "") + " " + c.redundancy +
	                  " " + std::to_string(c.erasure_data) + " " + std::to_string(c.erasure_parity) + " " +
	                  c.placement + " " + c.cipher + " " + c.identity + " " + c.control;
	std::ranges::for_each(c.replicas, [&all](uint32_t r) { all += " " + std::to_string(r); });
	return prefix64(hash_bytes(std::as_bytes(std::span(all))));
}

void warn_unlike(const GuildFile &file, const Result<std::vector<Announcement>> &members){
	const uint64_t own = settings_of(file.config);
	for (const Announcement &a : members.ok() ? members.value() : std::vector<Announcement>{}){
		if (file.config.founders.empty() && a.settings != own){
			(void)std::fputs(("guildfs: member " + short_hex(a.id) +
			                  " runs with other settings (seed, redundancy, placement, cipher, identity "
			                  "or control); check its guildfs.ini\n")
			                     .c_str(),
			                 stderr);
		}
	}
}

Announcement announcement_of(const GuildFile &file, const PeerConfig &peer){
	return Announcement{.id = peer_id(file, peer),
	                    .domains = {peer.region, peer.owner, host_domain(peer.host)},
	                    .capacity_bytes = peer.capacity_bytes,
	                    .keeper = peer.keeper,
	                    .settings = settings_of(file.config),
	                    .addresses = address_book(file)[peer_id(file, peer)]};
}

Layouts with_members(const GuildFile &file, const Result<std::vector<Announcement>> &members,
                     const Topology &keepers){
	Layouts out{.peers = layout_of(file), .keepers = {}};
	out.keepers = keepers_of(file, out.peers);
	for (const Announcement &a : members.ok() ? members.value() : std::vector<Announcement>{}){
		if (std::ranges::find(out.peers.peers, a.id, &PeerDescriptor::id) == out.peers.peers.end()){
			const PeerDescriptor d{.id = a.id,
			                       .domains = a.domains,
			                       .capacity_weight = static_cast<double>(a.capacity_bytes),
			                       .free_bytes = a.capacity_bytes,
			                       .alive = true};
			// never a keeper: a keeper is a vote in every quorum, so the guild file names it and no
			// member record can add one (Architecture 0.1)
			out.peers.peers.push_back(d);
		}
	}
	out.peers.epoch = out.keepers.epoch = keepers.epoch;
	return out;
}

Topology keepers_of(const GuildFile &file, const Topology &layout){
	Topology out{.epoch = layout.epoch, .peers = {}};
	for (size_t i = 0; i < file.peers.size(); ++i){
		if (file.peers[i].keeper){
			out.peers.push_back(layout.peers[i]);
		}
	}
	return out;
}

Member user_member(const GuildFile &file, const UserConfig &user){
	const auto approve = static_cast<uint16_t>(Capability::approve_critical_delete);
	return Member{
		.id = user.key ? *user.key : key_for(file.config, Role::user, user.name).public_key,
		.capabilities = static_cast<uint16_t>(CLIENT_CAPABILITIES | (user.approver ? approve : uint16_t{0}))};
}

// the first call only notes the time; one that finds no readable time notes it too, so a
// damaged state delays a scrub by one interval at most
bool scrub_due(IControlPlaneBackend &state, uint64_t now_us, std::chrono::seconds interval){
	const Bytes key = text_bytes(SCRUBBED_KEY);
	const Result<Versioned> last = state.get(key);
	if (!last.ok()){
		return false;
	}
	std::optional<uint64_t> since;
	if (last.value().siblings.size() == 1){
		Reader r(last.value().siblings[0]);
		const uint64_t t = r.u64();
		since = r.at_end() ? std::optional(std::min(t, now_us)) : std::nullopt;
	}
	const auto wait = static_cast<uint64_t>(std::chrono::microseconds(interval).count());
	const bool due = since.has_value() && now_us - *since >= wait;
	if (due || !since.has_value()){
		Bytes stamp;
		Writer(stamp).u64(now_us);
		(void)state.put(key, stamp, last.value().context);
	}
	return due;
}

// every sibling kept must allow the file's charter, so two starts that raced leave no way around
Result<void> keep_charter(const GuildFile &file, IControlPlaneBackend &state){
	if (!file.charter){
		return {};
	}
	const Bytes key = text_bytes(CHARTER_KEY);
	const Result<Versioned> kept = state.get(key);
	GFS_TRY(kept);
	const Bytes next = encode_sealed({.charter = *file.charter, .seals = file.seals});
	for (const Bytes &sibling : kept.value().siblings){
		const Result<SealedCharter> old = decode_sealed(sibling);
		GFS_TRY(old);
		const Result<void> taken = takes(old.value().charter, *file.charter, file.seals);
		if (!taken.ok()){
			return Error{"guild.toml: " + taken.error().message};
		}
	}
	return kept.value().siblings == std::vector<Bytes>{next} ? Result<void>{}
	                                                         : state.put(key, next, kept.value().context);
}

// the record keeps one value: the newest charter this keeper can vouch for, its own if none
Result<void> publish_charter(const GuildFile &file, IControlPlaneBackend &control){
	if (!file.charter){
		return {};
	}
	const Bytes key = text_bytes(CHARTER_KEY);
	const Result<Versioned> stored = control.get(key);
	GFS_TRY(stored);
	Bytes best = encode_sealed({.charter = *file.charter, .seals = file.seals});
	for (const Bytes &sibling : stored.value().siblings){
		if (vouched(*file.charter, sibling) >= vouched(*file.charter, best)){
			best = sibling;
		}
	}
	if (stored.value().siblings == std::vector<Bytes>{best}){
		return {};
	}
	return control.put(key, best, stored.value().context);
}

// a charter later than the next cannot be checked from the one kept, as a version was skipped;
// raising `told` first makes two callers that read at once say it once
std::string watch_charter(const GuildFile &file, IControlPlaneBackend &control, std::atomic<uint64_t> &told){
	if (!file.charter.has_value()){
		return {};
	}
	const Charter &kept = file.charter.value();
	const Result<Versioned> stored = control.get(text_bytes(CHARTER_KEY));
	std::string said;
	for (const Bytes &sibling : stored.ok() ? stored.value().siblings : std::vector<Bytes>{}){
		const Result<SealedCharter> read = decode_sealed(sibling);
		const bool ours = read.ok() && read.value().charter.guild == kept.guild;
		const uint64_t version = ours ? read.value().charter.version : 0;
		const uint64_t running = kept.version;
		const bool next = vouched(kept, sibling) == running + 1;
		// two charters of one version, each with its quorum: a founder sealed both
		const bool rival = version == running &&
		                   encode_charter(read.value().charter) != encode_charter(kept) &&
		                   sealed(read.value().charter, read.value().seals, kept).ok();
		if (rival && told.exchange(UINT64_MAX) != UINT64_MAX){
			said = "guildfs: the keepers hold another charter " + std::to_string(running) +
			       " than the one this member runs, sealed by a quorum of the same founders: one of "
			       "them sealed both, the guild is split, and its founders must seal one charter " +
			       std::to_string(running + 1);
		} else if ((next || version > running + 1) && version > told.load() &&
		           told.exchange(version) < version){
			said =
				"guildfs: the " + std::string(next ? "guild sealed" : "keepers hold") + " charter " +
				std::to_string(version) + "; this member runs charter " + std::to_string(running) +
				(next ? " until it is restarted with it" : ", which cannot check it: a version was skipped");
			if (next){
				take_keepers(control, read.value().charter);
			}
		}
	}
	if (!said.empty()){
		(void)std::fputs((said + "\n").c_str(), stderr);
	}
	return said;
}

std::string renewal(const Error &why){
	return why.message.find("expired") == std::string::npos ? "" : "; renew it with guildfs invite";
}

std::function<Result<void>(const Credential &, LayerId, Capability)> authorizer(
	const IIdentityBackend &identity){
	return [&identity](const Credential &who, LayerId layer, Capability capability){
		return identity.authorize(who, layer, capability);
	};
}

Result<void> admit_nobody(const Credential &who){
	return Error{"peer " + short_hex(who.subject) + ": this endpoint serves no calls"};
}

}  // namespace gfs
