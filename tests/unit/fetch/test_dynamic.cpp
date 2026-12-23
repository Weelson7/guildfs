#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <utility>
#include <vector>

#include "fetch/dynamic/dynamic.hpp"
#include "support/fixtures.hpp"

using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

namespace{

const std::vector<gfs::PeerId> HOLDERS{gfs::test::peer(1), gfs::test::peer(2), gfs::test::peer(3)};

// holders that each take their own time and succeed or fail: records every try and keeps the
// first good answer to each call, as the engine's slots do
struct Holders{
	std::map<gfs::PeerId, std::pair<Clock::duration, bool>> behave;
	std::mutex mutex;
	std::multiset<std::pair<size_t, gfs::PeerId>> tries;
	std::map<size_t, gfs::PeerId> answers;
	size_t dropped = 0;

	gfs::PieceCalls calls(size_t n, size_t width){
		return {
			.calls = n, .width = width, .holders = HOLDERS, .fetch = [this](size_t i, const gfs::PeerId &h){
				const auto [takes, ok] = behave.at(h);
				{
					const std::scoped_lock lock(mutex);
					tries.emplace(i, h);
				}
				std::this_thread::sleep_for(takes);
				const std::scoped_lock lock(mutex);
				if (ok && !answers.emplace(i, h).second){
					++dropped;
				}
				return ok;
			}};
	}
	size_t served_by(const gfs::PeerId &h){
		const std::scoped_lock lock(mutex);
		return static_cast<size_t>(
			std::ranges::count_if(answers, [&](const auto &a) { return a.second == h; }));
	}
};

// how long `run` took
template <typename Fn>
Clock::duration timed(const Fn &run){
	const Clock::time_point start = Clock::now();
	run();
	return Clock::now() - start;
}

}  // namespace

TEST_CASE("dynamic fetch: a holder that sleeps is hedged around, each call answered once"){
	Holders h;
	h.behave = {{HOLDERS[0], {1500ms, true}}, {HOLDERS[1], {2ms, true}}, {HOLDERS[2], {2ms, true}}};
	const gfs::DynamicScheduler scheduler;
	size_t served = 0;
	const Clock::duration took = timed([&] { served = scheduler.run(h.calls(6, 6)); });
	CHECK(served == 6);
	CHECK(took < 500ms);
	const std::scoped_lock lock(h.mutex);
	CHECK(h.answers.size() == 6);
	CHECK(std::set(h.tries.begin(), h.tries.end()).size() == h.tries.size());
}

TEST_CASE("dynamic fetch: with two of three holders silent a read takes a hedge delay, no deadline"){
	Holders h;
	h.behave = {{HOLDERS[0], {2s, false}}, {HOLDERS[1], {2s, false}}, {HOLDERS[2], {5ms, true}}};
	const gfs::DynamicScheduler scheduler;
	size_t served = 0;
	const Clock::duration took = timed([&] { served = scheduler.run(h.calls(4, 6)); });
	CHECK(served == 4);
	CHECK(took < 500ms);
	CHECK(h.served_by(HOLDERS[2]) == 4);
}

// 40 ms against 2: a sleep of 2 ms takes about 16 where the timer ticks at 64 Hz (Windows), and
// a call slower than the hedge delay of 50 ms would be tried twice
TEST_CASE("dynamic fetch: a fast holder serves more calls than a slow one"){
	Holders h;
	h.behave = {{HOLDERS[0], {40ms, true}}, {HOLDERS[1], {2ms, true}}, {HOLDERS[2], {2ms, true}}};
	const gfs::DynamicScheduler scheduler;
	CHECK(scheduler.run(h.calls(24, 6)) == 24);
	CHECK(h.served_by(HOLDERS[1]) > 2 * h.served_by(HOLDERS[0]));
	CHECK(h.served_by(HOLDERS[2]) > 2 * h.served_by(HOLDERS[0]));
	CHECK(h.dropped == 0);
}

TEST_CASE("dynamic fetch: a holder that failed takes no more calls while others serve"){
	Holders h;
	h.behave = {{HOLDERS[0], {1ms, false}}, {HOLDERS[1], {3ms, true}}, {HOLDERS[2], {3ms, true}}};
	const gfs::DynamicScheduler scheduler;
	CHECK(scheduler.run(h.calls(20, 6)) == 20);
	const std::scoped_lock lock(h.mutex);
	CHECK(std::ranges::count_if(h.tries, [](const auto &t) { return t.second == HOLDERS[0]; }) <= 2);
}

TEST_CASE("dynamic fetch: once every holder was tried and all are late, a read waits for one"){
	Holders h;
	h.behave = {{HOLDERS[0], {300ms, true}}, {HOLDERS[1], {300ms, true}}, {HOLDERS[2], {300ms, true}}};
	const gfs::DynamicScheduler scheduler;
	size_t served = 0;
	const Clock::duration took = timed([&] { served = scheduler.run(h.calls(1, 6)); });
	CHECK(served == 1);
	CHECK(took >= 250ms);
	const std::scoped_lock lock(h.mutex);
	CHECK(h.tries.size() == 3);
}

TEST_CASE("dynamic fetch: a hedge floor of 1 ms hedges a call the default floor waits for"){
	for (const auto &[floor, tries] : {std::pair{gfs::HEDGE_FLOOR, size_t{1}}, {1ms, size_t{3}}}){
		Holders h;
		// 40 ms: under the default floor of 50, and above two waits of 1 ms where a wait takes a timer
		// tick of 16 (Windows)
		h.behave = {{HOLDERS[0], {40ms, true}}, {HOLDERS[1], {40ms, true}}, {HOLDERS[2], {40ms, true}}};
		const gfs::DynamicScheduler scheduler(gfs::Hedge{.factor = gfs::HEDGE_FACTOR, .floor = floor});
		CHECK(scheduler.run(h.calls(1, 6)) == 1);
		const std::scoped_lock lock(h.mutex);
		CHECK(h.tries.size() == tries);
	}
}
