// the baseline: SEGMENT_SIZE segments, the last one shorter, as GFS cuts chunks; an insertion moves
// every cut after it
#pragma once

#include "chunking/api.hpp"

namespace gfs{

class FixedChunker final : public IChunker{
public:
	[[nodiscard]] size_t cut(ByteView window) const override;
};

}  // namespace gfs
