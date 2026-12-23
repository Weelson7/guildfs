#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <limits>
#include <vector>

#include "support/fixtures.hpp"
#include "wire/bytes.hpp"

namespace{

gfs::Bytes raw(std::initializer_list<uint8_t> values){
	gfs::Bytes out;
	for (const uint8_t v : values){
		out.push_back(static_cast<std::byte>(v));
	}
	return out;
}

}  // namespace

TEST_CASE("integers, varints, blobs and fixed fields round-trip"){
	gfs::Bytes out;
	gfs::Writer w(out);
	w.u8(0xAB);
	w.u32(0x01020304);
	w.u64(0x1112131415161718ULL);
	const std::vector<uint64_t> varints{
		0, 1, 127, 128, 300, 1ULL << 35U, std::numeric_limits<uint64_t>::max()};
	for (const uint64_t v : varints){
		w.varint(v);
	}
	w.blob(gfs::test::text("blob"));
	w.fixed(gfs::test::text("xy"));
	CHECK(out[1] == std::byte{0x04});

	gfs::Reader r(out);
	CHECK(r.u8() == 0xAB);
	CHECK(r.u32() == 0x01020304);
	CHECK(r.u64() == 0x1112131415161718ULL);
	for (const uint64_t v : varints){
		CHECK(r.varint() == v);
	}
	const gfs::ByteView blob = r.blob(10);
	CHECK(gfs::Bytes(blob.begin(), blob.end()) == gfs::test::text("blob"));
	const gfs::ByteView xy = r.fixed(2);
	CHECK(gfs::Bytes(xy.begin(), xy.end()) == gfs::test::text("xy"));
	CHECK(r.at_end());
}

TEST_CASE("a blob and a fixed field read back exactly"){
	gfs::Bytes out;
	gfs::Writer w(out);
	w.blob(gfs::test::text("blob"));
	w.fixed(gfs::test::text("xy"));
	gfs::Reader r(out);
	const gfs::ByteView blob = r.blob(4);
	CHECK(gfs::Bytes(blob.begin(), blob.end()) == gfs::test::text("blob"));
	std::array<uint8_t, 2> xy{};
	r.fill(xy);
	CHECK(xy == std::array<uint8_t, 2>{'x', 'y'});
	CHECK(r.at_end());
	CHECK(r.remaining() == 0);
}

TEST_CASE("every overrun fails the reader and every later read returns zeros"){
	const gfs::Bytes three = raw({1, 2, 3});
	gfs::Reader r(three);
	CHECK(r.u32() == 0);
	CHECK_FALSE(r.ok());
	CHECK(r.u8() == 0);
	CHECK(r.u64() == 0);
	CHECK(r.varint() == 0);
	CHECK(r.fixed(1).empty());
	std::array<uint8_t, 2> out{9, 9};
	r.fill(out);
	CHECK(out == std::array<uint8_t, 2>{0, 0});
	CHECK_FALSE(r.at_end());
}

TEST_CASE("non-canonical, overlong and overflowing varints are rejected"){
	for (const gfs::Bytes &bad : {raw({0x80, 0x00}), raw({0x81, 0x80, 0x00}), raw({0x80}),
	                              raw({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x02}),
	                              raw({0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x01})}){
		gfs::Reader r(bad);
		CHECK(r.varint() == 0);
		CHECK_FALSE(r.ok());
	}
	const gfs::Bytes max = raw({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01});
	gfs::Reader r(max);
	CHECK(r.varint() == std::numeric_limits<uint64_t>::max());
	CHECK(r.at_end());
}

TEST_CASE("a blob longer than its limit is rejected"){
	gfs::Bytes out;
	gfs::Writer w(out);
	w.blob(gfs::test::text("five!"));
	gfs::Reader r(out);
	CHECK(r.blob(4).empty());
	CHECK_FALSE(r.ok());
	gfs::Reader explicit_fail(out);
	explicit_fail.fail();
	CHECK_FALSE(explicit_fail.ok());
	CHECK(explicit_fail.position() == 0);
}
