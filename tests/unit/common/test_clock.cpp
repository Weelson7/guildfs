#include <doctest/doctest.h>

#include <chrono>
#include <cstdint>
#include <thread>

#include "common/clock.hpp"

TEST_CASE("mono_ns never goes backwards"){
	uint64_t prev = gfs::mono_ns();
	for (int i = 0; i < 100'000; ++i){
		const uint64_t now = gfs::mono_ns();
		REQUIRE(now >= prev);
		prev = now;
	}
}

TEST_CASE("mono_ns advances across a sleep"){
	const uint64_t start = gfs::mono_ns();
	// until a time point: MinGW's sleep_for may wake a fraction of a millisecond early
	std::this_thread::sleep_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(20));
	CHECK(gfs::mono_ns() - start >= 20'000'000);
}

TEST_CASE("wall_us is microseconds since the Unix epoch"){
	constexpr uint64_t year_2020_us = 1'577'836'800'000'000;
	const auto expected = std::chrono::duration_cast<std::chrono::microseconds>(
		std::chrono::system_clock::now().time_since_epoch());
	const uint64_t now = gfs::wall_us();
	CHECK(now > year_2020_us);
	CHECK(now - static_cast<uint64_t>(expected.count()) < 1'000'000);
}
