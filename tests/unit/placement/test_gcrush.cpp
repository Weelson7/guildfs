// GCRUSH against the Roadmap P2 gates (failure-domain spread, stability under growth) and the
// edge cases of a guild's layout: one region, uneven or zero weights, full or dead peers
#include <doctest/doctest.h>

#include <cstdint>
#include <map>
#include <random>
#include <set>
#include <vector>

#include "placement/gcrush/gcrush.hpp"
#include "support/fixtures.hpp"

using gfs::test::peer;

namespace{

struct Shape{
	uint32_t regions = 1;
	uint32_t owners = 1;  // per region
	uint32_t hosts = 1;   // per owner
};

// peers numbered from 1, one per host, weights uniform in [0.5, 1.5] (mean 1) from `seed`
gfs::Topology layout(Shape shape, uint64_t seed){
	std::mt19937_64 rng(seed);
	std::uniform_real_distribution<double> weight(0.5, 1.5);
	gfs::Topology t;
	t.epoch = 1;
	uint8_t n = 0;
	for (uint32_t r = 0; r < shape.regions; ++r){
		for (uint32_t o = 0; o < shape.owners; ++o){
			for (uint32_t h = 0; h < shape.hosts; ++h){
				++n;
				t.peers.push_back(gfs::PeerDescriptor{.id = peer(n),
				                                      .domains = {r, o, n},
				                                      .capacity_weight = weight(rng),
				                                      .free_bytes = gfs::GiB,
				                                      .alive = true});
			}
		}
	}
	return t;
}

gfs::PlacementRequest request(uint32_t segment, uint32_t units,
                              gfs::StorageClass storage_class = gfs::StorageClass::archive){
	return gfs::PlacementRequest{
		.seed = gfs::test::unit(segment), .units = units, .unit_bytes = 1, .storage_class = storage_class};
}

std::map<gfs::PeerId, uint32_t> regions_of(const gfs::Topology &t){
	std::map<gfs::PeerId, uint32_t> out;
	for (const gfs::PeerDescriptor &p : t.peers){
		out[p.id] = p.domains[0];
	}
	return out;
}

// the fraction of (segment, unit) slots whose peer differs between two placements
double remapped(const gfs::Topology &before, const gfs::Topology &after, uint32_t segments, uint32_t units){
	const gfs::Gcrush gcrush;
	uint32_t moved = 0;
	for (uint32_t s = 0; s < segments; ++s){
		const auto a = gcrush.place(before, request(s, units));
		const auto b = gcrush.place(after, request(s, units));
		REQUIRE((a.ok() && b.ok()));
		for (uint32_t u = 0; u < units; ++u){
			moved += a.value()[u] == b.value()[u] ? 0 : 1;
		}
	}
	return static_cast<double>(moved) / (segments * units);
}

}  // namespace

TEST_CASE("gcrush: R = 5 over 6 regions always spans 5 distinct regions (10^5 placements)"){
	const gfs::Topology t = layout({.regions = 6, .owners = 2, .hosts = 2}, 1);
	const auto region = regions_of(t);
	const gfs::Gcrush gcrush;
	int spread = 0;
	constexpr int PLACEMENTS = 100'000;
	for (uint32_t s = 0; s < PLACEMENTS; ++s){
		const auto r = gcrush.place(t, request(s, 5));
		REQUIRE(r.ok());
		std::set<uint32_t> used;
		for (const gfs::PeerId &id : r.value()){
			used.insert(region.at(id));
		}
		spread += used.size() == 5 ? 1 : 0;
	}
	CHECK(spread == PLACEMENTS);
}

TEST_CASE("gcrush: adding one average peer remaps at most twice the ideal fraction"){
	constexpr int TRIALS = 20;
	constexpr uint32_t SEGMENTS = 2000;
	double total = 0.0;
	for (uint64_t trial = 0; trial < TRIALS; ++trial){
		const gfs::Topology before = layout({.regions = 5, .owners = 2, .hosts = 2}, 100 + trial);
		gfs::Topology after = before;
		after.epoch = 2;
		after.peers.push_back(gfs::PeerDescriptor{
			.id = peer(200),
			.domains = {static_cast<uint32_t>(trial % 5), static_cast<uint32_t>(trial % 2), 200},
			.capacity_weight = 1.0,
			.free_bytes = gfs::GiB,
			.alive = true});
		total += remapped(before, after, SEGMENTS, 3);
	}
	const double ideal = 1.0 / 21.0;
	const double mean = total / TRIALS;
	CAPTURE(mean);
	CHECK(mean <= 2.0 * ideal);
}

TEST_CASE("gcrush: removing a peer moves little beyond the units it held"){
	const gfs::Topology before = layout({.regions = 5, .owners = 2, .hosts = 2}, 7);
	gfs::Topology after = before;
	after.peers[3].alive = false;
	const double moved = remapped(before, after, 2000, 3);
	CAPTURE(moved);
	CHECK(moved <= 2.0 / 20.0);
}

