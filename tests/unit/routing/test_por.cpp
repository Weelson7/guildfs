#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <random>
#include <set>
#include <vector>

#include "routing/por/p2_quantile.hpp"
#include "routing/por/por.hpp"
#include "support/fixtures.hpp"

using gfs::test::peer;

namespace{

constexpr uint64_t MIB = gfs::MiB;

void observe(gfs::Por &por, const gfs::PeerId &p, uint64_t bytes, double seconds){
	por.observe(gfs::TransferSample{
		.peer = p, .bytes = bytes, .duration_ns = static_cast<uint64_t>(seconds * 1e9), .ok = true});
}

void fail(gfs::Por &por, const gfs::PeerId &p, double seconds){
	por.observe(gfs::TransferSample{
		.peer = p, .bytes = 0, .duration_ns = static_cast<uint64_t>(seconds * 1e9), .ok = false});
}

}  // namespace

TEST_CASE("P2 before five samples is the nearest-rank quantile"){
	gfs::P2Quantile q(0.5);
	CHECK(q.value() == 0.0);
	q.add(3.0);
	q.add(1.0);
	q.add(2.0);
	CHECK(q.value() == 2.0);
	CHECK(q.count() == 3);
}

TEST_CASE("P2 tracks the median and a high quantile of a stream"){
	std::mt19937_64 rng(1);
	std::exponential_distribution<double> exp1(1.0);
	gfs::P2Quantile median(0.5);
	gfs::P2Quantile p99(0.99);
	for (int i = 0; i < 200'000; ++i){
		const double x = exp1(rng);
		median.add(x);
		p99.add(x);
	}
	CHECK(median.value() == doctest::Approx(std::log(2.0)).epsilon(0.02));
	CHECK(p99.value() == doctest::Approx(std::log(100.0)).epsilon(0.03));
}

TEST_CASE("por: transfers dispatched before any result spread over the candidates"){
	gfs::Por por;
	const std::vector<gfs::PeerId> candidates{peer(1), peer(2), peer(3), peer(4)};
	std::set<gfs::PeerId> used;
	for (int i = 0; i < 4; ++i){
		used.insert(por.choose(candidates, MIB).value());
	}
	CHECK(used.size() == 4);
	for (const gfs::PeerId &p : candidates){
		CHECK(por.backlog_s(p) > 0.0);
	}
}

TEST_CASE("por: learns per-byte costs and prefers the faster peer when idle"){
	gfs::Por por;
	for (int i = 0; i < 20; ++i){
		observe(por, peer(1), MIB, 0.01);
		observe(por, peer(2), MIB, 0.1);
	}
	CHECK(por.cost_s_per_byte(peer(1)) == doctest::Approx(0.01 / MIB));
	CHECK(por.cost_s_per_byte(peer(2)) == doctest::Approx(0.1 / MIB));
	const std::vector<gfs::PeerId> candidates{peer(2), peer(1)};
	CHECK(por.choose(candidates, MIB).value() == peer(1));
	// an unmeasured peer counts as fast as the fastest measured one, or the prior if faster
	CHECK(por.cost_s_per_byte(peer(9)) == doctest::Approx(0.01 / MIB));
	gfs::Por slow;
	observe(slow, peer(1), MIB, 10.0);
	CHECK(slow.cost_s_per_byte(peer(9)) == doctest::Approx(1.0 / gfs::POR_PRIOR_BYTES_PER_S));
}

TEST_CASE("por: noisy samples give an optimistic but positive cost"){
	gfs::Por por;
	for (int i = 0; i < 10; ++i){
		observe(por, peer(1), MIB, i % 2 == 0 ? 0.01 : 0.03);
	}
	const double cost = por.cost_s_per_byte(peer(1));
	CHECK(cost < 0.02 / MIB);
	CHECK(cost >= gfs::POR_MIN_COST_FRACTION * 0.02 / MIB);
}

