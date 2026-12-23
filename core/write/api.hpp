// IUnitWriter decides how a unit that every target replicates reaches them (Architecture §11.2).
// Every implementation answers how many targets, from the first, stored the unit, and the engine
// sends it itself to the rest. Called once per segment.
#pragma once

#include <cstddef>
#include <functional>
#include <span>

#include "common/call.hpp"
#include "common/interface.hpp"

namespace gfs{

struct UnitWrite{
	std::span<const PeerId> targets;
	CallPeer call;
	uint64_t size = 0;  // of the unit
	// the chained put, to every target, of the unit's part that starts at `offset`, signed by its
	// writer; empty when it cannot sign
	std::function<Bytes(uint64_t offset)> chained;
	// whether an acknowledgement is the target's signature that it stored the unit
	std::function<bool(const PeerId &, ByteView)> acked;
};

class IUnitWriter : public Interface{
public:
	[[nodiscard]] virtual size_t send(const UnitWrite &write) const = 0;
};

}  // namespace gfs
