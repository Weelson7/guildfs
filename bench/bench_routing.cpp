// Roadmap P2 routing numbers: POR's and GreedyNearest's long-run split over two sources of 100
// and 50 MB/s (max-min fair: 2/3), their makespans in the burst scenario (four equal sources,
// eight transfers in flight), and the median cost of one routing decision among 10 candidates;
// one JSON line per measure
#include <algorithm>
#include <array>
#include <iostream>
#include <memory>
#include <string_view>
#include <vector>

#include "common/clock.hpp"
#ifdef GFS_BASELINES
#include "routing/greedy_nearest/greedy_nearest.hpp"
#endif
#include "routing/por/por.hpp"
#include "sim/sim.hpp"
#include "support/fixtures.hpp"

namespace{

constexpr double MB = 1e6;
constexpr int DECISIONS = 20'001;
constexpr uint8_t CANDIDATES = 10;

gfs::FetchScenario two_sources(){
	return {.sources = {{.peer = gfs::test::peer(1), .bytes_per_s = 100 * MB, .outages = {}},
	                    {.peer = gfs::test::peer(2), .bytes_per_s = 50 * MB, .outages = {}}},
	        .unit_bytes = gfs::MiB,
	        .units = 3000,
	        .in_flight = 4};
}

gfs::FetchScenario burst(){
	gfs::FetchScenario s{.sources = {}, .unit_bytes = gfs::MiB, .units = 2000, .in_flight = 8};
	for (uint8_t i = 1; i <= 4; ++i){
		s.sources.push_back({.peer = gfs::test::peer(i), .bytes_per_s = 50 * MB, .outages = {}});
	}
	return s;
}

// the routers measured: POR, and GreedyNearest, the baseline, where the build holds it
#ifdef GFS_BASELINES
constexpr std::array<std::string_view, 2> ROUTERS{"por", "greedy_nearest"};
#else
constexpr std::array<std::string_view, 1> ROUTERS{"por"};
#endif

std::unique_ptr<gfs::ISourceRouter> make(std::string_view name){
#ifdef GFS_BASELINES
	if (name != "por"){
		return std::make_unique<gfs::GreedyNearest>();
	}
#endif
	static_cast<void>(name);
	return std::make_unique<gfs::Por>();
}

// median nanoseconds of choose() among CANDIDATES measured peers, each result observed
uint64_t decision_ns(gfs::ISourceRouter &router){
	std::vector<gfs::PeerId> candidates;
	for (uint8_t i = 1; i <= CANDIDATES; ++i){
		candidates.push_back(gfs::test::peer(i));
		router.observe({.peer = candidates.back(),
		                .bytes = gfs::MiB,
		                .duration_ns = uint64_t{10'000'000} * i,
		                .ok = true});
	}
	std::vector<uint64_t> samples;
	for (int i = 0; i < DECISIONS; ++i){
		const uint64_t start = gfs::mono_ns();
		const gfs::PeerId chosen = router.choose(candidates, gfs::MiB).value();
		samples.push_back(gfs::mono_ns() - start);
		router.observe({.peer = chosen, .bytes = gfs::MiB, .duration_ns = 10'000'000U, .ok = true});
	}
	std::ranges::nth_element(samples, samples.begin() + DECISIONS / 2);
	return samples[DECISIONS / 2];
}

}  // namespace

int main(){
	for (const std::string_view name : ROUTERS){
		auto split_router = make(name);
		const gfs::FetchResult split = gfs::simulate_fetch(two_sources(), *split_router).value();
		const auto fast = static_cast<double>(split.bytes.at(gfs::test::peer(1)));
		const auto slow = static_cast<double>(split.bytes.at(gfs::test::peer(2)));
		std::cout << R"({"bench": "split_100_50", "router": ")" << name << R"(", "share_fast": )"
				  << fast / (fast + slow) << R"(, "fair": )" << 2.0 / 3.0 << "}\n";
		auto burst_router = make(name);
		const gfs::FetchResult b = gfs::simulate_fetch(burst(), *burst_router).value();
		std::cout << R"({"bench": "burst_makespan", "router": ")" << name << R"(", "seconds": )"
				  << b.makespan_s << R"(, "ideal": )" << 2000.0 * gfs::MiB / (200 * MB) << "}\n";
		auto timed = make(name);
		std::cout << R"({"bench": "decision_10_candidates", "router": ")" << name << R"(", "median_ns": )"
				  << decision_ns(*timed) << "}\n";
	}
	return 0;
}