TEST_CASE("gcrush: a peer wins in proportion to its weight"){
	gfs::Topology t;
	const std::vector<double> weights{1.0, 2.0, 3.0, 4.0};
	for (size_t i = 0; i < weights.size(); ++i){
		t.peers.push_back(gfs::PeerDescriptor{.id = peer(static_cast<uint8_t>(i + 1)),
		                                      .domains = {0, 0, static_cast<uint32_t>(i)},
		                                      .capacity_weight = weights[i],
		                                      .free_bytes = gfs::GiB,
		                                      .alive = true});
	}
	const gfs::Gcrush gcrush;
	std::map<gfs::PeerId, int> wins;
	constexpr int DRAWS = 40'000;
	for (uint32_t s = 0; s < DRAWS; ++s){
		++wins[gcrush.place(t, request(s, 1)).value().front()];
	}
	for (size_t i = 0; i < weights.size(); ++i){
		const double share = static_cast<double>(wins[peer(static_cast<uint8_t>(i + 1))]) / DRAWS;
		CAPTURE(i);
		CHECK(share == doctest::Approx(weights[i] / 10.0).epsilon(0.05));
	}
}

TEST_CASE("gcrush: within one region, units spread over owners, then hosts"){
	const gfs::Topology t = layout({.regions = 1, .owners = 3, .hosts = 2}, 3);
	const gfs::Gcrush gcrush;
	for (uint32_t s = 0; s < 500; ++s){
		const auto three = gcrush.place(t, request(s, 3));
		REQUIRE(three.ok());
		std::set<uint32_t> owners;
		for (const gfs::PeerId &id : three.value()){
			owners.insert(t.peers[id.bytes[0] - 1U].domains[1]);
		}
		CHECK(owners.size() == 3);
		const auto five = gcrush.place(t, request(s, 5));
		REQUIRE(five.ok());
		CHECK(std::set<gfs::PeerId>(five.value().begin(), five.value().end()).size() == 5);
	}
}

TEST_CASE("gcrush: Critical needs a region per unit; Archive falls back to fewer"){
	const gfs::Topology t = layout({.regions = 2, .owners = 2, .hosts = 2}, 4);
	const gfs::Gcrush gcrush;
	const auto critical = gcrush.place(t, request(0, 3, gfs::StorageClass::critical));
	REQUIRE_FALSE(critical.ok());
	CHECK(critical.error().message.find("needs 3 distinct regions, 2 have room") != std::string::npos);
	CHECK(gcrush.place(t, request(0, 2, gfs::StorageClass::critical)).ok());
	CHECK(gcrush.place(t, request(0, 3, gfs::StorageClass::archive)).ok());
}

TEST_CASE("gcrush: dead, full and weightless peers are never chosen"){
	gfs::Topology t = layout({.regions = 3, .owners = 1, .hosts = 3}, 5);
	t.peers[0].alive = false;
	t.peers[1].free_bytes = 0;
	t.peers[2].capacity_weight = 0.0;
	t.peers[3].capacity_weight = -1.0;
	const std::set<gfs::PeerId> excluded{peer(1), peer(2), peer(3), peer(4)};
	const gfs::Gcrush gcrush;
	for (uint32_t s = 0; s < 1000; ++s){
		const auto r = gcrush.place(t, request(s, 5));
		REQUIRE(r.ok());
		for (const gfs::PeerId &id : r.value()){
			CHECK_FALSE(excluded.contains(id));
		}
	}
	const auto too_many = gcrush.place(t, request(0, 6));
	REQUIRE_FALSE(too_many.ok());
	CHECK(too_many.error().message.find("needs 6 peers, 5 are alive with room") != std::string::npos);
}

TEST_CASE("gcrush: extreme weights and shared domain numbers stay well defined"){
	gfs::Topology t;
	// owner 0 exists in both regions: a used owner in one region must not block the other
	for (uint8_t i = 0; i < 4; ++i){
		t.peers.push_back(gfs::PeerDescriptor{.id = peer(static_cast<uint8_t>(i + 1)),
		                                      .domains = {i % 2U, 0, i},
		                                      .capacity_weight = i == 0 ? 1e-12 : 1e12,
		                                      .free_bytes = gfs::GiB,
		                                      .alive = true});
	}
	const gfs::Gcrush gcrush;
	for (uint32_t s = 0; s < 200; ++s){
		const auto r = gcrush.place(t, request(s, 4));
		REQUIRE(r.ok());
		CHECK(std::set<gfs::PeerId>(r.value().begin(), r.value().end()).size() == 4);
		const auto two = gcrush.place(t, request(s, 2));
		REQUIRE(two.ok());
		CHECK(t.peers[two.value()[0].bytes[0] - 1U].domains[0] !=
		      t.peers[two.value()[1].bytes[0] - 1U].domains[0]);
	}
}
