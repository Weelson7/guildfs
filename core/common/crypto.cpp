#include "common/crypto.hpp"

#include <sodium.h>

#include <algorithm>
#include <climits>
#include <iterator>
#include <mutex>
#include <optional>
#include <set>
#include <utility>

#include "common/assert.hpp"
#include "common/parallel.hpp"

namespace gfs{

namespace{

static_assert(SIGNATURE_SIZE == crypto_sign_BYTES);
static_assert(SECRET_KEY_SIZE == crypto_sign_SECRETKEYBYTES);
static_assert(SEED_SIZE == crypto_sign_SEEDBYTES);
static_assert(ID_SIZE == crypto_sign_PUBLICKEYBYTES);
static_assert(ID_SIZE == crypto_generichash_BYTES);
static_assert(SECRET_SIZE == crypto_aead_xchacha20poly1305_ietf_KEYBYTES);
static_assert(AEAD_NONCE_SIZE == crypto_aead_xchacha20poly1305_ietf_NPUBBYTES);
static_assert(AEAD_TAG_SIZE == crypto_aead_xchacha20poly1305_ietf_ABYTES);
static_assert(SECRET_SIZE == crypto_aead_aegis256_KEYBYTES && AEGIS_TAG_SIZE == crypto_aead_aegis256_ABYTES &&
              AEAD_NONCE_SIZE <= crypto_aead_aegis256_NPUBBYTES);
static_assert(ID_SIZE == crypto_kx_PUBLICKEYBYTES && SECRET_SIZE == crypto_kx_SESSIONKEYBYTES);

// sodium_init is idempotent and thread-safe, and must run before any other libsodium call
void ready() { GFS_ASSERT(sodium_init() >= 0, "libsodium failed to initialise"); }

// the domain tag and its length prefix the message, so two domains never give equal input
Bytes tagged(std::string_view domain, ByteView message){
	GFS_ASSERT(domain.size() <= MAX_DOMAIN_TAG, "signature domain tag too long");
	ready();
	Bytes out;
	out.reserve(1 + domain.size() + message.size());
	out.push_back(static_cast<std::byte>(static_cast<uint8_t>(domain.size())));
	std::ranges::copy(std::as_bytes(std::span(domain)), std::back_inserter(out));
	out.insert(out.end(), message.begin(), message.end());
	return out;
}

// libsodium takes unsigned char, std::byte reaches it through void* (see .clang-tidy)
const unsigned char *as_uchar(ByteView bytes){
	return static_cast<const unsigned char *>(static_cast<const void *>(bytes.data()));
}

// never null, as libsodium asks even for no bytes: an empty span points at a spare byte
unsigned char *writable(std::span<std::byte> bytes){
	static std::byte none{};
	return static_cast<unsigned char *>(static_cast<void *>(bytes.empty() ? &none : bytes.data()));
}

// hash under `domain` of a size then a list of piece hashes
Hash listed_hash(std::string_view domain, uint64_t size, std::span<const Hash> pieces){
	const Nonce size_le = counter_nonce(size);
	const ByteView size_bytes = std::as_bytes(std::span(size_le)).first(sizeof(uint64_t));
	Bytes message(size_bytes.begin(), size_bytes.end());
	std::ranges::for_each(pieces, [&message](const Hash &h){
		std::ranges::copy(std::as_bytes(std::span(h.bytes)), std::back_inserter(message));
	});
	return hash_bytes(tagged(domain, message));
}

}  // namespace

Hash hash_bytes(ByteView bytes){
	ready();
	Hash out;
	GFS_ASSERT(crypto_generichash(out.bytes.data(), out.bytes.size(), as_uchar(bytes), bytes.size(), nullptr,
	                              0) == 0,
	           "crypto_generichash failed");
	return out;
}

// each thread writes the hashes of the pieces it takes
std::vector<Hash> piece_hashes(ByteView unit, size_t threads){
	std::vector<Hash> out((unit.size() + PIECE_SIZE - 1) / PIECE_SIZE);
	for_each_parallel(out.size(), threads, [&](size_t i){
		const uint64_t at = i * PIECE_SIZE;
		out[i] = hash_bytes(unit.subspan(at, std::min<uint64_t>(PIECE_SIZE, unit.size() - at)));
	});
	return out;
}

UnitId unit_id(uint64_t size, std::span<const Hash> pieces){
	return UnitId{.bytes = listed_hash("guildfs unit", size, pieces).bytes};
}

UnitId unit_id(ByteView unit, size_t threads) { return unit_id(unit.size(), piece_hashes(unit, threads)); }

Hash content_hash(ByteView bytes){
	return listed_hash("guildfs content", bytes.size(), piece_hashes(bytes));
}

// same hash as of tagged(domain, message), fed in three parts so a large message is not copied
Hash keyed_hash(const Secret &key, std::string_view domain, ByteView message){
	GFS_ASSERT(domain.size() <= MAX_DOMAIN_TAG, "signature domain tag too long");
	ready();
	const auto length = static_cast<unsigned char>(domain.size());
	crypto_generichash_state state;
	Hash out;
	crypto_generichash_init(&state, key.data(), key.size(), out.bytes.size());
	crypto_generichash_update(&state, &length, 1);
	crypto_generichash_update(&state, as_uchar(std::as_bytes(std::span(domain))), domain.size());
	crypto_generichash_update(&state, as_uchar(message), message.size());
	crypto_generichash_final(&state, out.bytes.data(), out.bytes.size());
	return out;
}

// room for the tag is reserved first, so the plain bytes are copied once, not again on resize
Bytes aead_seal(Aead aead, const Secret &key, const Nonce &nonce, ByteView plain){
	Bytes out;
	out.reserve(plain.size() + tag_size(aead));
	out.assign(plain.begin(), plain.end());
	out.resize(plain.size() + tag_size(aead));
	const std::span<std::byte> all(out);
	aead_seal_in_place(aead, key, nonce, {.data = all.first(plain.size()), .tag = all.subspan(plain.size())});
	return out;
}

std::optional<Bytes> aead_open(Aead aead, const Secret &key, const Nonce &nonce, ByteView sealed){
	if (sealed.size() < tag_size(aead)){
		return std::nullopt;
	}
	Bytes out(sealed.begin(), sealed.end());
	const size_t size = out.size() - tag_size(aead);
	const std::span<std::byte> all(out);
	const bool ok = aead_open_in_place(aead, key, nonce, {.data = all.first(size), .tag = all.subspan(size)});
	out.resize(size);
	return ok ? std::optional<Bytes>(std::move(out)) : std::nullopt;
}

void aead_seal_in_place(Aead aead, const Secret &key, const Nonce &nonce, InPlace bytes){
	ready();
	GFS_ASSERT(bytes.tag.size() == tag_size(aead), "a tag of another size than its primitive's");
	std::array<uint8_t, crypto_aead_aegis256_NPUBBYTES> wide{};
	std::ranges::copy(nonce, wide.begin());
	const auto seal = aead == Aead::xchacha ? crypto_aead_xchacha20poly1305_ietf_encrypt_detached
	                                        : crypto_aead_aegis256_encrypt_detached;
	GFS_ASSERT(seal(writable(bytes.data), writable(bytes.tag), nullptr, writable(bytes.data),
	                bytes.data.size(), nullptr, 0, nullptr, wide.data(), key.data()) == 0,
	           "sealing failed");
}

bool aead_open_in_place(Aead aead, const Secret &key, const Nonce &nonce, InPlace bytes){
	ready();
	std::array<uint8_t, crypto_aead_aegis256_NPUBBYTES> wide{};
	std::ranges::copy(nonce, wide.begin());
	const auto open = aead == Aead::xchacha ? crypto_aead_xchacha20poly1305_ietf_decrypt_detached
	                                        : crypto_aead_aegis256_decrypt_detached;
	return bytes.tag.size() == tag_size(aead) &&
	       open(writable(bytes.data), nullptr, writable(bytes.data), bytes.data.size(), as_uchar(bytes.tag),
	            nullptr, 0, wide.data(), key.data()) == 0;
}

Nonce counter_nonce(uint64_t n){
	Nonce out{};
	for (size_t i = 0; i < sizeof(uint64_t); ++i){
		out[i] = static_cast<uint8_t>(n >> (CHAR_BIT * i));
	}
	return out;
}

KxPair kx_pair(){
	ready();
	KxPair pair;
	GFS_ASSERT(crypto_kx_keypair(pair.public_key.data(), pair.secret_key.data()) == 0,
	           "crypto_kx_keypair failed");
	return pair;
}

std::optional<SessionKeys> session_keys(const KxPair &mine, const std::array<uint8_t, ID_SIZE> &theirs,
                                        bool initiator){
	ready();
	SessionKeys keys;
	const auto derive = initiator ? crypto_kx_client_session_keys : crypto_kx_server_session_keys;
	const int rc = derive(keys.receive.data(), keys.send.data(), mine.public_key.data(),
	                      mine.secret_key.data(), theirs.data());
	return rc == 0 ? std::optional<SessionKeys>(keys) : std::nullopt;
}

void random_bytes(std::span<uint8_t> out){
	ready();
	randombytes_buf(out.data(), out.size());
}

KeyPair key_pair_from_seed(const std::array<uint8_t, SEED_SIZE> &seed){
	ready();
	KeyPair pair;
	GFS_ASSERT(
		crypto_sign_seed_keypair(pair.public_key.bytes.data(), pair.secret_key.data(), seed.data()) == 0,
		"crypto_sign_seed_keypair failed");
	return pair;
}

Signature sign(const KeyPair &signer, std::string_view domain, ByteView message){
	const Bytes input = tagged(domain, message);
	Signature out{};
	GFS_ASSERT(crypto_sign_detached(out.data(), nullptr, as_uchar(input), input.size(),
	                                signer.secret_key.data()) == 0,
	           "crypto_sign_detached failed");
	return out;
}

// a signature found valid stays valid: it is remembered by the hash of what was signed, its signer
// and itself, and found there the next time; once full, any one remembered makes room
bool signature_valid(const PeerId &signer, std::string_view domain, ByteView message,
                     const Signature &signature){
	static std::mutex mutex;
	static std::set<Hash> valid;
	const Bytes input = tagged(domain, message);
	Bytes all = input;
	std::ranges::copy(std::as_bytes(std::span(signer.bytes)), std::back_inserter(all));
	std::ranges::copy(std::as_bytes(std::span(signature)), std::back_inserter(all));
	const Hash seen = hash_bytes(all);
	std::unique_lock lock(mutex);
	if (valid.contains(seen)){
		return true;
	}
	lock.unlock();
	if (crypto_sign_verify_detached(signature.data(), as_uchar(input), input.size(), signer.bytes.data()) !=
	    0){
		return false;
	}
	lock.lock();
	valid.erase(valid.begin(),
	            valid.size() < SIGNATURE_CACHE_ENTRIES ? valid.begin() : std::next(valid.begin()));
	valid.insert(seen);
	return true;
}

}  // namespace gfs
