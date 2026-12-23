#include "placement/round_robin/round_robin.hpp"

#include <algorithm>
#include <string>

namespace gfs{

Result<std::vector<PeerId>> RoundRobin::place(const Topology &eligible,
                                              const PlacementRequest &request) const{
	const std::string segment = "round_robin: unit " + short_hex(request.seed);
	if (request.units == 0){
		return Error{segment + " requests 0 units"};
	}
	std::vector<PeerId> ids;
	for (const PeerDescriptor &peer : eligible.peers){
		if (peer.alive && peer.free_bytes >= request.unit_bytes){
			ids.push_back(peer.id);
		}
	}
	if (ids.size() < request.units){
		return Error{segment + " needs " + std::to_string(request.units) + " peers, " +
		             std::to_string(ids.size()) + " are alive with room"};
	}
	std::ranges::sort(ids);
	// reduced first, so the units stay consecutive even where the sum wraps
	const uint64_t start = prefix64(request.seed) % ids.size();
	std::rotate(ids.begin(), ids.begin() + static_cast<std::ptrdiff_t>(start), ids.end());
	ids.resize(request.units);
	return ids;
}

}  // namespace gfs
