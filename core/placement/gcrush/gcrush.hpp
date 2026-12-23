// GCRUSH (Architecture §7): CRUSH straw2 (Weil et al., SC 2006) over a guild's failure domains
// each unit goes to the winner of a capacity-weighted draw among peers whose region, then owner,
// then host no earlier unit uses, while such peers remain
// the draw depends only on the seed, the unit and the peers, so a unit moves only when they change
#pragma once

#include "placement/api.hpp"

namespace gfs{

class Gcrush final : public IPlacementStrategy{
public:
	[[nodiscard]] Result<std::vector<PeerId>> place(const Topology &eligible,
	                                                const PlacementRequest &request) const override;
};

}  // namespace gfs
