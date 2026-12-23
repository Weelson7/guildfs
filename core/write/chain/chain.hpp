// the default: the unit leaves the writer once, in parts, to the first target, which passes each
// part on to the next while it takes the one after, as GFS pipelines its writes, so a put runs at
// the slowest link's speed instead of the writer's uplink divided by the targets
#pragma once

#include "write/api.hpp"

namespace gfs{

class ChainWriter final : public IUnitWriter{
public:
	[[nodiscard]] size_t send(const UnitWrite &write) const override;
};

}  // namespace gfs
