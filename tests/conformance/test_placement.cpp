// IPlacementStrategy conformance (Architecture §3, §7): every implementation is listed in
// implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <set>
#include <string_view>
#include <vector>

#include "placement/api.hpp"
#include "placement/gcrush/gcrush.hpp"
#include "placement/round_robin/round_robin.hpp"
#include "support/fixtures.hpp"

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::IPlacementStrategy>()> make;
};

std::vector<Implementation> implementations(){
	return {{"round_robin", [] { return std::make_unique<gfs::RoundRobin>(); }},
	        {"gcrush", [] { return std::make_unique<gfs::Gcrush>(); }}};
}

gfs::PlacementRequest request(uint32_t segment, uint32_t units){
	return gfs::PlacementRequest{.seed = gfs::test::unit(segment),
	                             .units = units,
	                             .unit_bytes = 1000,
	                             .storage_class = gfs::StorageClass::archive};
}

const gfs::PeerDescriptor *find(const gfs::Topology &t, const gfs::PeerId &id){
	const auto it = std::ranges::find(t.peers, id, &gfs::PeerDescriptor::id);
	return it == t.peers.end() ? nullptr : &*it;
}

}  // namespace

TEST_CASE("placement conformance: distinct, alive peers with room, as many as requested"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto placement = impl.make();
		gfs::Topology t = gfs::test::topology(8, 5000, 4);
		t.peers[1].alive = false;
		t.peers[2].free_bytes = 999;
		for (uint32_t segment = 0; segment < 50; ++segment){
			const auto r = placement->place(t, request(segment, 3));
			REQUIRE(r.ok());
			REQUIRE(r.value().size() == 3);
			CHECK(std::set<gfs::PeerId>(r.value().begin(), r.value().end()).size() == 3);
			for (const gfs::PeerId &id : r.value()){
				const gfs::PeerDescriptor *p = find(t, id);
				REQUIRE(p != nullptr);
				CHECK(p->alive);
				CHECK(p->free_bytes >= 1000);
			}
		}
	}
}

TEST_CASE("placement conformance: deterministic, whatever the order of peers"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto placement = impl.make();
		const gfs::Topology t = gfs::test::topology(7, 5000, 3);
		gfs::Topology reversed = t;
		std::ranges::reverse(reversed.peers);
		for (uint32_t segment = 0; segment < 20; ++segment){
			const auto a = placement->place(t, request(segment, 3));
			const auto b = placement->place(t, request(segment, 3));
			const auto c = placement->place(reversed, request(segment, 3));
			REQUIRE(a.ok());
			REQUIRE(b.ok());
			REQUIRE(c.ok());
			CHECK(a.value() == b.value());
			CHECK(a.value() == c.value());
		}
	}
}

TEST_CASE("placement conformance: fails explicitly when it cannot place"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto placement = impl.make();
		const gfs::Topology t = gfs::test::topology(2, 5000);
		const auto too_many = placement->place(t, request(0, 3));
		REQUIRE_FALSE(too_many.ok());
		CHECK_FALSE(too_many.error().message.empty());
		CHECK_FALSE(placement->place(t, request(0, 0)).ok());
		CHECK_FALSE(placement->place(gfs::Topology{}, request(0, 1)).ok());
	}
}
