// AeadCipher beyond the cipher conformance suite: a layer without a secret, a wrong key and what
// a sealed piece looks like
#include <doctest/doctest.h>

#include <map>
#include <string>

#include "cipher/aead/aead.hpp"
#include "support/fixtures.hpp"

namespace{

constexpr gfs::LayerId LAYER{3};

gfs::AeadCipher with_secret(uint8_t first){
	gfs::Secret secret{};
	secret[0] = first;
	return gfs::AeadCipher(gfs::Aead::xchacha, std::map<gfs::LayerId, gfs::Secret>{{LAYER, secret}});
}

bool mentions(const gfs::Error &e, std::string_view text){
	return e.message.find(text) != std::string::npos;
}

}  // namespace

TEST_CASE("aead cipher: a layer without a secret is neither written nor read"){
	gfs::AeadCipher cipher = with_secret(1);
	CHECK(mentions(cipher.key_for(gfs::LayerId{4}, gfs::test::pattern(10), 0).error(),
	               "no secret for layer 4"));
	const auto key = cipher.key_for(LAYER, gfs::test::pattern(10), 0);
	REQUIRE(key.ok());
	CHECK(mentions(cipher.unwrap(gfs::LayerId{4}, key.value().wrapped).error(), "no secret"));
	// another guild's secret does not open the key, nor does a key cut short
	gfs::AeadCipher other = with_secret(2);
	CHECK(mentions(other.unwrap(LAYER, key.value().wrapped).error(), "does not open"));
	CHECK_FALSE(cipher.unwrap(LAYER, gfs::ByteView(key.value().wrapped).first(10)).ok());
}

TEST_CASE("aead cipher: one key seals one byte stream under one primitive"){
	// defects.md 37: the same segment written with another codec, or sealed by the other primitive,
	// takes another key, so no nonce repeats under a key
	const gfs::Bytes plain = gfs::test::pattern(1000);
	gfs::AeadCipher cipher = with_secret(1);
	const gfs::Bytes raw = cipher.key_for(LAYER, plain, 0).value().key;
	CHECK(raw == cipher.key_for(LAYER, plain, 0).value().key);
	CHECK(raw != cipher.key_for(LAYER, plain, 1).value().key);
	gfs::Secret secret{};
	secret[0] = 1;  // with_secret(1)'s
	gfs::AeadCipher aegis(gfs::Aead::aegis, std::map<gfs::LayerId, gfs::Secret>{{LAYER, secret}});
	CHECK(raw != aegis.key_for(LAYER, plain, 0).value().key);
}

TEST_CASE("aead cipher: a sealed piece hides its bytes, opens under its index only, and is checked"){
	gfs::AeadCipher cipher = with_secret(1);
	const gfs::Bytes plain = gfs::test::pattern(1000);
	const auto key = cipher.key_for(LAYER, plain, 0);
	REQUIRE(key.ok());
	CHECK(key.value().check != gfs::hash_bytes(plain));  // the manifest does not name the plaintext
	CHECK(key.value().key != with_secret(2).key_for(LAYER, plain, 0).value().key);
	const gfs::Bytes sealed = cipher.seal(key.value().key, 4, plain).value();
	CHECK(sealed.size() == plain.size() + gfs::AEAD_TAG_SIZE);
	CHECK(gfs::Bytes(sealed.begin(), sealed.begin() + 1000) != plain);
	CHECK(mentions(cipher.open(key.value().key, 5, sealed).error(), "piece 5 does not open"));
	gfs::Bytes flipped = sealed;
	flipped[10] ^= std::byte{1};
	CHECK_FALSE(cipher.open(key.value().key, 4, flipped).ok());
	CHECK_FALSE(cipher.open(gfs::test::pattern(5), 4, sealed).ok());
	CHECK_FALSE(cipher.seal(gfs::test::pattern(5), 4, plain).ok());
	CHECK(mentions(cipher.seal(key.value().key, 0, gfs::test::pattern(gfs::PIECE_SIZE)).error(),
	               "cannot be sealed"));
}
