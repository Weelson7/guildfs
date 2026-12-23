// ITransport moves request and response frames between two peers (Architecture §12).
// Every implementation delivers a call to the handler `to` serves with the caller's authenticated
// credential, returns that handler's answer or a specific error, and never waits past the timeout.
#pragma once

#include <functional>

#include "common/call.hpp"
#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

using Handler = std::function<Result<Bytes>(const Credential &from, FrameType type, ByteView payload)>;

class ITransport : public Interface{
public:
	[[nodiscard]] virtual Result<Bytes> call(const Call &call) = 0;
	// the relay a call to `peer` would go through, if any
	[[nodiscard]] virtual std::optional<PeerId> relay_of(const PeerId & /*peer*/) { return {}; }
	// answers calls addressed to this endpoint from now on
	virtual void serve(Handler handler) = 0;
};

}  // namespace gfs
