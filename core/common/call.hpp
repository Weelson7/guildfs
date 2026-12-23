// a call from one peer to another (Architecture §12): the transport carries it, a module that asks
// peers is handed a function that makes it
#pragma once

#include <chrono>
#include <cstdint>
#include <functional>

#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

// byte values travel on the wire: append only, never renumber
enum class FrameType : uint8_t{
	shard_put = 1,
	shard_get = 2,
	ping = 3,
	record_get = 4,  // QuorumStore replicas (Architecture §13.2)
	record_put = 5,
	record_scan = 6,       // the records under a prefix, a page of them
	probe_request = 7,     // SWIM indirect probe (Architecture §13.3)
	shard_remove = 8,      // frees a unit no kept version names (§11.3)
	shard_pieces = 9,      // a unit's piece hashes (§5.3)
	shard_put_chain = 10,  // a unit stored, then forwarded to its next holder (§11.2)
	shard_list = 11,       // the units a holder stored before a time, a page of them (§11.3)
};
inline constexpr FrameType LAST_FRAME_TYPE = FrameType::shard_list;

// NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
struct Call{
	PeerId to{};
	FrameType type = FrameType::shard_get;
	ByteView payload{};
	std::chrono::milliseconds timeout{0};
};
// NOLINTEND(readability-redundant-member-init)

// makes a call through the transport
using CallPeer = std::function<Result<Bytes>(const Call &)>;

}  // namespace gfs
