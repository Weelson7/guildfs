#include "cipher/plain/plain.hpp"

#include <string>

namespace gfs{

uint32_t PlainCipher::overhead() const { return 0; }

Result<SegmentKey> PlainCipher::key_for(LayerId /*layer*/, ByteView plain, uint8_t /*codec*/){
	return SegmentKey{.key = {}, .wrapped = {}, .check = content_hash(plain)};
}

Result<Bytes> PlainCipher::unwrap(LayerId layer, ByteView wrapped){
	if (!wrapped.empty()){
		return Error{"plain cipher: layer " + std::to_string(layer.value) +
		             " has a sealed segment, and this peer has no cipher for it"};
	}
	return Bytes{};
}

Result<Bytes> PlainCipher::seal(ByteView /*key*/, uint32_t /*piece*/, ByteView plain){
	return Bytes(plain.begin(), plain.end());
}

Result<Bytes> PlainCipher::open(ByteView /*key*/, uint32_t piece, ByteView sealed){
	if (sealed.size() > PIECE_SIZE){
		return Error{"plain cipher: piece " + std::to_string(piece) + " has " +
		             std::to_string(sealed.size()) + " bytes, more than a piece"};
	}
	return Bytes(sealed.begin(), sealed.end());
}

}  // namespace gfs
