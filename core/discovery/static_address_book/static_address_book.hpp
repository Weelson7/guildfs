// StaticAddressBook: the baseline discovery, the addresses a configuration lists for each peer plus
// any learned since (Architecture §12.3); enough on the cluster and on an overlay network.
// Thread-safe: a peer learns addresses while its transport reads them.
#pragma once

#include <map>
#include <mutex>
#include <vector>

#include "discovery/api.hpp"

namespace gfs{

class StaticAddressBook final : public IPeerDiscovery{
public:
	explicit StaticAddressBook(const std::map<PeerId, std::vector<PeerAddress>> &book = {});

	[[nodiscard]] std::vector<PeerAddress> addresses(const PeerId &peer) const override;
	void learn(const PeerId &peer, const PeerAddress &address) override;

private:
	// a mutex, not a queue: lookups and updates touch the same small table in place
	mutable std::mutex mutex_;
	std::map<PeerId, std::vector<PeerAddress>> book_;  // each list unique, best path kind first
};

}  // namespace gfs
