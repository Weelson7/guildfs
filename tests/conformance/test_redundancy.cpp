// IRedundancyScheme conformance (Architecture §3, §9): every implementation is listed in
// implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <algorithm>
#include <bit>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "redundancy/api.hpp"
#include "redundancy/erasure/erasure.hpp"
#include "redundancy/replication/replication.hpp"
#include "support/fixtures.hpp"

namespace{

struct Implementation{
	std::string name;
	std::function<std::unique_ptr<gfs::IRedundancyScheme>()> make;
};

std::vector<Implementation> implementations(){
	std::vector<Implementation> all;
	for (const uint32_t r : {1U, 2U, 3U, 5U}){
		all.push_back({"replication(" + std::to_string(r) + ")",
		               [r] { return std::make_unique<gfs::ReplicationScheme>(r); }});
	}
	for (const auto &shape : {std::pair{1U, 1U}, std::pair{2U, 1U}, std::pair{4U, 2U}, std::pair{3U, 4U}}){
		const uint32_t k = shape.first;
		const uint32_t m = shape.second;
		all.push_back({"erasure(" + std::to_string(k) + "+" + std::to_string(m) + ")",
		               [k, m] { return std::make_unique<gfs::ErasureScheme>(k, m); }});
	}
	return all;
}

const std::vector<size_t> SIZES{0, 1, 7, 4096, 100'003};

// every subset of units, as a bit mask over unit indexes
std::vector<std::optional<gfs::Bytes>> keep(const std::vector<gfs::Bytes> &units, uint32_t mask){
	std::vector<std::optional<gfs::Bytes>> slots(units.size());
	for (size_t i = 0; i < units.size(); ++i){
		if (((mask >> i) & 1U) != 0){
			slots[i] = units[i];
		}
	}
	return slots;
}

}  // namespace

TEST_CASE("redundancy conformance: encode yields unit_count() deterministic units"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto scheme = impl.make();
		REQUIRE(scheme->required_units() >= 1);
		REQUIRE(scheme->required_units() <= scheme->unit_count());
		for (const size_t size : SIZES){
			const gfs::Bytes data = gfs::test::pattern(size);
			const auto a = scheme->encode(data);
			const auto b = scheme->encode(data);
			REQUIRE(a.ok());
			REQUIRE(b.ok());
			CHECK(a.value().size() == scheme->unit_count());
			CHECK(a.value() == b.value());
		}
	}
}

TEST_CASE("redundancy conformance: a scheme that replicates yields the segment as every unit"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto scheme = impl.make();
		const gfs::Bytes segment = gfs::test::pattern(100'003, 4);
		const std::vector<gfs::Bytes> units = scheme->encode(segment).value();
		const bool all_the_segment =
			std::ranges::all_of(units, [&](const gfs::Bytes &u) { return u == segment; });
		CHECK(scheme->replicates() == impl.name.starts_with("replication"));
		CHECK((!scheme->replicates() || all_the_segment));
	}
}

TEST_CASE("redundancy conformance: the first units hold the segment's slices as they are"){
	for (const Implementation &impl : implementations()){
		const auto scheme = impl.make();
		for (const size_t size : SIZES){
			CAPTURE(impl.name);
			CAPTURE(size);
			const gfs::Bytes segment = gfs::test::pattern(size);
			const auto units = scheme->encode(segment);
			REQUIRE(units.ok());
			const uint64_t slice = scheme->slice_bytes(size);
			for (size_t at = 0; at < size; at += slice){
				const size_t take = std::min<size_t>(slice, size - at);
				const gfs::Bytes &unit = units.value().at(at / slice);
				REQUIRE(unit.size() >= take);
				CHECK(std::equal(unit.begin(), unit.begin() + static_cast<std::ptrdiff_t>(take),
				                 segment.begin() + static_cast<std::ptrdiff_t>(at)));
			}
		}
	}
}

TEST_CASE("redundancy conformance: any required_units() units restore the segment"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto scheme = impl.make();
		const uint32_t n = scheme->unit_count();
		for (const size_t size : SIZES){
			const gfs::Bytes data = gfs::test::pattern(size, 3);
			const auto units = scheme->encode(data);
			REQUIRE(units.ok());
			for (uint32_t mask = 0; mask < (1U << n); ++mask){
				const auto present = static_cast<uint32_t>(std::popcount(mask));
				const auto back = scheme->decode(keep(units.value(), mask), size);
				CHECK(back.ok() == (present >= scheme->required_units()));
				if (back.ok()){
					CHECK(back.value() == data);
				}
			}
		}
	}
}

TEST_CASE("redundancy conformance: a unit of the wrong size is never trusted"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto scheme = impl.make();
		const uint32_t n = scheme->unit_count();
		for (const size_t size : SIZES){
			const gfs::Bytes data = gfs::test::pattern(size, 5);
			const auto units = scheme->encode(data);
			REQUIRE(units.ok());
			for (uint32_t bad = 0; bad < n; ++bad){
				auto slots = keep(units.value(), (1U << n) - 1);
				std::optional<gfs::Bytes> &slot = slots[bad];
				if (slot.has_value()){
					slot->push_back(std::byte{0x5A});
				}
				const auto back = scheme->decode(slots, size);
				CHECK(back.ok() == (n - 1 >= scheme->required_units()));
				if (back.ok()){
					CHECK(back.value() == data);
				}
			}
		}
	}
}

TEST_CASE("redundancy conformance: the wrong number of slots is refused"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto scheme = impl.make();
		const auto units = scheme->encode(gfs::test::pattern(10));
		REQUIRE(units.ok());
		std::vector<std::optional<gfs::Bytes>> slots(units.value().begin(), units.value().end());
		slots.emplace_back(gfs::test::pattern(10));
		CHECK_FALSE(scheme->decode(slots, 10).ok());
	}
}
