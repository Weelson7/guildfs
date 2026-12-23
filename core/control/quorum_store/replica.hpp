// RecordReplica: a keeper's side of QuorumStore (Architecture §13.2). It answers record_get, _put
// and _scan after checking the caller's rights, keeps each record as one value of `durable`, and
// merges a put into the stored record, so replicas converge whatever order writes arrive in.
// One thread at a time: a peer reaches it from its dispatcher and its maintenance, behind one lock.
#pragma once

#include <functional>

#include "common/call.hpp"
#include "common/capability.hpp"
#include "control/api.hpp"

namespace gfs{

class RecordReplica{
public:
	// whether `who` holds `capability` in `layer`: the identity backend answers it
	using Authorize =
		std::function<Result<void>(const Credential &who, LayerId layer, Capability capability)>;

	// whether a key is append only: a put never drops a sibling there, whatever its past covers
	using AppendOnly = std::function<bool(ByteView key)>;

	RecordReplica(Authorize authorize, IControlPlaneBackend &durable, LayerId layer,
	              AppendOnly append_only = {})
		: authorize_(std::move(authorize)),
		  durable_(&durable),
		  layer_(layer),
		  append_only_(std::move(append_only)) {}

	[[nodiscard]] static bool handles(FrameType type);
	[[nodiscard]] Result<Bytes> handle(const Credential &from, FrameType type, ByteView payload);

private:
	[[nodiscard]] Result<Bytes> get(ByteView key);
	[[nodiscard]] Result<Bytes> put(ByteView payload);
	[[nodiscard]] Result<Bytes> scan(ByteView payload);

	Authorize authorize_;
	IControlPlaneBackend *durable_;
	LayerId layer_;
	AppendOnly append_only_;
};

}  // namespace gfs
