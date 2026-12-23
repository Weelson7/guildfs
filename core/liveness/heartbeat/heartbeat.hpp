// the baseline, as the GFS master checks its chunkservers: each round pings every member directly,
// with no indirect probe, so one broken link is enough to suspect a healthy peer
#pragma once

#include <map>
#include <mutex>
#include <vector>

#include "common/clock.hpp"
#include "liveness/api.hpp"

namespace gfs{

class Heartbeat final : public ILiveness{
public:
	Heartbeat(CallPeer call, const PeerId &self, std::vector<PeerId> members, MonoClock clock);

	void round() override;
	// refuses every frame: a heartbeat answers only pings, which the node serves
	[[nodiscard]] Result<Bytes> handle(FrameType type, ByteView payload) override;
	[[nodiscard]] std::optional<std::chrono::steady_clock::time_point> suspected_since(
		const PeerId &peer) const override;
	[[nodiscard]] bool dead(const PeerId &peer) const override;

private:
	CallPeer call_;
	std::vector<PeerId> members_;  // without self
	MonoClock clock_;
	mutable std::mutex mutex_;  // rounds update the table, other threads query it
	std::map<PeerId, std::chrono::steady_clock::time_point> suspects_;
};

}  // namespace gfs
