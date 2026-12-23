// a member record as rendezvous keeps it and the engine reads it (Architecture §12.3): a peer's
// key, domains, capacity, keeper flag, settings hash, addresses and chain, signed
#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "common/address.hpp"
#include "common/config.hpp"
#include "common/crypto.hpp"
#include "common/types.hpp"

namespace gfs{

struct Announcement{
	PeerId id;  // the announcing key, also its credential's subject
	std::array<uint32_t, DOMAIN_LEVELS> domains{};
	uint64_t capacity_bytes = 0;
	bool keeper = false;
	uint64_t settings = 0;  // settings_of of its guildfs.ini
	std::vector<PeerAddress> addresses;
	uint64_t timestamp_us = 0;
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	Bytes proof{};  // the announcer's chain
	Signature signature{};
};

}  // namespace gfs
