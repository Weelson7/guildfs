#include <doctest/doctest.h>

#include <vector>

#include "common/types.hpp"
#include "support/fixtures.hpp"

using gfs::test::peer;

TEST_CASE("short_hex prints the first bytes in lowercase hex"){
	gfs::PeerId id;
	id.bytes[0] = 0x0a;
	id.bytes[1] = 0xff;
	id.bytes[3] = 0x10;
	id.bytes[4] = 0xee;
	CHECK(gfs::short_hex(id) == "0aff0010");
}

TEST_CASE("from_hex reads back what to_hex wrote, and nothing that is not lowercase hex pairs"){
	const gfs::Bytes bytes{std::byte{0x00}, std::byte{0x7f}, std::byte{0xa5}, std::byte{0xff}};
	CHECK(gfs::to_hex(bytes) == "007fa5ff");
	CHECK(gfs::from_hex("007fa5ff") == bytes);
	CHECK(gfs::from_hex("") == gfs::Bytes{});
	CHECK_FALSE(gfs::from_hex("007").has_value());
	CHECK_FALSE(gfs::from_hex("007F").has_value());
	CHECK_FALSE(gfs::from_hex("0x7f").has_value());
}

TEST_CASE("prefix64 reads the first eight bytes little-endian"){
	gfs::UnitId id;
	id.bytes[0] = 0x01;
	id.bytes[7] = 0x80;
	id.bytes[8] = 0xff;
	CHECK(gfs::prefix64(id) == 0x8000'0000'0000'0001ULL);
}

TEST_CASE("identifiers order by their bytes"){
	CHECK(peer(1) < peer(2));
	CHECK(peer(3) == peer(3));
	gfs::PeerId late;
	late.bytes[1] = 1;
	CHECK(peer(0) < late);
	CHECK(late < peer(1));
}

TEST_CASE("unit references order by layer, then id"){
	gfs::UnitId one;
	one.bytes[0] = 1;
	gfs::UnitId two;
	two.bytes[0] = 2;
	const gfs::UnitRef base{.layer = {1}, .id = one};
	const gfs::UnitRef later_id{.layer = {1}, .id = two};
	const gfs::UnitRef later_layer{.layer = {2}, .id = gfs::UnitId{}};
	CHECK(base < later_id);
	CHECK(later_id < later_layer);
	CHECK(base != later_id);
	CHECK(base == gfs::UnitRef(base));
	CHECK(gfs::LayerId{3} > gfs::LayerId{2});
	CHECK(gfs::describe(base) == "unit 1/01000000");
}
