// ICodec compresses a segment before encryption and redundancy (Architecture §5.3)
// every implementation: decode(encode(x)) == x, encode is deterministic for a fixed library
// version, decode takes hostile input and never gives more than max_bytes
// one owner thread, implementations may keep codec contexts
#pragma once

#include <cstdint>

#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

// byte values travel in manifests: append only, never renumber
enum class CodecId : uint8_t { raw = 0, lz4 = 1, zstd = 2 };

class ICodec : public Interface{
public:
	[[nodiscard]] virtual CodecId id() const = 0;
	[[nodiscard]] virtual Result<Bytes> encode(ByteView in) = 0;
	[[nodiscard]] virtual Result<Bytes> decode(ByteView in, uint64_t max_bytes) = 0;
};

}  // namespace gfs
