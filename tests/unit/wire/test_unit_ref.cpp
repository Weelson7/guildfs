#include <doctest/doctest.h>

#include "support/fixtures.hpp"
#include "wire/unit_ref.hpp"

namespace{

gfs::UnitRef sample(){
	gfs::UnitId id;
	id.bytes[0] = 7;
	id.bytes[gfs::ID_SIZE - 1] = 0x31;
	return gfs::UnitRef{.layer = {0x01020304}, .id = id};
}

}  // namespace

TEST_CASE("unit reference round-trips"){
	gfs::Bytes out;
	gfs::encode_unit_ref(sample(), out);
	REQUIRE(out.size() == gfs::UNIT_REF_SIZE);
	const auto back = gfs::decode_unit_ref(out);
	REQUIRE(back.ok());
	CHECK(back.value() == sample());
}

TEST_CASE("unit reference layout is little-endian and pinned"){
	gfs::Bytes out;
	gfs::encode_unit_ref(sample(), out);
	CHECK(out[0] == std::byte{0x04});
	CHECK(out[3] == std::byte{0x01});
	CHECK(out[4] == std::byte{7});
	CHECK(out[gfs::UNIT_REF_SIZE - 1] == std::byte{0x31});
}

TEST_CASE("decoding reads only the reference and ignores what follows"){
	gfs::Bytes out;
	gfs::encode_unit_ref(sample(), out);
	out.push_back(std::byte{0xAA});
	const auto back = gfs::decode_unit_ref(out);
	REQUIRE(back.ok());
	CHECK(back.value() == sample());
}

TEST_CASE("every truncation is rejected"){
	gfs::Bytes out;
	gfs::encode_unit_ref(sample(), out);
	for (size_t size = 0; size < gfs::UNIT_REF_SIZE; ++size){
		const auto back = gfs::decode_unit_ref(gfs::ByteView(out).first(size));
		REQUIRE_FALSE(back.ok());
		CHECK(back.error().message.find("truncated") != std::string::npos);
	}
}

TEST_CASE("a unit's pieces round-trip, and only under the id they make"){
	const gfs::Bytes unit = gfs::test::pattern(gfs::PIECE_SIZE + 10);
	const gfs::UnitPieces pieces{.size = unit.size(), .hashes = gfs::piece_hashes(unit)};
	REQUIRE(pieces.hashes.size() == 2);
	const gfs::UnitId id = gfs::unit_id(unit);
	CHECK(id == gfs::unit_id(pieces.size, pieces.hashes));
	const gfs::Bytes encoded = gfs::encode_pieces(pieces);
	const auto back = gfs::decode_pieces(encoded, id);
	REQUIRE(back.ok());
	CHECK(back.value().hashes == pieces.hashes);
	CHECK(gfs::decode_pieces(encoded, sample().id).error().message.find("do not match") != std::string::npos);
	CHECK_FALSE(gfs::decode_pieces(gfs::ByteView(encoded).first(encoded.size() - 1), id).ok());
	CHECK_FALSE(gfs::decode_pieces(gfs::test::text("\xff\xff\xff\xff\xff\xff\xff\x7f"), id).ok());
	CHECK(gfs::unit_id(gfs::Bytes{}) == gfs::unit_id(0, {}));
}
