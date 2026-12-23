// IIdentityBackend decides whether a credential grants a capability in a layer (Architecture §6)
// every implementation grants nothing it was not configured to grant, answers the same for the same
// configuration and input, and names the subject, layer and capability in every refusal
#pragma once

#include <cstdint>
#include <optional>

#include "common/capability.hpp"
#include "common/crypto.hpp"
#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

class IIdentityBackend : public Interface{
public:
	[[nodiscard]] virtual Result<void> authorize(const Credential &who, LayerId layer,
	                                             Capability capability) const = 0;
	// authorize as of `at_us` (us since the Unix epoch), for what a member signed in the past: its
	// certificates must have been valid then and not yet revoked
	[[nodiscard]] virtual Result<void> authorize_at(const Credential &who, LayerId layer,
	                                                Capability capability, uint64_t at_us) const = 0;
};

// the layer the client reads and writes
inline constexpr LayerId CLIENT_LAYER{0};

// a member of the guild and what the root grants it in CLIENT_LAYER (Architecture §6.1)
struct Member{
	PeerId id;
	uint16_t capabilities = 0;
};

inline constexpr auto CLIENT_CAPABILITIES =
	static_cast<uint16_t>(static_cast<uint16_t>(Capability::read) | static_cast<uint16_t>(Capability::write));

// a peer's grants: read and store units (§5.4); a keeper also holds durable data and records,
// repairs and purges (§11.3); a relay holds RELAY. No peer writes paths of its own. KEEPER and
// DELETE count only for a keeper the guild file names, whatever a certificate says.
[[nodiscard]] constexpr uint16_t peer_capabilities(bool keeper, bool relays = false){
	const auto bit = [](Capability c, bool on) { return on ? static_cast<unsigned>(c) : 0U; };
	return static_cast<uint16_t>(bit(Capability::read, true) | bit(Capability::store_plaintext, true) |
	                             bit(Capability::keeper, keeper) | bit(Capability::remove, keeper) |
	                             bit(Capability::relay, relays));
}

// a member's key, its proof (a founder's chain, for delegation_chain) and, for a reader,
// CLIENT_LAYER's secret (§5.4): what `guildfs invite` writes and `--identity` loads
struct Identity{
	KeyPair key;
	Bytes chain;
	std::optional<Secret> layer_secret;
};

}  // namespace gfs
