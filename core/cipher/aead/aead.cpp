#include "cipher/aead/aead.hpp"

#include <algorithm>
#include <iterator>
#include <optional>
#include <string>
#include <utility>

namespace gfs{

namespace{

constexpr std::string_view SEGMENT_KEY_DOMAIN = "guildfs segment key";

std::optional<Secret> secret_in(ByteView bytes){
	if (bytes.size() != SECRET_SIZE){
		return std::nullopt;
	}
	Secret out{};
	std::ranges::transform(bytes, out.begin(), [](std::byte b) { return std::to_integer<uint8_t>(b); });
	return out;
}

}  // namespace

Result<Secret> AeadCipher::secret_of(LayerId layer) const{
	const auto it = secrets_.find(layer);
	return it == secrets_.end()
	           ? Result<Secret>(Error{"cipher: no secret for layer " + std::to_string(layer.value)})
	           : Result<Secret>(it->second);
}

// the key is the plaintext's content hash, then the codec's id and this cipher's primitive, keyed
// by the layer secret: one key seals one byte stream under one primitive, so no nonce repeats under
// it when a guild changes its codec or cipher. The wrapped key is a random nonce then the key
// sealed under that secret.
Result<SegmentKey> AeadCipher::key_for(LayerId layer, ByteView plain, uint8_t codec){
	const Result<Secret> secret = secret_of(layer);
	GFS_TRY(secret);
	const Hash content = content_hash(plain);
	Bytes sealed_as(view(content.bytes).begin(), view(content.bytes).end());
	sealed_as.insert(sealed_as.end(), {std::byte{codec}, static_cast<std::byte>(pieces_)});
	const Hash key = keyed_hash(secret.value(), SEGMENT_KEY_DOMAIN, sealed_as);
	Nonce nonce{};
	random_bytes(nonce);
	Bytes wrapped(view(nonce).begin(), view(nonce).end());
	std::ranges::copy(aead_seal(Aead::xchacha, secret.value(), nonce, view(key.bytes)),
	                  std::back_inserter(wrapped));
	return SegmentKey{.key = Bytes(view(key.bytes).begin(), view(key.bytes).end()),
	                  .wrapped = std::move(wrapped),
	                  .check = hash_bytes(view(key.bytes))};
}

Result<Bytes> AeadCipher::unwrap(LayerId layer, ByteView wrapped){
	const Result<Secret> secret = secret_of(layer);
	GFS_TRY(secret);
	Nonce nonce{};
	const bool sized = wrapped.size() == AEAD_NONCE_SIZE + SECRET_SIZE + AEAD_TAG_SIZE;
	std::ranges::transform(wrapped.first(std::min<size_t>(wrapped.size(), AEAD_NONCE_SIZE)), nonce.begin(),
	                       [](std::byte b) { return std::to_integer<uint8_t>(b); });
	std::optional<Bytes> key =
		sized ? aead_open(Aead::xchacha, secret.value(), nonce, wrapped.subspan(AEAD_NONCE_SIZE))
			  : std::nullopt;
	return key ? Result<Bytes>(std::move(*key))
	           : Result<Bytes>(Error{"cipher: a segment key of layer " + std::to_string(layer.value) +
	                                 " does not open under its secret"});
}

Result<Bytes> AeadCipher::seal(ByteView key, uint32_t piece, ByteView plain){
	const std::optional<Secret> k = secret_in(key);
	if (!k || plain.size() + overhead() > PIECE_SIZE){
		return Error{"cipher: piece " + std::to_string(piece) + " cannot be sealed"};
	}
	return aead_seal(pieces_, *k, counter_nonce(piece), plain);
}

Result<Bytes> AeadCipher::open(ByteView key, uint32_t piece, ByteView sealed){
	const std::optional<Secret> k = secret_in(key);
	std::optional<Bytes> plain = k && sealed.size() <= PIECE_SIZE
	                                 ? aead_open(pieces_, *k, counter_nonce(piece), sealed)
	                                 : std::nullopt;
	return plain ? Result<Bytes>(std::move(*plain))
	             : Result<Bytes>(Error{"cipher: piece " + std::to_string(piece) + " does not open"});
}

}  // namespace gfs
