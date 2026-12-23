// the simulator itself, and the Roadmap P2 routing gates it measures: POR's long-run split against
// the max-min fair one, a scenario where GreedyNearest is measurably worse, determinism, and
// recovery from churn
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "routing/greedy_nearest/greedy_nearest.hpp"
#include "routing/por/por.hpp"
#include "sim/sim.hpp"
#include "support/fixtures.hpp"
#include "support/refusing.hpp"

using gfs::test::peer;

namespace{

constexpr double MB = 1e6;

// answers with a peer that is not among the candidates
class StrayRouter final : public gfs::ISourceRouter{
public:
	[[nodiscard]] gfs::Result<gfs::PeerId> choose(std::span<const gfs::PeerId> /*candidates*/,
	                                              uint64_t /*bytes*/) override{
		return peer(99);
	}
	void observe(const gfs::TransferSample & /*sample*/) override {}
};

gfs::FetchScenario two_sources(){
	return gfs::FetchScenario{.sources = {{.peer = peer(1), .bytes_per_s = 100 * MB, .outages = {}},
	                                      {.peer = peer(2), .bytes_per_s = 50 * MB, .outages = {}}},
	                          .unit_bytes = gfs::MiB,
	                          .units = 3000,
	                          .in_flight = 4};
}

// four equal sources and eight transfers in flight: a router that ignores what it already
// dispatched piles them onto one source
gfs::FetchScenario burst(){
	gfs::FetchScenario s{.sources = {}, .unit_bytes = gfs::MiB, .units = 2000, .in_flight = 8};
	for (uint8_t i = 1; i <= 4; ++i){
		s.sources.push_back({.peer = peer(i), .bytes_per_s = 50 * MB, .outages = {}});
	}
	return s;
}

}  // namespace

TEST_CASE("sim: POR's long-run split is within 2% of the max-min fair split"){
	gfs::Por por;
	const auto r = gfs::simulate_fetch(two_sources(), por);
	REQUIRE(r.ok());
	const double total = static_cast<double>(r.value().bytes.at(peer(1)) + r.value().bytes.at(peer(2)));
	const double share = static_cast<double>(r.value().bytes.at(peer(1))) / total;
	CAPTURE(share);
	CHECK(share == doctest::Approx(2.0 / 3.0).epsilon(0.02));
	CHECK(r.value().log.size() == 3000);
}

TEST_CASE("sim: with transfers in flight, GreedyNearest is measurably slower than POR"){
	gfs::Por por;
	gfs::GreedyNearest greedy;
	const auto p = gfs::simulate_fetch(burst(), por);
	const auto g = gfs::simulate_fetch(burst(), greedy);
	REQUIRE((p.ok() && g.ok()));
	const double ideal = 2000.0 * static_cast<double>(gfs::MiB) / (200 * MB);
	CAPTURE(p.value().makespan_s);
	CAPTURE(g.value().makespan_s);
	CHECK(p.value().makespan_s <= 1.05 * ideal);
	CHECK(g.value().makespan_s >= 1.2 * p.value().makespan_s);
}

TEST_CASE("sim: the same scenario and router give the same log"){
	for (int router = 0; router < 2; ++router){
		gfs::Por por_a;
		gfs::Por por_b;
		gfs::GreedyNearest greedy_a;
		gfs::GreedyNearest greedy_b;
		gfs::ISourceRouter &a = router == 0 ? static_cast<gfs::ISourceRouter &>(por_a) : greedy_a;
		gfs::ISourceRouter &b = router == 0 ? static_cast<gfs::ISourceRouter &>(por_b) : greedy_b;
		const auto x = gfs::simulate_fetch(burst(), a);
		const auto y = gfs::simulate_fetch(burst(), b);
		REQUIRE((x.ok() && y.ok()));
		CHECK(x.value().log == y.value().log);
		CHECK(x.value().makespan_s == y.value().makespan_s);
	}
}

