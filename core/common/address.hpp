// where a peer might be reached (Architecture §12.3): discovery answers it, the transport asks
#pragma once

#include <compare>
#include <cstdint>
#include <string>

#include "common/types.hpp"

namespace gfs{

// byte values travel in address records: append only, never renumber
enum class PathKind : uint8_t { lan = 0, direct = 1, relayed = 2 };

struct PeerAddress{
	PathKind kind = PathKind::direct;
	std::string host;
	uint16_t port = 0;
	PeerId relay;  // relayed path only: the peer that forwards the session
	auto operator<=>(const PeerAddress &) const = default;
};

}  // namespace gfs