TEST_CASE("por: backlog drains as results arrive and never goes negative"){
	gfs::Por por;
	const std::vector<gfs::PeerId> one{peer(1)};
	REQUIRE(por.choose(one, MIB).ok());
	REQUIRE(por.choose(one, MIB).ok());
	const double two = por.backlog_s(peer(1));
	observe(por, peer(1), MIB, 0.001);
	CHECK(por.backlog_s(peer(1)) < two);
	observe(por, peer(1), MIB, 0.001);
	CHECK(por.backlog_s(peer(1)) == 0.0);
	observe(por, peer(1), MIB, 0.001);  // a result nobody dispatched
	CHECK(por.backlog_s(peer(1)) == 0.0);
	observe(por, peer(7), 0, 0.0);  // zero bytes, zero time
	CHECK(por.cost_s_per_byte(peer(7)) >= 0.0);
}

TEST_CASE("por: a failure costs at least a timeout, however fast it came back"){
	gfs::Por por;
	const std::vector<gfs::PeerId> one{peer(1)};
	REQUIRE(por.choose(one, MIB).ok());
	fail(por, peer(1), 0.0001);
	const double timeout_s = std::chrono::duration<double>(gfs::RPC_TIMEOUT).count();
	CHECK(por.cost_s_per_byte(peer(1)) == doctest::Approx(timeout_s / MIB));
}

TEST_CASE("por: huge transfers, one candidate and repeated candidates stay well defined"){
	gfs::Por por;
	observe(por, peer(1), MIB, 10.0);
	const std::vector<gfs::PeerId> repeated{peer(1), peer(1), peer(2)};
	for (int i = 0; i < 10; ++i){
		const auto r = por.choose(repeated, UINT64_MAX / 2);
		REQUIRE(r.ok());
		CHECK((r.value() == peer(1) || r.value() == peer(2)));
	}
	CHECK(std::isfinite(por.backlog_s(peer(2))));
	const std::vector<gfs::PeerId> one{peer(3)};
	CHECK(por.choose(one, 0).value() == peer(3));
}

TEST_CASE("por: a relayed source loses to an equal direct one, and a relay's sources share it"){
	const gfs::PeerId relay = peer(9);
	// on a tie the lower id wins, so peer(1) would, but through a relay it pays for two uplinks
	const std::vector<gfs::PeerId> both{peer(1), peer(2)};
	gfs::Por por;
	por.route(peer(1), relay);
	CHECK(por.choose(both, MIB).value() == peer(2));
	// once direct again, it is an equal source
	gfs::Por upgraded;
	upgraded.route(peer(1), relay);
	upgraded.route(peer(1), std::nullopt);
	CHECK(upgraded.choose(both, MIB).value() == peer(1));
	// a transfer through a relay loads it, so its other source loses to one behind another relay
	gfs::Por shared;
	shared.route(peer(1), relay);
	shared.route(peer(2), relay);
	shared.route(peer(3), peer(8));
	const std::vector<gfs::PeerId> first{peer(1)};
	REQUIRE(shared.choose(first, MIB).ok());
	CHECK(shared.backlog_s(relay) > 0.0);
	CHECK(shared.backlog_s(relay) == shared.backlog_s(peer(1)));
	const std::vector<gfs::PeerId> behind{peer(2), peer(3)};
	CHECK(shared.choose(behind, MIB).value() == peer(3));
	// the load ends with the transfer, even if the session moved to a direct path since
	shared.route(peer(1), std::nullopt);
	observe(shared, peer(1), MIB, 0.01);
	CHECK(shared.backlog_s(relay) == 0.0);
}

TEST_CASE("por: measures the discounted mean rate and delay of a peer"){
	gfs::Por por;
	observe(por, peer(1), MIB, 0.5);
	observe(por, peer(1), MIB, 0.5);
	CHECK(por.measured(peer(1)).bytes_per_s == 2 * MIB);
	CHECK(por.measured(peer(1)).delay_us == 500'000);
	observe(por, peer(2), MIB, 0.0);  // too fast to time: no rate, but a delay of 0
	CHECK_FALSE(por.measured(peer(2)).bytes_per_s.has_value());
	CHECK(por.measured(peer(2)).delay_us == 0);
	CHECK_FALSE(por.measured(peer(3)).delay_us.has_value());
}
