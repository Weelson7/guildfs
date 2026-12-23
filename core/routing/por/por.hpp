// POR (Architecture §10.2): Aspnes et al.'s exponential potential over the candidates' uplinks
// a transfer goes to the peer that least raises sum_k exp(ETA * L[k]), L the unobserved backlog in
// seconds; ETA = ETA_SCALE * ln(m) / H, H a quantile of transfer times
// a relayed transfer loads the source's and the relay's uplinks
// one owner thread, deterministic given the same sequence of choose(), route() and observe()
#pragma once

#include <cstdint>
#include <deque>
#include <map>

#include "routing/api.hpp"
#include "routing/por/p2_quantile.hpp"

namespace gfs{

class Por final : public ISourceRouter{
public:
	explicit Por(double eta_scale = ETA_SCALE) : eta_scale_(eta_scale), horizon_s_(POR_HORIZON_QUANTILE){
		GFS_ASSERT(eta_scale > 0.0, "ETA scale must be positive");
	}

	[[nodiscard]] Result<PeerId> choose(std::span<const PeerId> candidates, uint64_t bytes) override;
	void route(const PeerId &peer, const std::optional<PeerId> &via) override { peers_[peer].via = via; }
	void observe(const TransferSample &sample) override;
	// the discounted means: bytes over seconds, and seconds per transfer
	[[nodiscard]] Measured measured(const PeerId &peer) const override;

	// seconds of work dispatched to `peer`, or relayed through it, not yet observed
	[[nodiscard]] double backlog_s(const PeerId &peer) const;
	// optimistic cost of one byte from `peer`, in seconds
	[[nodiscard]] double cost_s_per_byte(const PeerId &peer) const;

private:
	struct Dispatched{
		uint64_t bytes = 0;
		double work_s = 0.0;
		std::optional<PeerId> via;  // the relay it loads, as routed when it was dispatched
	};
	struct Peer{
		double weight = 0.0;  // discounted sample count
		double sum = 0.0;     // discounted sum of seconds per byte
		double sum_sq = 0.0;  // and of its square
		double sum_s = 0.0;   // discounted sum of seconds per transfer
		double backlog_s = 0.0;
		double relayed_s = 0.0;  // of others' transfers it relays
		std::optional<PeerId> via;
		std::deque<Dispatched> in_flight;
	};

	[[nodiscard]] double prior_s_per_byte() const;

	double eta_scale_;
	P2Quantile horizon_s_;
	std::map<PeerId, Peer> peers_;
};

}  // namespace gfs
