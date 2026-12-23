// IChunker conformance (Architecture §3, §5.3): every implementation is listed in implementations()
// and must pass every case unmodified
#include <doctest/doctest.h>

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "chunking/api.hpp"
#include "chunking/fixed/fixed.hpp"
#include "chunking/gear/gear.hpp"
#include "common/config.hpp"
#include "support/fixtures.hpp"

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::IChunker>()> make;
};

std::vector<Implementation> implementations(){
	return {{"gear", [] { return std::make_unique<gfs::GearChunker>(); }},
	        {"fixed", [] { return std::make_unique<gfs::FixedChunker>(); }}};
}

}  // namespace

TEST_CASE("chunking conformance: a full window is cut the same way every time, within bounds"){
	const gfs::Bytes window = gfs::test::pattern(gfs::SEGMENT_SIZE, 3);
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto a = impl.make();
		const auto b = impl.make();
		const size_t cut = a->cut(window);
		CHECK(cut >= gfs::SEGMENT_MIN_SIZE);
		CHECK(cut <= window.size());
		CHECK(a->cut(window) == cut);
		CHECK(b->cut(window) == cut);
	}
}

TEST_CASE("chunking conformance: a window shorter than the smallest segment is one segment"){
	const gfs::Bytes window = gfs::test::pattern(1000);
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto chunker = impl.make();
		CHECK(chunker->cut(window) == window.size());
		CHECK(chunker->cut(gfs::ByteView(window).first(1)) == 1);
	}
}
