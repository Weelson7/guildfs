// IPeerDiscovery answers where a peer might be reached (Architecture §12.3). Addresses are hints:
// the session handshake proves who answers.
// Every implementation returns only addresses it was configured with or learned, without
// duplicates, best path kind first (LAN, then direct, then relayed).
#pragma once

#include <vector>

#include "common/address.hpp"
#include "common/interface.hpp"

namespace gfs{

class IPeerDiscovery : public Interface{
public:
	[[nodiscard]] virtual std::vector<PeerAddress> addresses(const PeerId &peer) const = 0;
	virtual void learn(const PeerId &peer, const PeerAddress &address) = 0;
};

}  // namespace gfs
