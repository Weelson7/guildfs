#include "chunking/fixed/fixed.hpp"

#include <algorithm>

#include "common/config.hpp"

namespace gfs{

size_t FixedChunker::cut(ByteView window) const { return std::min<size_t>(window.size(), SEGMENT_SIZE); }

}  // namespace gfs
