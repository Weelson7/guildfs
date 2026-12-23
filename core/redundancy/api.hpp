// IRedundancyScheme turns a segment into storable units and back (Architecture §9)
// every implementation: encode is deterministic and gives unit_count() units, decode restores the
// exact segment from any required_units() of them and fails with fewer
#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

class IRedundancyScheme : public Interface{
public:
	[[nodiscard]] virtual uint32_t unit_count() const = 0;
	[[nodiscard]] virtual uint32_t required_units() const = 0;
	// whether every unit is the segment as it is, so a writer need not copy it for each one
	[[nodiscard]] virtual bool replicates() const = 0;
	// the bytes of a segment each of the first units holds as they are, one unit after the other,
	// so a range is read from the units that hold it without decoding
	[[nodiscard]] virtual uint64_t slice_bytes(uint64_t segment_bytes) const = 0;
	[[nodiscard]] virtual Result<std::vector<Bytes>> encode(ByteView segment) const = 0;
	// units[i] is unit i, or nullopt when it could not be fetched; units may be hostile
	[[nodiscard]] virtual Result<Bytes> decode(std::span<const std::optional<Bytes>> units,
	                                           uint64_t segment_bytes) const = 0;
};

}  // namespace gfs
