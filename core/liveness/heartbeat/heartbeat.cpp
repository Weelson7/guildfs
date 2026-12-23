#include "liveness/heartbeat/heartbeat.hpp"

#include <string>
#include <utility>

#include "common/config.hpp"

namespace gfs{

Heartbeat::Heartbeat(CallPeer call, const PeerId &self, std::vector<PeerId> members, MonoClock clock)
	: call_(std::move(call)), members_(std::move(members)), clock_(std::move(clock)){
	std::erase(members_, self);
}

void Heartbeat::round(){
	for (const PeerId &peer : members_){
		const bool alive =
			call_({.to = peer, .type = FrameType::ping, .payload = {}, .timeout = PING_TIMEOUT}).ok();
		const std::scoped_lock lock(mutex_);
		if (alive){
			suspects_.erase(peer);
		} else{
			suspects_.try_emplace(peer, clock_());
		}
	}
}

Result<Bytes> Heartbeat::handle(FrameType type, ByteView /*payload*/){
	return Error{"heartbeat: frame type " + std::to_string(static_cast<unsigned>(type)) + " is not served"};
}

std::optional<std::chrono::steady_clock::time_point> Heartbeat::suspected_since(const PeerId &peer) const{
	const std::scoped_lock lock(mutex_);
	const auto it = suspects_.find(peer);
	return it == suspects_.end() ? std::nullopt : std::optional(it->second);
}

bool Heartbeat::dead(const PeerId &peer) const{
	const auto since = suspected_since(peer);
	return since && clock_() - *since >= DEAD_TIMEOUT;
}

}  // namespace gfs
