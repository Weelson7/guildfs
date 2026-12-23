// content-defined cuts, the default
#pragma once

#include <cstdint>

#include "chunking/api.hpp"
#include "common/config.hpp"

namespace gfs{

class GearChunker final : public IChunker{
public:
	explicit GearChunker(uint64_t min_size = SEGMENT_MIN_SIZE, uint32_t cut_bits = SEGMENT_CUT_BITS)
		: min_size_(min_size), mask_((uint64_t{1} << cut_bits) - 1) {}

	// end of the segment at the start of `window` (Architecture §5.3): the first place past
	// `min_size` where a gear hash (FastCDC, Xia et al., ATC 2016) has its low `cut_bits` bits zero,
	// or the end of `window`, so an insertion moves only the boundaries next to it
	[[nodiscard]] size_t cut(ByteView window) const override;

private:
	uint64_t min_size_;
	uint64_t mask_;
};

}  // namespace gfs
