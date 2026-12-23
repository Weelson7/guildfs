// ICodec conformance (Architecture §3, §5.3): every implementation is listed in implementations()
// and must pass every case unmodified
#include <doctest/doctest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <string_view>
#include <vector>

#include "codec/api.hpp"
#include "codec/lz4/lz4.hpp"
#include "codec/raw/raw.hpp"
#include "common/config.hpp"
#include "support/fixtures.hpp"

namespace{

struct Implementation{
	std::string_view name;
	gfs::CodecId id;
	std::function<std::unique_ptr<gfs::ICodec>()> make;
};

std::vector<Implementation> implementations(){
	return {{"raw", gfs::CodecId::raw, [] { return std::make_unique<gfs::RawCodec>(); }},
	        {"lz4", gfs::CodecId::lz4, [] { return std::make_unique<gfs::Lz4Codec>(); }}};
}

// bytes with no repetition a codec could find
gfs::Bytes random_bytes(size_t size){
	std::mt19937_64 rng(size);
	gfs::Bytes out(size);
	for (std::byte &b : out){
		b = static_cast<std::byte>(rng());
	}
	return out;
}

// the same words again and again
gfs::Bytes words(size_t size){
	const std::string_view text = "the guild keeps every file it is given across its members ";
	gfs::Bytes out(size);
	for (size_t i = 0; i < size; ++i){
		out[i] = static_cast<std::byte>(text[i % text.size()]);
	}
	return out;
}

}  // namespace

TEST_CASE("codec conformance: stable id, deterministic encode, exact round trip"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto codec = impl.make();
		CHECK(codec->id() == impl.id);
		for (const size_t size : {0UL, 1UL, 1000UL, 1'000'003UL}){
			const gfs::Bytes data = gfs::test::pattern(size);
			const auto a = codec->encode(data);
			const auto b = codec->encode(data);
			REQUIRE(a.ok());
			REQUIRE(b.ok());
			CHECK(a.value() == b.value());
			const auto back = codec->decode(a.value(), size);
			REQUIRE(back.ok());
			CHECK(back.value() == data);
		}
	}
}

TEST_CASE("codec conformance: never decodes beyond max_bytes"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto codec = impl.make();
		const auto encoded = codec->encode(gfs::test::pattern(100));
		REQUIRE(encoded.ok());
		const auto back = codec->decode(encoded.value(), 99);
		REQUIRE_FALSE(back.ok());
		CHECK_FALSE(back.error().message.empty());
	}
}

TEST_CASE("codec conformance: incompressible, compressible and piece-sized data round trip"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto codec = impl.make();
		for (const uint64_t size : {uint64_t{0}, gfs::PIECE_SIZE - 1, gfs::PIECE_SIZE, gfs::PIECE_SIZE + 1}){
			for (const gfs::Bytes &data : {random_bytes(size), words(size), gfs::Bytes(size)}){
				const auto encoded = codec->encode(data);
				REQUIRE(encoded.ok());
				const auto back = codec->decode(encoded.value(), size);
				REQUIRE(back.ok());
				CHECK(back.value() == data);
			}
		}
	}
}
