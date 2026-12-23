// ISourceRouter decides which live peer the next unit transfer goes through (Architecture §10.2)
// every implementation returns one of its candidates, fails on an empty list, and is deterministic
// given the same sequence of choose() and observe() calls
// one owner thread, implementations keep learned state
#pragma once

#include <cstdint>
#include <optional>
#include <span>

#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

struct TransferSample{
	PeerId peer;
	uint64_t bytes = 0;
	uint64_t duration_ns = 0;
	bool ok = false;
};

// what a router measured of transfers from one peer, a part with no sample is absent
struct Measured{
	std::optional<uint64_t> bytes_per_s;
	std::optional<uint64_t> delay_us;  // how long one transfer took
};

class ISourceRouter : public Interface{
public:
	[[nodiscard]] virtual Result<PeerId> choose(std::span<const PeerId> candidates, uint64_t bytes) = 0;
	// transfers from `peer` go through relay `via` from now on, or none; only a router that models
	// uplinks uses it
	virtual void route(const PeerId & /*peer*/, const std::optional<PeerId> & /*via*/) {}
	// reports how a transfer through a chosen peer went
	virtual void observe(const TransferSample &sample) = 0;
	[[nodiscard]] virtual Measured measured(const PeerId & /*peer*/) const { return {}; }
};

}  // namespace gfs
