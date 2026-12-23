// AeadCipher: sealed layers (Architecture §5.4), as xchacha or aegis, which differ only in the
// primitive that seals a piece. The key is the plaintext's hash keyed by the layer secret.
// A piece's nonce is its index, safe since a key seals one plaintext only.
// The manifest keeps the key sealed under the layer secret with a random nonce.
// A layer whose secret this peer lacks can be neither read nor written.
#pragma once

#include <map>

#include "cipher/api.hpp"

namespace gfs{

class AeadCipher final : public ICipher{
public:
	AeadCipher(Aead pieces, std::map<LayerId, Secret> secrets)
		: pieces_(pieces), secrets_(std::move(secrets)) {}

	[[nodiscard]] uint32_t overhead() const override { return static_cast<uint32_t>(tag_size(pieces_)); }
	[[nodiscard]] Result<SegmentKey> key_for(LayerId layer, ByteView plain, uint8_t codec) override;
	[[nodiscard]] Result<Bytes> unwrap(LayerId layer, ByteView wrapped) override;
	[[nodiscard]] Result<Bytes> seal(ByteView key, uint32_t piece, ByteView plain) override;
	[[nodiscard]] Result<Bytes> open(ByteView key, uint32_t piece, ByteView sealed) override;

private:
	[[nodiscard]] Result<Secret> secret_of(LayerId layer) const;

	Aead pieces_;
	std::map<LayerId, Secret> secrets_;
};

}  // namespace gfs
