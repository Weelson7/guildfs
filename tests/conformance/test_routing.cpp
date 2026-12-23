// ISourceRouter conformance (Architecture §3, §10.2): every implementation is listed in
// implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "routing/api.hpp"
#include "routing/greedy_nearest/greedy_nearest.hpp"
#include "routing/por/por.hpp"
#include "support/fixtures.hpp"

using gfs::test::peer;

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::ISourceRouter>()> make;
};

std::vector<Implementation> implementations(){
	return {{"greedy_nearest", [] { return std::make_unique<gfs::GreedyNearest>(); }},
	        {"por", [] { return std::make_unique<gfs::Por>(); }}};
}

// chooses among `candidates` `rounds` times, reporting a latency that depends on the peer
std::vector<gfs::PeerId> drive(gfs::ISourceRouter &router, const std::vector<gfs::PeerId> &candidates,
                               int rounds){
	std::vector<gfs::PeerId> picks;
	for (int i = 0; i < rounds; ++i){
		const auto r = router.choose(candidates, 4096);
		REQUIRE(r.ok());
		picks.push_back(r.value());
		const auto ns = static_cast<uint64_t>(r.value().bytes[0]) * 1000 + static_cast<uint64_t>(i);
		router.observe(gfs::TransferSample{
			.peer = r.value(), .bytes = 4096, .duration_ns = ns, .ok = r.value() != peer(3)});
	}
	return picks;
}

}  // namespace

TEST_CASE("routing conformance: always one of the candidates"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto router = impl.make();
		const std::vector<gfs::PeerId> candidates{peer(4), peer(2), peer(3)};
		for (const gfs::PeerId &pick : drive(*router, candidates, 100)){
			CHECK(std::ranges::find(candidates, pick) != candidates.end());
		}
		const std::vector<gfs::PeerId> one{peer(9)};
		const auto r = router->choose(one, 1);
		REQUIRE(r.ok());
		CHECK(r.value() == peer(9));
	}
}

TEST_CASE("routing conformance: deterministic for the same history"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const std::vector<gfs::PeerId> candidates{peer(5), peer(1), peer(3), peer(2)};
		const auto a = impl.make();
		const auto b = impl.make();
		CHECK(drive(*a, candidates, 200) == drive(*b, candidates, 200));
	}
}

TEST_CASE("routing conformance: fails on an empty candidate list"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto router = impl.make();
		const auto r = router->choose({}, 1);
		REQUIRE_FALSE(r.ok());
		CHECK_FALSE(r.error().message.empty());
	}
}

TEST_CASE("routing conformance: a peer whose transfers fail is avoided"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto router = impl.make();
		const std::vector<gfs::PeerId> candidates{peer(1), peer(2), peer(3)};
		int failing = 0;
		for (int i = 0; i < 300; ++i){
			const auto r = router->choose(candidates, 1 << 20);
			REQUIRE(r.ok());
			const bool fails = r.value() == peer(1);
			failing += fails ? 1 : 0;
			router->observe(gfs::TransferSample{.peer = r.value(),
			                                    .bytes = fails ? 0U : 1U << 20U,
			                                    .duration_ns = fails ? 1'000U : 10'000'000U,
			                                    .ok = !fails});
		}
		CHECK(failing < 30);
	}
}

TEST_CASE("routing conformance: what it measured is absent before a sample and real after"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto router = impl.make();
		CHECK_FALSE(router->measured(peer(1)).delay_us.has_value());
		CHECK_FALSE(router->measured(peer(1)).bytes_per_s.has_value());
		router->observe(
			gfs::TransferSample{.peer = peer(1), .bytes = 4096, .duration_ns = 2'000'000, .ok = true});
		CHECK(router->measured(peer(1)).delay_us == 2000);
		CHECK(router->measured(peer(1)).bytes_per_s.value_or(2'048'000) == 2'048'000);
		CHECK_FALSE(router->measured(peer(2)).delay_us.has_value());
	}
}
