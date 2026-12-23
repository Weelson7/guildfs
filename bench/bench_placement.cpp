// Roadmap P2 placement numbers: how often R = 5 units span 5 regions out of 6 (GCRUSH must reach
// 100%, RoundRobin is the baseline the report cites), and the share of unit slots remapped when one
// average peer joins, averaged over TRIALS layouts; one JSON line per measure
#include <iostream>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <string_view>
#include <vector>

#include "placement/gcrush/gcrush.hpp"
#include "placement/round_robin/round_robin.hpp"
#include "support/fixtures.hpp"

namespace{

constexpr uint32_t PLACEMENTS = 100'000;
constexpr int TRIALS = 20;
constexpr uint32_t SEGMENTS = 2000;
constexpr uint32_t REPLICAS = 3;

// regions x owners x hosts peers, weights uniform in [0.5, 1.5]
gfs::Topology layout(uint32_t regions, uint32_t owners, uint32_t hosts, uint64_t seed){
	std::mt19937_64 rng(seed);
	std::uniform_real_distribution<double> weight(0.5, 1.5);
	gfs::Topology t;
	uint8_t n = 0;
	for (uint32_t r = 0; r < regions; ++r){
		for (uint32_t o = 0; o < owners; ++o){
			for (uint32_t h = 0; h < hosts; ++h){
				++n;
				t.peers.push_back({.id = gfs::test::peer(n),
				                   .domains = {r, o, n},
				                   .capacity_weight = weight(rng),
				                   .free_bytes = gfs::GiB,
				                   .alive = true});
			}
		}
	}
	return t;
}

gfs::PlacementRequest request(uint32_t segment, uint32_t units){
	return {.seed = gfs::test::unit(segment),
	        .units = units,
	        .unit_bytes = 1,
	        .storage_class = gfs::StorageClass::archive};
}

double spread_rate(const gfs::IPlacementStrategy &placement){
	const gfs::Topology t = layout(6, 2, 2, 1);
	std::map<gfs::PeerId, uint32_t> region;
	for (const gfs::PeerDescriptor &p : t.peers){
		region[p.id] = p.domains[0];
	}
	uint32_t spread = 0;
	for (uint32_t s = 0; s < PLACEMENTS; ++s){
		std::set<uint32_t> used;
		for (const gfs::PeerId &id : placement.place(t, request(s, 5)).value()){
			used.insert(region[id]);
		}
		spread += used.size() == 5 ? 1 : 0;
	}
	return static_cast<double>(spread) / PLACEMENTS;
}

double remapped(const gfs::IPlacementStrategy &placement){
	double total = 0.0;
	for (int trial = 0; trial < TRIALS; ++trial){
		const gfs::Topology before = layout(5, 2, 2, 100 + static_cast<uint64_t>(trial));
		gfs::Topology after = before;
		after.peers.push_back(
			{.id = gfs::test::peer(200),
		     .domains = {static_cast<uint32_t>(trial % 5), static_cast<uint32_t>(trial % 2), 200},
		     .capacity_weight = 1.0,
		     .free_bytes = gfs::GiB,
		     .alive = true});
		uint32_t moved = 0;
		for (uint32_t s = 0; s < SEGMENTS; ++s){
			const auto a = placement.place(before, request(s, REPLICAS)).value();
			const auto b = placement.place(after, request(s, REPLICAS)).value();
			for (uint32_t u = 0; u < REPLICAS; ++u){
				moved += a[u] == b[u] ? 0 : 1;
			}
		}
		total += static_cast<double>(moved) / (SEGMENTS * REPLICAS);
	}
	return total / TRIALS;
}

}  // namespace

int main(){
	const gfs::Gcrush gcrush;
	const gfs::RoundRobin round_robin;
	const std::vector<std::pair<std::string_view, const gfs::IPlacementStrategy *>> all{
		{"gcrush", &gcrush}, {"round_robin", &round_robin}};
	for (const auto &[name, placement] : all){
		std::cout << R"({"bench": "spread_5_of_6_regions", "placement": ")" << name << R"(", "rate": )"
				  << spread_rate(*placement) << "}\n";
		std::cout << R"({"bench": "remap_one_peer_added", "placement": ")" << name << R"(", "fraction": )"
				  << remapped(*placement) << R"(, "ideal": )" << 1.0 / 21.0 << "}\n";
	}
	return 0;
}
