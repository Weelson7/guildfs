// ReplicationScheme(R): R identical copies of the segment, any one restores it (Architecture §9)
// R >= 1
#pragma once

#include "redundancy/api.hpp"

namespace gfs{

class ReplicationScheme final : public IRedundancyScheme{
public:
	explicit ReplicationScheme(uint32_t replicas) : replicas_(replicas){
		GFS_ASSERT(replicas >= 1, "replication needs at least one replica");
	}

	[[nodiscard]] uint32_t unit_count() const override { return replicas_; }
	[[nodiscard]] uint32_t required_units() const override { return 1; }
	[[nodiscard]] bool replicates() const override { return true; }
	[[nodiscard]] uint64_t slice_bytes(uint64_t segment_bytes) const override { return segment_bytes; }
	[[nodiscard]] Result<std::vector<Bytes>> encode(ByteView segment) const override;
	[[nodiscard]] Result<Bytes> decode(std::span<const std::optional<Bytes>> units,
	                                   uint64_t segment_bytes) const override;

private:
	uint32_t replicas_;
};

}  // namespace gfs
