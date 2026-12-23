// RoundRobin: consecutive segments to consecutive peers in id order, ignoring domains and weights,
// the naive baseline GCRUSH is compared against (Architecture §3)
#pragma once

#include "placement/api.hpp"

namespace gfs{

class RoundRobin final : public IPlacementStrategy{
public:
	[[nodiscard]] Result<std::vector<PeerId>> place(const Topology &eligible,
	                                                const PlacementRequest &request) const override;
};

}  // namespace gfs
