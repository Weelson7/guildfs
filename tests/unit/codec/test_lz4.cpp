// Lz4Codec on hostile input: every malformed or lying encoding is refused with an error
#include <doctest/doctest.h>

#include <cstdint>
#include <limits>
#include <random>

#include "codec/lz4/lz4.hpp"
#include "common/config.hpp"
#include "support/fixtures.hpp"
#include "wire/bytes.hpp"

namespace{

constexpr uint64_t PLAIN_BYTES = 10'000;
constexpr uint32_t STORED = 1U << 31U;  // the size's flag of bytes kept as they are

// `encoded` with its size field set to `size`
gfs::Bytes announcing(const gfs::Bytes &encoded, uint32_t size){
	gfs::Bytes out;
	gfs::Writer(out).u32(size);
	out.insert(out.end(), encoded.begin() + sizeof(uint32_t), encoded.end());
	return out;
}

// whether decoding `in` with `max_bytes` fails with a message
bool refused(const gfs::Bytes &in, uint64_t max_bytes = PLAIN_BYTES){
	gfs::Lz4Codec codec;
	const auto out = codec.decode(in, max_bytes);
	return !out.ok() && !out.error().message.empty();
}

}  // namespace

TEST_CASE("lz4: a truncated encoding is refused"){
	gfs::Lz4Codec codec;
	const auto encoded = codec.encode(gfs::test::pattern(PLAIN_BYTES));
	REQUIRE(encoded.ok());
	const gfs::Bytes &e = encoded.value();
	CHECK(refused({}));
	CHECK(refused(gfs::Bytes(e.begin(), e.begin() + 3)));
	CHECK(refused(gfs::Bytes(e.begin(), e.begin() + sizeof(uint32_t))));
	CHECK(refused(gfs::Bytes(e.begin(), e.end() - 1)));
}

TEST_CASE("lz4: a size past max_bytes or LZ4's own limit is refused before allocating"){
	gfs::Lz4Codec codec;
	const auto encoded = codec.encode(gfs::test::pattern(PLAIN_BYTES));
	REQUIRE(encoded.ok());
	CHECK(refused(encoded.value(), PLAIN_BYTES - 1));
	const uint64_t any = std::numeric_limits<uint64_t>::max();
	CHECK(refused(announcing(encoded.value(), std::numeric_limits<uint32_t>::max()), any));
	// a block longer than any block of its announced size takes
	gfs::Bytes padded = encoded.value();
	padded.resize(padded.size() + PLAIN_BYTES);
	CHECK(refused(padded));
}

TEST_CASE("lz4: a size that lies in either direction is refused"){
	gfs::Lz4Codec codec;
	const auto encoded = codec.encode(gfs::test::pattern(PLAIN_BYTES));
	REQUIRE(encoded.ok());
	CHECK(refused(announcing(encoded.value(), PLAIN_BYTES + 1), PLAIN_BYTES + 1));
	CHECK(refused(announcing(encoded.value(), PLAIN_BYTES - 1)));
	CHECK(refused(announcing(encoded.value(), 0)));
	// a block announcing nothing, which no encoding makes: an empty segment is stored as is (fuzz_lz4)
	CHECK(refused(gfs::Bytes{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}, std::byte{0}}));
}

TEST_CASE("lz4: incompressible bytes are kept as they are, and a stored size that lies is refused"){
	std::mt19937_64 rng(5);
	gfs::Bytes plain(gfs::PIECE_SIZE);
	for (std::byte &b : plain){
		b = static_cast<std::byte>(rng());
	}
	gfs::Lz4Codec codec;
	const auto encoded = codec.encode(plain);
	REQUIRE(encoded.ok());
	REQUIRE(encoded.value().size() == plain.size() + sizeof(uint32_t));
	const uint32_t stored = STORED | static_cast<uint32_t>(plain.size());
	CHECK(announcing(encoded.value(), stored) == encoded.value());
	CHECK(refused(announcing(encoded.value(), stored + 1), gfs::PIECE_SIZE + 1));
	CHECK(refused(announcing(encoded.value(), stored - 1), gfs::PIECE_SIZE));
}

TEST_CASE("lz4: random blocks under a size within the limit are refused"){
	std::mt19937_64 rng(3);
	for (uint32_t i = 0; i < 1000; ++i){
		gfs::Bytes in;
		gfs::Writer(in).u32(static_cast<uint32_t>(rng() % PLAIN_BYTES));
		in.resize(in.size() + rng() % 64);
		for (size_t j = sizeof(uint32_t); j < in.size(); ++j){
			in[j] = static_cast<std::byte>(rng());
		}
		CHECK(refused(in));
	}
}
