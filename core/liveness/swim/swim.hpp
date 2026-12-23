// liveness after SWIM (Das et al., DSN 2002; Architecture §13.3): each round pings the next member,
// round robin, and one that does not answer is probed through up to SWIM_INDIRECT others, so one
// broken link does not condemn a healthy peer. Each peer keeps its own view, nothing disseminated.
// Time comes from a clock, so tests pace the rounds. One thread runs rounds; handle() may run on
// the transport's thread.
#pragma once

#include <map>
#include <mutex>
#include <vector>

#include "common/clock.hpp"
#include "liveness/api.hpp"

namespace gfs{

class Swim final : public ILiveness{
public:
	Swim(CallPeer call, const PeerId &self, std::vector<PeerId> members, MonoClock clock)
		: call_(std::move(call)), self_(self), members_(std::move(members)), clock_(std::move(clock)){
		std::erase(members_, self_);
	}

	// probes the next member, directly then indirectly
	void round() override;
	// answers another member's probe_request: whether this peer reached the target
	[[nodiscard]] Result<Bytes> handle(FrameType type, ByteView payload) override;

	[[nodiscard]] bool dead(const PeerId &peer) const override;
	// since when `peer` has been suspected, if it is
	[[nodiscard]] std::optional<std::chrono::steady_clock::time_point> suspected_since(
		const PeerId &peer) const override;

private:
	// whether `peer` answers a ping within `timeout`, now
	[[nodiscard]] bool reach(const PeerId &peer, std::chrono::milliseconds timeout) const{
		return call_({.to = peer, .type = FrameType::ping, .payload = {}, .timeout = timeout}).ok();
	}
	[[nodiscard]] bool reach_through_others(const PeerId &peer) const;

	CallPeer call_;
	PeerId self_;
	std::vector<PeerId> members_;  // without self, in probe order
	MonoClock clock_;
	size_t next_ = 0;
	// a mutex, not a queue: rounds update the table, handle() and readers query it in place
	mutable std::mutex mutex_;
	std::map<PeerId, std::chrono::steady_clock::time_point> suspects_;
};

}  // namespace gfs
