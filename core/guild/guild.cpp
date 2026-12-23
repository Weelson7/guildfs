#include "guild/guild.hpp"

#include <algorithm>
#include <cstring>
#include <span>

#include "wire/bytes.hpp"

namespace gfs{

bool is_implementation(const ModuleChoice &module, std::string_view name){
	return !name.empty() && std::ranges::find(module.implementations, name) != module.implementations.end();
}

namespace{

// what makes `config` impossible on its own: an unknown implementation, one this build does not
// hold (without GFS_BASELINES, only the defaults), or a redundancy no scheme has
std::optional<std::string> unsound(const GuildConfig &config){
	for (const ModuleChoice &module : MODULES){
		if (!is_implementation(module, config.*module.field)){
			return "unknown " + std::string(module.name) + " implementation '" + config.*module.field + "'";
		}
#ifndef GFS_BASELINES
		if (config.*module.field != module.implementations[0]){
			return "this build holds no baseline of " + std::string(module.name);
		}
#endif
	}
	for (size_t i = 0; i < STORAGE_CLASSES; ++i){
		if (config.replicas[i] == 0 || config.replicas[i] > MAX_REPLICAS){
			return std::string(STORAGE_CLASS_NAMES[i]) + " replication needs 1 to " +
			       std::to_string(MAX_REPLICAS) + " replicas, not " + std::to_string(config.replicas[i]);
		}
	}
	if (config.erasure_data == 0 || config.erasure_parity == 0 ||
	    config.erasure_data + config.erasure_parity > MAX_ERASURE_UNITS){
		return "erasure needs at least one data and one parity unit, and at most " +
		       std::to_string(MAX_ERASURE_UNITS) + " in all";
	}
	return std::nullopt;
}

}  // namespace

std::optional<std::string> invalid(const GuildConfig &config, bool joins){
	if (std::optional<std::string> why = unsound(config)){
		return why;
	}
	if (config.transport != "tcp_direct"){
		return "transport in_process only joins members inside one process; a machine needs "
			   "tcp_direct";
	}
	if (config.discovery == "rendezvous" && config.control != "quorum_store"){
		return "discovery rendezvous keeps member records on the keepers, so it needs control "
			   "quorum_store; with local_store, take static_address_book";
	}
	if (joins && (config.discovery != "rendezvous" || config.identity != "delegation_chain")){
		return "a peer with reachable = false and no relay finds one in the member records and is "
			   "admitted by its certificate: it needs discovery rendezvous and identity "
			   "delegation_chain";
	}
	return std::nullopt;
}

bool joins(const GuildFile &file){
	return std::ranges::any_of(file.peers,
	                           [](const PeerConfig &p) { return !p.reachable && p.relay.empty(); });
}

// deterministic keys (Instructions §5): the seed hashes the role, the guild seed and the name
KeyPair key_for(const GuildConfig &config, Role role, std::string_view name){
	Bytes input;
	Writer w(input);
	w.u8(static_cast<uint8_t>(role));
	w.u32(config.seed);
	w.fixed(std::as_bytes(std::span(name)));
	std::array<uint8_t, SEED_SIZE> seed{};
	std::ranges::copy(hash_bytes(input).bytes, seed.begin());
	return key_pair_from_seed(seed);
}

Secret seed_secret(const GuildConfig &config){
	const KeyPair derived = key_for(config, Role::root, "layer secret");
	Secret out{};
	std::ranges::copy(std::span(derived.secret_key).first(SECRET_SIZE), out.begin());
	return out;
}

PeerId root_of(const GuildConfig &config){
	return config.root.value_or(key_for(config, Role::root).public_key);
}

std::vector<PeerId> founders_of(const GuildConfig &config){
	return config.founders.empty() ? std::vector{root_of(config)} : config.founders;
}

PeerId peer_id(const GuildFile &file, const PeerConfig &peer){
	return peer.key ? *peer.key : key_for(file.config, Role::peer, peer.name).public_key;
}

Result<PeerId> parse_key(std::string_view hex){
	const std::optional<Bytes> bytes = from_hex(hex);
	if (!bytes || bytes->size() != ID_SIZE){
		return Error{"is not a key of " + std::to_string(2 * ID_SIZE) + " lowercase hex digits"};
	}
	PeerId id;
	std::memcpy(id.bytes.data(), bytes->data(), ID_SIZE);
	return id;
}

std::string hex_of(const PeerId &key) { return to_hex(std::as_bytes(std::span(key.bytes))); }

std::string_view name_of(StorageClass storage_class){
	const auto i = static_cast<size_t>(storage_class);
	GFS_ASSERT(i < STORAGE_CLASSES, "storage class out of range");
	return STORAGE_CLASS_NAMES[i];
}

}  // namespace gfs
