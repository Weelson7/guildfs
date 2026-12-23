// the round trip every fuzz target checks: what decodes re-encodes to the bytes it was read from
#pragma once

#include <cstddef>

#include "common/assert.hpp"
#include "common/types.hpp"

namespace gfs::fuzz{

inline void same(const Bytes &out, ByteView in){
	GFS_ASSERT(out.size() == in.size(), "decode then encode changed the length");
	for (size_t i = 0; i < in.size(); ++i){
		GFS_ASSERT(out[i] == in[i], "decode then encode changed a byte");
	}
}

}  // namespace gfs::fuzz
