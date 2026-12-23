// IChunker decides where a file is cut into segments (Architecture §5.3)
// given the file's next bytes, at most SEGMENT_SIZE, every implementation returns a length of at
// most the window, at least SEGMENT_MIN_SIZE unless the window is shorter, the same on every peer
#pragma once

#include <cstddef>

#include "common/interface.hpp"
#include "common/types.hpp"

namespace gfs{

class IChunker : public Interface{
public:
	[[nodiscard]] virtual size_t cut(ByteView window) const = 0;
};

}  // namespace gfs
