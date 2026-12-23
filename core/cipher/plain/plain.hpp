// PlainCipher: units in clear (Architecture §5.4): seals by copying, wraps no key, and checks a
// segment by its plain hash
#pragma once

#include "cipher/api.hpp"

namespace gfs{

class PlainCipher final : public ICipher{
public:
	[[nodiscard]] uint32_t overhead() const override;
	[[nodiscard]] Result<SegmentKey> key_for(LayerId layer, ByteView plain, uint8_t codec) override;
	[[nodiscard]] Result<Bytes> unwrap(LayerId layer, ByteView wrapped) override;
	[[nodiscard]] Result<Bytes> seal(ByteView key, uint32_t piece, ByteView plain) override;
	[[nodiscard]] Result<Bytes> open(ByteView key, uint32_t piece, ByteView sealed) override;
};

}  // namespace gfs
