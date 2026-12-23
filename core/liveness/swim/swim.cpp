#include "liveness/swim/swim.hpp"

#include <algorithm>
#include <utility>

#include "wire/bytes.hpp"

namespace gfs{

// asks up to SWIM_INDIRECT other members, in member order after `peer`, to reach it
bool Swim::reach_through_others(const PeerId &peer) const{
	const auto at = std::ranges::find(members_, peer) - members_.begin();
	for (size_t i = 1; i < members_.size() && i <= SWIM_INDIRECT; ++i){
		const PeerId &helper = members_[(static_cast<size_t>(at) + i) % members_.size()];
		const auto answer = call_({.to = helper,
		                           .type = FrameType::probe_request,
		                           .payload = std::as_bytes(std::span(peer.bytes)),
		                           .timeout = 2 * PING_TIMEOUT});
		if (answer.ok()){
			return true;
		}
	}
	return false;
}

void Swim::round(){
	if (members_.empty()){
		return;
	}
	const PeerId peer = members_[next_];
	next_ = (next_ + 1) % members_.size();
	const bool alive = reach(peer, PING_TIMEOUT) || reach_through_others(peer);
	const std::scoped_lock lock(mutex_);
	if (alive){
		suspects_.erase(peer);
	} else{
		suspects_.try_emplace(peer, clock_());
	}
}

Result<Bytes> Swim::handle(FrameType type, ByteView payload){
	PeerId target;
	Reader r(payload);
	r.fill(target.bytes);
	if (type != FrameType::probe_request || !r.at_end() || target == self_){
		return Error{"liveness: malformed probe request"};
	}
	// half a ping's deadline: this peer's own pings wait behind the handler and must still be
	// answered within PING_TIMEOUT
	return reach(target, PING_TIMEOUT / 2) ? Result<Bytes>(Bytes{})
	                                       : Result<Bytes>(Error{"liveness: peer " + short_hex(target) +
	                                                             " did not answer this peer either"});
}

std::optional<std::chrono::steady_clock::time_point> Swim::suspected_since(const PeerId &peer) const{
	const std::scoped_lock lock(mutex_);
	const auto it = suspects_.find(peer);
	return it == suspects_.end() ? std::nullopt : std::optional(it->second);
}

bool Swim::dead(const PeerId &peer) const{
	const auto since = suspected_since(peer);
	return since && clock_() - *since >= DEAD_TIMEOUT;
}

}  // namespace gfs
