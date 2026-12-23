#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "common/crypto.hpp"
#include "support/fixtures.hpp"

namespace{

std::string hex(std::span<const uint8_t> bytes){
	static constexpr std::string_view digits = "0123456789abcdef";
	std::string out;
	for (const uint8_t b : bytes){
		out += digits[b >> 4U];
		out += digits[b & 0xFU];
	}
	return out;
}

std::array<uint8_t, gfs::SEED_SIZE> rfc8032_seed(){
	const std::string seed = "9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60";
	std::array<uint8_t, gfs::SEED_SIZE> out{};
	for (size_t i = 0; i < out.size(); ++i){
		out[i] = static_cast<uint8_t>(std::stoul(seed.substr(2 * i, 2), nullptr, 16));
	}
	return out;
}

}  // namespace

TEST_CASE("hash_bytes is BLAKE2b-256"){
	CHECK(hex(gfs::hash_bytes({}).bytes) ==
	      "0e5751c026e543b2e8ab2eb06099daa1d1e5df47778f7787faab45cdf12fe3a8");
	CHECK(gfs::hash_bytes(gfs::test::text("a")) != gfs::hash_bytes(gfs::test::text("b")));
}

TEST_CASE("key pairs derive from their seed as RFC 8032 specifies"){
	const gfs::KeyPair pair = gfs::key_pair_from_seed(rfc8032_seed());
	CHECK(hex(pair.public_key.bytes) == "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a");
	CHECK(gfs::key_pair_from_seed(rfc8032_seed()).public_key == pair.public_key);
}

TEST_CASE("a signature verifies only for its signer, domain and message"){
	const gfs::KeyPair alice = gfs::test::keys(1);
	const gfs::KeyPair bob = gfs::test::keys(2);
	const gfs::Bytes message = gfs::test::text("grant read");
	const gfs::Signature s = gfs::sign(alice, "test", message);
	CHECK(gfs::signature_valid(alice.public_key, "test", message, s));
	CHECK_FALSE(gfs::signature_valid(bob.public_key, "test", message, s));
	CHECK_FALSE(gfs::signature_valid(alice.public_key, "other", message, s));
	CHECK_FALSE(gfs::signature_valid(alice.public_key, "test", gfs::test::text("grant all"), s));
	gfs::Signature flipped = s;
	flipped[0] ^= 1U;
	CHECK_FALSE(gfs::signature_valid(alice.public_key, "test", message, flipped));
	// a check remembered as valid answers for nothing else, and a refused one is checked again
	CHECK(gfs::signature_valid(alice.public_key, "test", message, s));
	CHECK_FALSE(gfs::signature_valid(bob.public_key, "test", message, s));
	CHECK_FALSE(gfs::signature_valid(alice.public_key, "test", message, flipped));
}

TEST_CASE("a domain tag cannot be shifted into the message"){
	const gfs::KeyPair alice = gfs::test::keys(1);
	const gfs::Signature s = gfs::sign(alice, "ab", gfs::test::text("c"));
	CHECK_FALSE(gfs::signature_valid(alice.public_key, "a", gfs::test::text("bc"), s));
}

TEST_CASE("a keyed hash depends on its key and domain; a sealed message opens only as sealed"){
	gfs::Secret key{};
	key[0] = 1;
	gfs::Secret other = key;
	other[1] = 2;
	const gfs::Bytes message = gfs::test::text("segment");
	CHECK(gfs::keyed_hash(key, "d", message) == gfs::keyed_hash(key, "d", message));
	CHECK(gfs::keyed_hash(key, "d", message) != gfs::keyed_hash(other, "d", message));
	CHECK(gfs::keyed_hash(key, "d", message) != gfs::keyed_hash(key, "e", message));
	CHECK(gfs::keyed_hash(key, "d", message) != gfs::hash_bytes(message));
	// keyed BLAKE2b-256 of the tag's length, the tag, then the message, as before it was streamed
	CHECK(hex(gfs::keyed_hash(key, "d", message).bytes) ==
	      "d70339e68aab365fb7c01fad930adb1d1d82e4a8f65d8ed3fa7fe8b364ea033d");
	const gfs::Nonce nonce = gfs::counter_nonce(0x0102);
	CHECK(nonce[0] == 0x02);
	CHECK(nonce[1] == 0x01);
	CHECK(nonce[8] == 0);
	for (const gfs::Aead aead : {gfs::Aead::xchacha, gfs::Aead::aegis}){
		const gfs::Bytes sealed = gfs::aead_seal(aead, key, nonce, message);
		CHECK(sealed.size() == message.size() + gfs::tag_size(aead));
		CHECK(gfs::aead_open(aead, key, nonce, sealed).value_or(gfs::Bytes{}) == message);
		CHECK_FALSE(gfs::aead_open(aead, other, nonce, sealed).has_value());
		CHECK_FALSE(gfs::aead_open(aead, key, gfs::counter_nonce(1), sealed).has_value());
		gfs::Bytes flipped = sealed;
		flipped[0] ^= std::byte{1};
		CHECK_FALSE(gfs::aead_open(aead, key, nonce, flipped).has_value());
		CHECK_FALSE(gfs::aead_open(aead, key, nonce, gfs::Bytes(gfs::tag_size(aead) - 1)).has_value());
	}
	CHECK(gfs::aead_seal(gfs::Aead::xchacha, key, nonce, message) !=
	      gfs::aead_seal(gfs::Aead::aegis, key, nonce, message));
}

TEST_CASE("a content hash is the same whether its pieces were hashed on one thread or several"){
	const gfs::Bytes data = gfs::test::pattern(3 * gfs::PIECE_SIZE + 5);
	std::vector<gfs::Hash> one_by_one;
	for (uint64_t at = 0; at < data.size(); at += gfs::PIECE_SIZE){
		one_by_one.push_back(gfs::hash_bytes(
			gfs::ByteView(data).subspan(at, std::min<uint64_t>(gfs::PIECE_SIZE, data.size() - at))));
	}
	CHECK(gfs::piece_hashes(data) == one_by_one);
	CHECK(gfs::piece_hashes(data, 1) == one_by_one);
	CHECK(gfs::unit_id(data, 1) == gfs::unit_id(data));
	// computed one piece after the other, outside this code
	CHECK(hex(gfs::content_hash(data).bytes) ==
	      "d7c24363dfc9d77085e298ad9efb45578da7bbad5c78f69b309911cc72fc24bb");
	CHECK(gfs::content_hash(data) != gfs::Hash{.bytes = gfs::unit_id(data).bytes});
	gfs::Bytes changed = data;
	changed.back() ^= std::byte{1};
	CHECK(gfs::content_hash(changed) != gfs::content_hash(data));
}

TEST_CASE("both ends of a key exchange derive the same key for each direction"){
	const gfs::KxPair a = gfs::kx_pair();
	const gfs::KxPair b = gfs::kx_pair();
	const auto ab = gfs::session_keys(a, b.public_key, true);
	const auto ba = gfs::session_keys(b, a.public_key, false);
	REQUIRE((ab.has_value() && ba.has_value()));
	const gfs::SessionKeys a_keys = ab.value_or(gfs::SessionKeys{});
	const gfs::SessionKeys b_keys = ba.value_or(gfs::SessionKeys{});
	CHECK(a_keys.send == b_keys.receive);
	CHECK(a_keys.receive == b_keys.send);
	CHECK(a_keys.send != a_keys.receive);
	CHECK_FALSE(gfs::session_keys(b, {}, false).has_value());
}
