// content-defined cuts (Architecture §5.3)
#include <doctest/doctest.h>

#include <algorithm>
#include <set>
#include <span>

#include "chunking/gear/gear.hpp"
#include "common/crypto.hpp"
#include "support/fixtures.hpp"

TEST_CASE("gear: segment boundaries follow the content, so an insertion moves only nearby ones"){
	constexpr uint64_t MIN = 4096;
	constexpr uint32_t BITS = 12;
	constexpr uint64_t MAX = 64 * gfs::KiB;
	const gfs::GearChunker gear(MIN, BITS);
	gfs::Bytes data;
	for (uint32_t i = 0; data.size() < gfs::MiB; ++i){
		const gfs::UnitId block = gfs::test::unit(i);
		const gfs::ByteView bytes = std::as_bytes(std::span(block.bytes));
		data.insert(data.end(), bytes.begin(), bytes.end());
	}
	const auto segments = [&](const gfs::Bytes &in){
		std::set<gfs::Hash> out;
		for (size_t at = 0; at < in.size();){
			const gfs::ByteView window = gfs::ByteView(in).subspan(at, std::min(MAX, in.size() - at));
			const size_t cut = gear.cut(window);
			CHECK((cut >= MIN || at + cut == in.size()));
			CHECK(cut <= MAX);
			out.insert(gfs::hash_bytes(window.first(cut)));
			at += cut;
		}
		return out;
	};
	const std::set<gfs::Hash> before = segments(data);
	gfs::Bytes edited = data;
	edited.insert(edited.begin() + 100'000, 37, std::byte{7});
	const std::set<gfs::Hash> after = segments(edited);
	size_t shared = 0;
	for (const gfs::Hash &h : after){
		shared += before.contains(h) ? 1 : 0;
	}
	CHECK(before.size() > 50);
	CHECK(shared + 3 >= before.size());
	CHECK(gear.cut(gfs::ByteView(data).first(100)) == 100);
}
