// Lz4Codec: the plain size as a little-endian u32, then one LZ4 block (Collet, lz4 1.10.0), or the
// plain bytes as they are, the size's top bit set, where the block would not be smaller (as an LZ4
// frame keeps an incompressible block)
#pragma once

#include "codec/api.hpp"

namespace gfs{

class Lz4Codec final : public ICodec{
public:
	[[nodiscard]] CodecId id() const override { return CodecId::lz4; }
	[[nodiscard]] Result<Bytes> encode(ByteView in) override;
	[[nodiscard]] Result<Bytes> decode(ByteView in, uint64_t max_bytes) override;
};

}  // namespace gfs
