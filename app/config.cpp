#include "config.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <set>

#include "common/crypto.hpp"
#include "text.hpp"

namespace gfs{

namespace{

// reads a public key written as 64 hex digits
void read_key(Fields &f, const std::string &name, std::optional<PeerId> &out){
	const TextValue *v = f.take(name, Kind::string);
	if (v == nullptr){
		return;
	}
	const Result<PeerId> id = parse_key(v->text);
	if (!id.ok()){
		f.fail(*v, name + " " + id.error().message);
		return;
	}
	out = id.value();
}

const TextTable NO_KEYS;

// [guild] holds only the root key, its old settings are in guildfs.ini
Result<void> read_guild(const TextDocument &doc, GuildConfig &c){
	const auto found = doc.tables.find("guild");
	const TextTable &t = found == doc.tables.end() ? NO_KEYS : found->second;
	for (const auto &entry : t.keys){
		if (entry.first != "root"){
			return Error{"[guild] holds the root key alone: '" + entry.first +
			             "' is a setting of guildfs.ini"};
		}
	}
	Fields f(t, "[guild]");
	read_key(f, "root", c.root);
	return f.finish();
}

Result<PeerConfig> read_peer(const TextTable &t, size_t index){
	PeerConfig p;
	const std::string where = "[[peer]] " + std::to_string(index + 1);
	if (t.keys.contains("data")){
		return Error{where + ": data is in the peer's guildfs.ini now, as [machine] data"};
	}
	Fields f(t, where);
	f.text("name", p.name);
	f.text("host", p.host);
	f.number("port", p.port, 1);
	f.number("capacity", p.capacity_bytes);
	f.number("region", p.region);
	f.number("owner", p.owner);
	f.flag("keeper", p.keeper);
	f.flag("relays", p.relays);
	f.text("relay", p.relay);
	f.flag("reachable", p.reachable);
	read_key(f, "key", p.key);
	const Result<void> done = f.finish();
	if (!done.ok() || p.name.empty() || p.host.empty() || p.port == 0 || !t.keys.contains("capacity")){
		return done.ok() ? Error{where + ": needs a name, a host, a port and a capacity"} : done.error();
	}
	return p;
}

// every [[peer]], refusing a name or an address listed twice
Result<void> read_peers(const TextDocument &doc, GuildFile &file){
	const auto peers = doc.arrays.find("peer");
	std::set<std::string> names;
	std::set<std::string> addresses;
	for (size_t i = 0; peers != doc.arrays.end() && i < peers->second.size(); ++i){
		Result<PeerConfig> peer = read_peer(peers->second[i], i);
		GFS_TRY(peer);
		const PeerConfig &p = peer.value();
		const std::string address = p.host + ":" + std::to_string(p.port);
		if (!names.insert(p.name).second || !addresses.insert(address).second){
			return Error{"peer '" + p.name + "' reuses the name or the address " + address +
			             " of an earlier peer"};
		}
		file.peers.push_back(std::move(peer).value());
	}
	for (const PeerConfig &p : file.peers){
		const auto relay = std::ranges::find(file.peers, p.relay, &PeerConfig::name);
		// a peer naming itself would be a relay behind a relay, refused as such
		if (!p.relay.empty() && (relay == file.peers.end() || !relay->relays || !relay->relay.empty())){
			return Error{"peer '" + p.name + "' names relay '" + p.relay +
			             "', which is no other peer with relays = true behind no relay"};
		}
	}
	return {};
}

// every [[user]], each named once and unlike any peer, so `revoke <name>` names one member
Result<void> read_users(const TextDocument &doc, GuildFile &file){
	const auto users = doc.arrays.find("user");
	std::set<std::string> names;
	std::ranges::transform(file.peers, std::inserter(names, names.end()), &PeerConfig::name);
	for (size_t i = 0; users != doc.arrays.end() && i < users->second.size(); ++i){
		UserConfig u;
		Fields f(users->second[i], "[[user]] " + std::to_string(i + 1));
		f.text("name", u.name);
		f.flag("approver", u.approver);
		read_key(f, "key", u.key);
		const Result<void> done = f.finish();
		if (!done.ok() || u.name.empty() || !names.insert(u.name).second){
			return done.ok() ? Error{"[[user]] " + std::to_string(i + 1) + ": needs a name of its own"}
			                 : done.error();
		}
		file.users.push_back(std::move(u));
	}
	return {};
}

// the modules whose choice fixes a format or a placement, so the whole guild shares it
struct Format{
	std::string_view name;
	std::string GuildConfig::*field;
};
constexpr std::array<Format, 7> FORMATS{{{"cipher", &GuildConfig::cipher},
                                         {"redundancy", &GuildConfig::redundancy},
                                         {"codec", &GuildConfig::codec},
                                         {"chunking", &GuildConfig::chunking},
                                         {"placement", &GuildConfig::placement},
                                         {"identity", &GuildConfig::identity},
                                         {"control", &GuildConfig::control}}};

// the rule or format the machine's setup `asked` for and the charter `ruled` otherwise, if any: a
// key left at its default asks for nothing
std::optional<std::string> overridden(const GuildConfig &asked, const GuildConfig &ruled){
	const GuildConfig defaults;
	const auto other = [&](const auto &field){
		return asked.*field != defaults.*field && asked.*field != ruled.*field;
	};
	for (const Format &m : FORMATS){
		if (other(m.field)){
			return "[modules] " + std::string(m.name);
		}
	}
	const std::array<std::pair<std::string_view, bool>, 6> rules{
		{{"[redundancy] replicas", other(&GuildConfig::replicas)},
	     {"[redundancy] erasure_data", other(&GuildConfig::erasure_data)},
	     {"[redundancy] erasure_parity", other(&GuildConfig::erasure_parity)},
	     {"[deletion] critical_approvals", other(&GuildConfig::critical_approvals)},
	     {"[repair] archive_delay_seconds", other(&GuildConfig::repair_delay_archive)},
	     {"[repair] critical_delay_seconds", other(&GuildConfig::repair_delay_critical)}}};
	const auto *const set = std::ranges::find(rules, true, &std::pair<std::string_view, bool>::second);
	return set == rules.end() ? std::nullopt : std::optional(std::string(set->first));
}

// the rules and formats of [charter], over the defaults: they are the guild's, every member reads
// the same charter, and a machine whose setup asks for another value is refused, not overridden
// in silence
Result<void> read_rules(const TextTable &t, GuildConfig &c, Charter &charter){
	const GuildConfig defaults;
	const GuildConfig asked = c;
	c.replicas = defaults.replicas;
	c.erasure_data = defaults.erasure_data;
	c.erasure_parity = defaults.erasure_parity;
	c.critical_approvals = defaults.critical_approvals;
	auto archive_s = static_cast<uint32_t>(defaults.repair_delay_archive.count());
	auto critical_s = static_cast<uint32_t>(defaults.repair_delay_critical.count());
	Fields f(t, "[charter]");
	f.number("version", charter.version, 1);
	f.number("quorum", charter.quorum, 1);
	f.number("swarm_replicas", c.replicas[0], 1, MAX_REPLICAS);
	f.number("archive_replicas", c.replicas[1], 1, MAX_REPLICAS);
	f.number("critical_replicas", c.replicas[2], 1, MAX_REPLICAS);
	f.number("erasure_data", c.erasure_data, 1, MAX_ERASURE_UNITS);
	f.number("erasure_parity", c.erasure_parity, 1, MAX_ERASURE_UNITS);
	f.number("critical_approvals", c.critical_approvals);
	f.number("archive_delay_seconds", archive_s);
	f.number("critical_delay_seconds", critical_s);
	for (const Format &m : FORMATS){
		c.*m.field = defaults.*m.field;
		f.text(std::string(m.name), c.*m.field);
	}
	c.repair_delay_archive = std::chrono::seconds(archive_s);
	c.repair_delay_critical = std::chrono::seconds(critical_s);
	const Result<void> read = f.finish();
	const std::optional<std::string> key = read.ok() ? overridden(asked, c) : std::nullopt;
	return key ? Error{"charter " + std::to_string(charter.version) + " rules " + *key +
	                   " otherwise than this machine's guildfs.ini: remove the key there"}
	           : read;
}

// every [[founder]] key and every [[seal]]
Result<void> read_founders(const TextDocument &doc, GuildFile &file){
	const auto founders = doc.arrays.find("founder");
	const auto seals = doc.arrays.find("seal");
	for (size_t i = 0; founders != doc.arrays.end() && i < founders->second.size(); ++i){
		std::optional<PeerId> key;
		Fields f(founders->second[i], "[[founder]] " + std::to_string(i + 1));
		read_key(f, "key", key);
		const Result<void> done = f.finish();
		if (!done.ok() || !key){
			return done.ok() ? Error{"[[founder]] " + std::to_string(i + 1) + ": needs a key"} : done.error();
		}
		file.config.founders.push_back(*key);
	}
	for (size_t i = 0; seals != doc.arrays.end() && i < seals->second.size(); ++i){
		std::optional<PeerId> founder;
		std::string signature;
		Fields f(seals->second[i], "[[seal]] " + std::to_string(i + 1));
		read_key(f, "founder", founder);
		f.text("signature", signature);
		const Result<void> done = f.finish();
		const std::optional<Bytes> bytes = from_hex(signature);
		if (!done.ok() || !founder || !bytes || bytes->size() != SIGNATURE_SIZE){
			return done.ok() ? Error{"[[seal]] " + std::to_string(i + 1) +
			                         ": needs a founder's key and a signature in hex"}
			                 : done.error();
		}
		Seal s{.founder = *founder, .signature = {}};
		std::memcpy(s.signature.data(), bytes->data(), SIGNATURE_SIZE);
		file.seals.push_back(s);
	}
	return {};
}

// the charter guild.toml spells: its rules and formats, the keepers it lists with their owner and
// region, and its deciders, the founders and the approvers
void fill_charter(const GuildFile &file, const PeerId &root, Charter &c){
	const GuildConfig &g = file.config;
	c.guild = hash_bytes(std::as_bytes(std::span(root.bytes)));
	c.founders = g.founders;
	std::set<PeerId> deciders(g.founders.begin(), g.founders.end());
	for (const PeerConfig &p : file.peers){
		if (p.keeper && p.key){
			c.keepers.push_back({.key = *p.key, .owner = p.owner, .region = p.region});
		}
	}
	for (const UserConfig &u : file.users){
		if (u.approver && u.key){
			deciders.insert(*u.key);
		}
	}
	c.deciders.assign(deciders.begin(), deciders.end());
	c.replicas = g.replicas;
	c.erasure_data = g.erasure_data;
	c.erasure_parity = g.erasure_parity;
	c.critical_approvals = g.critical_approvals;
	c.repair_delay_archive_s = static_cast<uint32_t>(g.repair_delay_archive.count());
	c.repair_delay_critical_s = static_cast<uint32_t>(g.repair_delay_critical.count());
	for (const Format &m : FORMATS){
		c.formats.push_back(std::string(m.name) + "=" + g.*m.field);
	}
}

// a guild that names founders has a charter, which must be sound and, unless a founder is about
// to seal it, sealed by a quorum of them
Result<void> read_charter(const TextDocument &doc, GuildFile &file, bool must_be_sealed){
	const auto table = doc.tables.find("charter");
	if (table == doc.tables.end() && !doc.arrays.contains("founder") && !doc.arrays.contains("seal")){
		return {};
	}
	Charter c;
	const Result<void> founders = read_founders(doc, file);
	const Result<void> rules =
		read_rules(table == doc.tables.end() ? NO_KEYS : table->second, file.config, c);
	if (const Error *e = first_error(founders, rules)){
		return *e;
	}
	if (!file.config.root || file.config.founders.empty()){
		return Error{"[charter] needs [guild] root, the key the guild is named after, and a [[founder]]"};
	}
	fill_charter(file, *file.config.root, c);
	Result<void> kept = sound(c);
	if (kept.ok() && must_be_sealed){
		kept = sealed(c, file.seals, c);
	}
	if (kept.ok()){
		file.charter = std::move(c);
	}
	return kept;
}

// with a root key every member names its own distinct key; without one, keys derive from the seed
// and none is named
Result<void> check_keys(const GuildFile &file){
	std::set<PeerId> keys;
	size_t named = 0;
	const auto note = [&](const std::optional<PeerId> &key){
		named += key ? 1 : 0;
		keys.insert(key.value_or(PeerId{}));
	};
	std::ranges::for_each(file.peers, note, &PeerConfig::key);
	std::ranges::for_each(file.users, note, &UserConfig::key);
	const size_t members = file.peers.size() + file.users.size();
	if (file.config.root ? named != members || keys.size() != members : named != 0){
		return Error{file.config.root ? "with [guild] root, every peer and user needs a key of its own"
		                              : "names keys, which are for a guild whose [guild] names a root"};
	}
	return {};
}

}  // namespace

Result<GuildFile> parse_guild_file(std::string_view text, const GuildConfig &config, bool sealed){
	const Result<TextDocument> doc = parse_toml(text);
	GFS_TRY(doc);
	for (const auto &[name, table] : doc.value().tables){
		if (name == "implementations"){
			return Error{"guild.toml: [implementations] is in guildfs.ini now, as [modules]"};
		}
		if (name != "guild" && name != "charter" && !(name.empty() && table.keys.empty())){
			return Error{"guild.toml: unknown table [" + name + "]"};
		}
	}
	for (const auto &entry : doc.value().arrays){
		if (entry.first != "peer" && entry.first != "user" && entry.first != "founder" &&
		    entry.first != "seal"){
			return Error{"guild.toml: unknown table [[" + entry.first + "]]"};
		}
	}
	GuildFile file{.config = config, .peers = {}, .users = {}};
	for (const Result<void> &r :
	     {read_guild(doc.value(), file.config), read_peers(doc.value(), file), read_users(doc.value(), file),
	      check_keys(file), read_charter(doc.value(), file, sealed)}){
		if (!r.ok()){
			return Error{"guild.toml " + r.error().message};
		}
	}
	return file;
}

Result<GuildFile> load_guild_file(const std::filesystem::path &path, const GuildConfig &config, bool sealed){
	std::ifstream in(path, std::ios::binary);
	if (!in){
		return Error{"cannot read " + path.string()};
	}
	const std::string text((std::istreambuf_iterator<char>(in)), {});
	return parse_guild_file(text, config, sealed);
}

Result<std::string> seal_charter(const std::filesystem::path &guild, const std::string &identity){
	const Result<GuildFile> file = load_guild_file(guild, {}, false);
	const Result<Identity> me = load_identity(identity);
	if (const Error *e = first_error(file, me)){
		return *e;
	}
	const std::optional<Charter> &charter = file.value().charter;
	const PeerId &key = me.value().key.public_key;
	if (!charter || std::ranges::find(charter->founders, key) == charter->founders.end()){
		return Error{charter ? "key " + hex_of(key) + " is no founder of this charter"
		                     : guild.string() + " holds no charter: it names no [[founder]]"};
	}
	const Seal s = seal(*charter, me.value().key);
	return "[[seal]]\nfounder = \"" + hex_of(s.founder) + "\"\nsignature = \"" +
	       to_hex(std::as_bytes(std::span(s.signature))) + "\"\n";
}

}  // namespace gfs
