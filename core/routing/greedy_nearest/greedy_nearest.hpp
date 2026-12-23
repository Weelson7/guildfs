// GreedyNearest: the candidate with the lowest last transfer time, ignoring backlog, the naive
// baseline POR is compared against (Architecture §3, §10.2)
// unmeasured peers go first so every peer gets measured, failed peers last
#pragma once

#include <cstdint>
#include <map>

#include "routing/api.hpp"

namespace gfs{

class GreedyNearest final : public ISourceRouter{
public:
	[[nodiscard]] Result<PeerId> choose(std::span<const PeerId> candidates, uint64_t bytes) override;
	void observe(const TransferSample &sample) override;
	// the last transfer's time unless it failed, no rate
	[[nodiscard]] Measured measured(const PeerId &peer) const override;

private:
	[[nodiscard]] uint64_t latency_ns(const PeerId &peer) const;

	std::map<PeerId, uint64_t> latency_ns_;
};

}  // namespace gfs
