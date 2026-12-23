// IPieceScheduler conformance (Architecture §3, §10.1): every implementation is listed in
// implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "fetch/api.hpp"
#include "fetch/dynamic/dynamic.hpp"
#include "fetch/static/static.hpp"
#include "support/fixtures.hpp"

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::IPieceScheduler>()> make;
};

std::vector<Implementation> implementations(){
	return {{"static", [] { return std::make_unique<gfs::StaticScheduler>(); }},
	        {"dynamic", [] { return std::make_unique<gfs::DynamicScheduler>(); }}};
}

const std::vector<gfs::PeerId> HOLDERS{gfs::test::peer(1), gfs::test::peer(2), gfs::test::peer(3)};

// records every attempt and how many ran at once, `fails` says which attempts fail
// each attempt lasts `hold`, or until more than the width run at once, so attempts that may overlap do
struct Attempts{
	std::function<bool(size_t, const gfs::PeerId &)> fails = [](size_t, const gfs::PeerId &){
		return false;
	};
	std::chrono::milliseconds hold{0};
	std::mutex mutex;
	std::condition_variable arrived;
	std::set<std::pair<size_t, gfs::PeerId>> made;
	std::vector<gfs::PeerId> asked;  // every attempt's holder, repeats kept
	size_t running = 0;
	size_t most = 0;

	gfs::PieceCalls calls(size_t n, size_t width){
		return {.calls = n,
		        .width = width,
		        .holders = HOLDERS,
		        .fetch = [this, width](size_t i, const gfs::PeerId &holder){
					{
						std::unique_lock lock(mutex);
						made.emplace(i, holder);
						asked.push_back(holder);
						most = std::max(most, ++running);
						arrived.notify_all();
						(void)arrived.wait_for(lock, hold, [&] { return running > width; });
						--running;
					}
					return !fails(i, holder);
				}};
	}
};

}  // namespace

TEST_CASE("fetch conformance: every call is made to a holder, at most width at once"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		for (const size_t width : {1UL, 4UL}){
			Attempts a;
			a.hold = std::chrono::milliseconds(20);
			CHECK(impl.make()->run(a.calls(10, width)) == 10);
			for (size_t i = 0; i < 10; ++i){
				CHECK(std::ranges::any_of(HOLDERS,
				                          [&](const gfs::PeerId &h) { return a.made.contains({i, h}); }));
			}
			CHECK(a.most <= width);
			CHECK(std::ranges::all_of(
				a.made, [](const auto &m) { return std::ranges::find(HOLDERS, m.second) != HOLDERS.end(); }));
		}
		Attempts none;
		CHECK(impl.make()->run(none.calls(0, 4)) == 0);
		CHECK(none.made.empty());
	}
}

TEST_CASE("fetch conformance: the width check sees calls made all at once"){
	Attempts all;
	all.hold = std::chrono::milliseconds(2000);
	const gfs::PieceCalls c = all.calls(10, 4);
	std::vector<std::thread> threads;
	threads.reserve(c.calls);
	for (size_t i = 0; i < c.calls; ++i){
		threads.emplace_back([&c, i] { (void)c.fetch(i, HOLDERS[0]); });
	}
	for (std::thread &t : threads){
		t.join();
	}
	CHECK(all.most > 4);
}

TEST_CASE("fetch conformance: a call a holder fails is served by another; one none serves stops"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		Attempts one_down;
		one_down.fails = [](size_t, const gfs::PeerId &h) { return h == gfs::test::peer(1); };
		CHECK(impl.make()->run(one_down.calls(6, 4)) == 6);
		Attempts lost;
		lost.fails = [](size_t i, const gfs::PeerId &) { return i == 2; };
		CHECK(impl.make()->run(lost.calls(6, 4)) == 2);
		for (const gfs::PeerId &h : HOLDERS){
			CHECK(lost.made.contains({2, h}));  // given up only once every holder failed it
		}
	}
}

TEST_CASE("fetch conformance: no holder is asked a call twice, and one that fails is asked little"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		Attempts down;
		down.fails = [](size_t, const gfs::PeerId &h) { return h == gfs::test::peer(1); };
		CHECK(impl.make()->run(down.calls(9, 4)) == 9);
		CHECK(down.asked.size() == down.made.size());
		CHECK(std::ranges::count(down.asked, gfs::test::peer(1)) <= 3);
		Attempts none_serve;
		none_serve.fails = [](size_t, const gfs::PeerId &) { return true; };
		CHECK(impl.make()->run(none_serve.calls(5, 4)) == 0);
		CHECK(none_serve.asked.size() == none_serve.made.size());
		CHECK(none_serve.made.size() <= 5 * HOLDERS.size());
	}
}
