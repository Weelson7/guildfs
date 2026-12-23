// the baseline: the writer sends the unit to every target itself, so its uplink carries it once
// per target
#pragma once

#include "write/api.hpp"

namespace gfs{

class DirectWriter final : public IUnitWriter{
public:
	// none: the engine's own puts reach every target
	[[nodiscard]] size_t send(const UnitWrite &write) const override;
};

}  // namespace gfs
