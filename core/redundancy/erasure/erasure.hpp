// ErasureScheme(k, m): systematic Reed-Solomon over GF(2^8) (Architecture §9)
// k equal data units, the last zero-padded, then m parity units weighted by Cauchy matrix rows,
// whose square submatrices are all invertible, so any k units restore the segment
// k, m >= 1 and k + m <= 255
#pragma once

#include "redundancy/api.hpp"

namespace gfs{

class ErasureScheme final : public IRedundancyScheme{
public:
	ErasureScheme(uint32_t data_units, uint32_t parity_units) : k_(data_units), m_(parity_units){
		GFS_ASSERT(k_ >= 1 && m_ >= 1 && k_ + m_ <= MAX_UNITS, "erasure needs 1 <= k, m, k + m <= 255");
	}

	[[nodiscard]] uint32_t unit_count() const override { return k_ + m_; }
	[[nodiscard]] uint32_t required_units() const override { return k_; }
	[[nodiscard]] bool replicates() const override { return false; }
	[[nodiscard]] uint64_t slice_bytes(uint64_t segment_bytes) const override{
		return (segment_bytes + k_ - 1) / k_;
	}
	[[nodiscard]] Result<std::vector<Bytes>> encode(ByteView segment) const override;
	[[nodiscard]] Result<Bytes> decode(std::span<const std::optional<Bytes>> units,
	                                   uint64_t segment_bytes) const override;

private:
	uint32_t k_;
	uint32_t m_;
};

}  // namespace gfs
