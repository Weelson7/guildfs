// IPlacementStrategy decides which peers store the units of one segment (Architecture §7)
// every implementation is a pure function of its inputs, whatever the order of the peers, returns
// exactly `units` distinct alive peers with room for `unit_bytes` each, or a specific error
#pragma once

#include <cstdint>
#include <vector>

#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

// `seed` names what is placed: a segment's first unit id, so equal bytes land on the same peers
// whoever writes them, or the hash of a record's key
struct PlacementRequest{
	UnitId seed;
	uint32_t units = 0;
	uint64_t unit_bytes = 0;
	StorageClass storage_class = StorageClass::swarm;
};

class IPlacementStrategy : public Interface{
public:
	// `eligible` holds only the peers allowed to store in the file's layer
	[[nodiscard]] virtual Result<std::vector<PeerId>> place(const Topology &eligible,
	                                                        const PlacementRequest &request) const = 0;
};

}  // namespace gfs