TEST_CASE("sim: a source going down mid-fetch costs timeouts, and every unit still arrives"){
	gfs::FetchScenario s = two_sources();
	s.units = 1000;
	s.sources[0].outages.push_back({.from_s = 2.0, .until_s = 1e9});
	gfs::Por por;
	const auto r = gfs::simulate_fetch(s, por);
	REQUIRE(r.ok());
	const uint64_t delivered = r.value().bytes.at(peer(1)) + r.value().bytes.at(peer(2));
	CHECK(delivered == 1000 * gfs::MiB);
	size_t failures = 0;
	for (const gfs::FetchLog &l : r.value().log){
		failures += l.ok ? 0 : 1;
		CHECK(l.done_s >= l.issued_s);
	}
	CHECK(failures > 0);
	CHECK(failures < 20);
}

TEST_CASE("sim: an outage that ends lets the source serve again"){
	gfs::FetchScenario s = two_sources();
	s.units = 2000;
	s.sources[1].outages.push_back({.from_s = 1.0, .until_s = 3.0});
	gfs::Por por;
	const auto r = gfs::simulate_fetch(s, por);
	REQUIRE(r.ok());
	bool served_after = false;
	for (const gfs::FetchLog &l : r.value().log){
		served_after = served_after || (l.peer == peer(2) && l.ok && l.issued_s > 3.0);
	}
	CHECK(served_after);
}

TEST_CASE("sim: impossible scenarios are refused with the reason"){
	gfs::Por por;
	const gfs::FetchScenario none{.sources = {}, .unit_bytes = 1, .units = 1, .in_flight = 1};
	CHECK_FALSE(gfs::simulate_fetch(none, por).ok());
	gfs::FetchScenario idle = two_sources();
	idle.in_flight = 0;
	CHECK_FALSE(gfs::simulate_fetch(idle, por).ok());
	gfs::FetchScenario stalled = two_sources();
	stalled.sources[1].bytes_per_s = 0.0;
	const auto zero = gfs::simulate_fetch(stalled, por);
	REQUIRE_FALSE(zero.ok());
	CHECK(zero.error().message.find("no bandwidth") != std::string::npos);
	const gfs::FetchScenario dead{
		.sources = {{.peer = peer(1), .bytes_per_s = MB, .outages = {{0.0, 1e300}}}},
		.unit_bytes = 1,
		.units = 3,
		.in_flight = 1};
	gfs::Por fresh;
	const auto never = gfs::simulate_fetch(dead, fresh);
	REQUIRE_FALSE(never.ok());
	CHECK(never.error().message.find("never recover") != std::string::npos);
	gfs::FetchScenario nothing = two_sources();
	nothing.units = 0;
	const auto empty = gfs::simulate_fetch(nothing, fresh);
	REQUIRE(empty.ok());
	CHECK(empty.value().log.empty());
}

TEST_CASE("sim: a router's refusal or stray answer stops the run with its reason"){
	gfs::test::RefusingRouter refusing;
	const auto refused = gfs::simulate_fetch(two_sources(), refusing);
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("refusing router") != std::string::npos);
	gfs::FetchScenario one_at_a_time = two_sources();
	one_at_a_time.in_flight = 1;
	StrayRouter stray;
	const auto strayed = gfs::simulate_fetch(one_at_a_time, stray);
	REQUIRE_FALSE(strayed.ok());
	CHECK(strayed.error().message.find("not a source") != std::string::npos);
}

TEST_CASE("sim: a refusal after the first round also stops the run"){
	// the first in_flight choices succeed, then the router refuses
	class Flaky final : public gfs::ISourceRouter{
	public:
		[[nodiscard]] gfs::Result<gfs::PeerId> choose(std::span<const gfs::PeerId> candidates,
		                                              uint64_t /*bytes*/) override{
			if (calls_++ > 0){
				return gfs::Error{"flaky router"};
			}
			return candidates.front();
		}
		void observe(const gfs::TransferSample & /*sample*/) override {}

	private:
		int calls_ = 0;
	};
	gfs::FetchScenario s = two_sources();
	s.in_flight = 1;
	Flaky flaky;
	const auto r = gfs::simulate_fetch(s, flaky);
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message == "flaky router");
}
