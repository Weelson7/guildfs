#include "routing/greedy_nearest/greedy_nearest.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace gfs{

Result<PeerId> GreedyNearest::choose(std::span<const PeerId> candidates, uint64_t /*bytes*/){
	if (candidates.empty()){
		return Error{"greedy_nearest: no candidate peers"};
	}
	return *std::ranges::min_element(
		candidates, {}, [this](const PeerId &peer) { return std::pair(latency_ns(peer), peer); });
}

void GreedyNearest::observe(const TransferSample &sample){
	latency_ns_[sample.peer] = sample.ok ? sample.duration_ns : std::numeric_limits<uint64_t>::max();
}

Measured GreedyNearest::measured(const PeerId &peer) const{
	const uint64_t ns = latency_ns(peer);
	constexpr uint64_t NS_PER_US = 1000;
	return {.bytes_per_s = std::nullopt,
	        .delay_us = ns == 0 || ns == std::numeric_limits<uint64_t>::max()
	                        ? std::nullopt
	                        : std::optional(ns / NS_PER_US)};
}

uint64_t GreedyNearest::latency_ns(const PeerId &peer) const{
	const auto it = latency_ns_.find(peer);
	return it == latency_ns_.end() ? 0 : it->second;
}

}  // namespace gfs
