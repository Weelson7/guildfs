#include "routing/por/por.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>

#include "common/assert.hpp"

namespace gfs{

namespace{

constexpr double INF = std::numeric_limits<double>::infinity();
// ln(m) is 0 for a single candidate, where any positive ETA gives the same choice
constexpr size_t MIN_ETA_CANDIDATES = 2;

double seconds(std::chrono::nanoseconds ns) { return std::chrono::duration<double>(ns).count(); }

}  // namespace

// optimistic: as fast as the fastest measured peer and never slower than the prior, so a peer is
// tried even when every measured one fails
double Por::prior_s_per_byte() const{
	double best = 1.0 / POR_PRIOR_BYTES_PER_S;
	for (const auto &[id, p] : peers_){
		best = p.weight > 0.0 ? std::min(best, p.sum / p.weight) : best;
	}
	return best;
}

double Por::cost_s_per_byte(const PeerId &peer) const{
	const auto it = peers_.find(peer);
	if (it == peers_.end() || it->second.weight <= 0.0){
		return prior_s_per_byte();
	}
	const Peer &p = it->second;
	const double mean = p.sum / p.weight;
	const double variance = std::max(0.0, p.sum_sq / p.weight - mean * mean);
	return std::max(mean - std::sqrt(variance / p.weight), mean * POR_MIN_COST_FRACTION);
}

double Por::backlog_s(const PeerId &peer) const{
	const auto it = peers_.find(peer);
	return it == peers_.end() ? 0.0 : it->second.backlog_s + it->second.relayed_s;
}

// subtracting the largest backlog scales every candidate's increase alike and avoids overflow
Result<PeerId> Por::choose(std::span<const PeerId> candidates, uint64_t bytes){
	if (candidates.empty()){
		return Error{"por: no candidate peers"};
	}
	const double horizon =
		horizon_s_.count() > 0 ? std::max(horizon_s_.value(), POR_MIN_HORIZON_S) : POR_INITIAL_HORIZON_S;
	const double eta =
		eta_scale_ * std::log(static_cast<double>(std::max(candidates.size(), MIN_ETA_CANDIDATES))) / horizon;
	const auto by_backlog = [this](const PeerId &id) { return backlog_s(id); };
	const double shift = std::max(0.0, backlog_s(*std::ranges::max_element(candidates, {}, by_backlog)));
	PeerId best = candidates.front();
	double best_increase = INF;
	double best_work = 0.0;
	for (const PeerId &id : candidates){
		const double work = static_cast<double>(bytes) * cost_s_per_byte(id);
		const std::optional<PeerId> via = peers_[id].via;
		const double pressure =
			std::exp(eta * (backlog_s(id) - shift)) + (via ? std::exp(eta * (backlog_s(*via) - shift)) : 0.0);
		const double increase = pressure * (std::exp(std::min(eta * work, EXP_ARG_MAX)) - 1.0);
		if (increase < best_increase || (increase == best_increase && id < best)){
			best = id;
			best_increase = increase;
			best_work = work;
		}
	}
	Peer &chosen = peers_[best];
	chosen.backlog_s += best_work;
	chosen.in_flight.push_back(Dispatched{.bytes = bytes, .work_s = best_work, .via = chosen.via});
	if (chosen.via){
		peers_[*chosen.via].relayed_s += best_work;
	}
	return best;
}

// a failed transfer costs at least a timeout, so a dead peer looks slow, not instant
void Por::observe(const TransferSample &sample){
	Peer &peer = peers_[sample.peer];
	Dispatched dispatched{.bytes = sample.bytes, .work_s = 0.0, .via = {}};
	if (!peer.in_flight.empty()){
		dispatched = peer.in_flight.front();
		peer.in_flight.pop_front();
	}
	peer.backlog_s = peer.in_flight.empty() ? 0.0 : std::max(0.0, peer.backlog_s - dispatched.work_s);
	if (dispatched.via){
		Peer &relay = peers_[*dispatched.via];
		relay.relayed_s = std::max(0.0, relay.relayed_s - dispatched.work_s);
	}
	const double duration_s = seconds(std::chrono::nanoseconds(sample.duration_ns));
	const double elapsed_s = sample.ok ? duration_s : std::max(duration_s, seconds(RPC_TIMEOUT));
	const double s_per_byte = elapsed_s / static_cast<double>(std::max<uint64_t>(dispatched.bytes, 1));
	peer.weight = GAMMA * peer.weight + 1.0;
	peer.sum = GAMMA * peer.sum + s_per_byte;
	peer.sum_sq = GAMMA * peer.sum_sq + s_per_byte * s_per_byte;
	peer.sum_s = GAMMA * peer.sum_s + elapsed_s;
	horizon_s_.add(elapsed_s);
}

Measured Por::measured(const PeerId &peer) const{
	const auto it = peers_.find(peer);
	if (it == peers_.end() || it->second.weight <= 0.0){
		return {};
	}
	const Peer &p = it->second;
	constexpr double US = 1e6;
	return {
		.bytes_per_s = p.sum > 0.0 ? std::optional(static_cast<uint64_t>(p.weight / p.sum)) : std::nullopt,
		.delay_us = static_cast<uint64_t>(US * p.sum_s / p.weight)};
}

}  // namespace gfs
