// ILiveness decides who is alive, as this peer sees it (Architecture §13.3).
// Every implementation probes members over the calls it is handed, suspects a member no probe
// reached from then, holds it dead once suspected for DEAD_TIMEOUT, and clears it on any answer.
// One thread runs rounds; handle() and the queries may run on others.
#pragma once

#include <chrono>
#include <optional>

#include "common/call.hpp"
#include "common/interface.hpp"

namespace gfs{

class ILiveness : public Interface{
public:
	virtual void round() = 0;
	// answers another member's probe_request
	[[nodiscard]] virtual Result<Bytes> handle(FrameType type, ByteView payload) = 0;
	[[nodiscard]] virtual std::optional<std::chrono::steady_clock::time_point> suspected_since(
		const PeerId &peer) const = 0;
	[[nodiscard]] virtual bool dead(const PeerId &peer) const = 0;
};

}  // namespace gfs
