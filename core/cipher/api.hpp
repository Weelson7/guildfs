// ICipher seals a segment piece by piece, after the codec and before redundancy (Architecture §5.4);
// the key comes from the layer, the plaintext and what seals it (the codec whose output it is,
// the cipher's primitive), so equal bytes written alike seal equally and share units
// every implementation: PIECE_SIZE - overhead() plain bytes seal to at most PIECE_SIZE,
// open(k, i, seal(k, i, x)) == x, unwrap(l, key_for(l, p, c).wrapped) == key_for(l, p, c).key,
// open and unwrap take hostile input; one owner thread, but seal runs on several at once
#pragma once

#include <cstdint>

#include "common/crypto.hpp"
#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

struct SegmentKey{
	Bytes key;      // seals the segment's pieces, empty for a cipher that does not encrypt
	Bytes wrapped;  // the key as the manifest keeps it, opened with the layer's secret
	Hash check;     // the manifest's record of the plaintext, checked after a whole read
};

class ICipher : public Interface{
public:
	[[nodiscard]] virtual uint32_t overhead() const = 0;
	// `codec` is the id of the codec whose output the key seals: a key never seals two byte streams
	[[nodiscard]] virtual Result<SegmentKey> key_for(LayerId layer, ByteView plain, uint8_t codec) = 0;
	[[nodiscard]] virtual Result<Bytes> unwrap(LayerId layer, ByteView wrapped) = 0;
	[[nodiscard]] virtual Result<Bytes> seal(ByteView key, uint32_t piece, ByteView plain) = 0;
	[[nodiscard]] virtual Result<Bytes> open(ByteView key, uint32_t piece, ByteView sealed) = 0;
};

}  // namespace gfs
