// RawCodec: the identity transform
#pragma once

#include "codec/api.hpp"

namespace gfs{

class RawCodec final : public ICodec{
public:
	[[nodiscard]] CodecId id() const override;
	[[nodiscard]] Result<Bytes> encode(ByteView in) override;
	[[nodiscard]] Result<Bytes> decode(ByteView in, uint64_t max_bytes) override;
};

}  // namespace gfs
