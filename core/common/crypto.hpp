// hashing, signatures and encryption, through libsodium only (Architecture §2)
// BLAKE2b-256 hashes, Ed25519 signatures, XChaCha20-Poly1305 or AEGIS-256 sealing, X25519 sessions
// stateless and callable from any thread
// every message is signed or keyed under a domain tag, so one format cannot be replayed as another
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "common/config.hpp"
#include "common/types.hpp"

namespace gfs{

using Hash = Id32<struct HashTag>;
using Signature = std::array<uint8_t, SIGNATURE_SIZE>;

struct KeyPair{
	PeerId public_key;
	std::array<uint8_t, SECRET_KEY_SIZE> secret_key{};
};

[[nodiscard]] Hash hash_bytes(ByteView bytes);

// hash of each PIECE_SIZE piece of `unit`, the last one shorter (Architecture §5.3)
[[nodiscard]] std::vector<Hash> piece_hashes(ByteView unit, size_t threads = PIECE_THREADS);
// a unit's id: the hash of its size and piece hashes, so a piece checks against it once the list does
[[nodiscard]] UnitId unit_id(uint64_t size, std::span<const Hash> pieces);
[[nodiscard]] UnitId unit_id(ByteView unit, size_t threads = PIECE_THREADS);
// the same over a segment's plaintext, under its own domain; the result does not depend on the cores
[[nodiscard]] Hash content_hash(ByteView bytes);

// a unit's size and piece hashes, checked against its id before any piece is checked against them
struct UnitPieces{
	uint64_t size = 0;
	std::vector<Hash> hashes;
};

// a symmetric key: a layer's secret, a segment's key or one direction of a session
using Secret = std::array<uint8_t, SECRET_SIZE>;
using Nonce = std::array<uint8_t, AEAD_NONCE_SIZE>;

// BLAKE2b-256 keyed with `key` under a domain tag, only a holder of the key can compute it
[[nodiscard]] Hash keyed_hash(const Secret &key, std::string_view domain, ByteView message);

// what seals: XChaCha20-Poly1305, or AEGIS-256, several times faster with AES in hardware
// (decisions.md, 2026-11-24). AEGIS's nonce is ours, then zeros.
enum class Aead : uint8_t { xchacha, aegis };
[[nodiscard]] constexpr size_t tag_size(Aead aead){
	return aead == Aead::xchacha ? AEAD_TAG_SIZE : AEGIS_TAG_SIZE;
}
// sealed bytes are the ciphertext then its tag; open gives nothing for bytes not sealed under that
// key and nonce. A nonce is never used twice with a key.
[[nodiscard]] Bytes aead_seal(Aead aead, const Secret &key, const Nonce &nonce, ByteView plain);
[[nodiscard]] std::optional<Bytes> aead_open(Aead aead, const Secret &key, const Nonce &nonce,
                                             ByteView sealed);
// the same in place: `data` becomes ciphertext, `tag` its tag; open changes `data` only if `tag` holds
struct InPlace{
	std::span<std::byte> data;
	std::span<std::byte> tag;
};
void aead_seal_in_place(Aead aead, const Secret &key, const Nonce &nonce, InPlace bytes);
[[nodiscard]] bool aead_open_in_place(Aead aead, const Secret &key, const Nonce &nonce, InPlace bytes);
// nonce of message `n` of a stream: the counter, little endian, then zeros
[[nodiscard]] Nonce counter_nonce(uint64_t n);

// a fresh X25519 pair for one session; both sides derive the same key per direction, or nothing
// for a public key that is not a point
struct KxPair{
	std::array<uint8_t, ID_SIZE> public_key{};
	Secret secret_key{};
};
struct SessionKeys{
	Secret send{};
	Secret receive{};
};
[[nodiscard]] KxPair kx_pair();
[[nodiscard]] std::optional<SessionKeys> session_keys(const KxPair &mine,
                                                      const std::array<uint8_t, ID_SIZE> &theirs,
                                                      bool initiator);

// unpredictable bytes from the OS, for nonces, never for what must be reproducible (Instructions §5)
void random_bytes(std::span<uint8_t> out);

// key pair of a seed, the same seed always gives the same pair (Instructions §5)
[[nodiscard]] KeyPair key_pair_from_seed(const std::array<uint8_t, SEED_SIZE> &seed);

[[nodiscard]] Signature sign(const KeyPair &signer, std::string_view domain, ByteView message);
[[nodiscard]] bool signature_valid(const PeerId &signer, std::string_view domain, ByteView message,
                                   const Signature &signature);

}  // namespace gfs
