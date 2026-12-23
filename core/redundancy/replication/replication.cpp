#include "redundancy/replication/replication.hpp"

#include <string>

namespace gfs{

Result<std::vector<Bytes>> ReplicationScheme::encode(ByteView segment) const{
	return std::vector<Bytes>(replicas_, Bytes(segment.begin(), segment.end()));
}

Result<Bytes> ReplicationScheme::decode(std::span<const std::optional<Bytes>> units,
                                        uint64_t segment_bytes) const{
	if (units.size() != replicas_){
		return Error{"replication: expected " + std::to_string(replicas_) + " unit slots, got " +
		             std::to_string(units.size())};
	}
	for (const std::optional<Bytes> &unit : units){
		if (unit.has_value() && unit->size() == segment_bytes){
			return *unit;
		}
	}
	return Error{"replication: none of " + std::to_string(replicas_) + " replicas holds a " +
	             std::to_string(segment_bytes) + "-byte segment"};
}

}  // namespace gfs
