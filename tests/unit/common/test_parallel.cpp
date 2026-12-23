// for_each_parallel: every index once, on at most `width` threads, each taking the next when free
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "common/parallel.hpp"

TEST_CASE("parallel: every index runs once, at most width at a time"){
	for (const size_t width : {size_t{1}, size_t{3}, size_t{8}}){
		std::vector<std::atomic<int>> runs(10);
		std::atomic<int> running{0};
		std::atomic<int> most{0};
		gfs::for_each_parallel(runs.size(), width, [&](size_t i){
			const int now = ++running;
			int seen = most.load();
			while (now > seen && !most.compare_exchange_weak(seen, now)){
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
			++runs[i];
			--running;
		});
		for (const std::atomic<int> &r : runs){
			CHECK(r.load() == 1);
		}
		CHECK(static_cast<size_t>(most.load()) <= width);
	}
}

TEST_CASE("parallel: the work runs on at most width threads, and nothing runs for none"){
	std::set<std::thread::id> where;
	std::mutex lock;
	gfs::for_each_parallel(4, 3, [&](size_t){
		const std::scoped_lock hold(lock);
		where.insert(std::this_thread::get_id());
	});
	CHECK(where.size() <= 3);  // the caller's thread among them, if it was quick enough to take one
	int calls = 0;
	gfs::for_each_parallel(0, 3, [&](size_t) { ++calls; });
	CHECK(calls == 0);
}

TEST_CASE("parallel: a slow index holds up only its own thread"){
	std::atomic<int> done_while_slow{0};
	std::atomic<bool> slow_running{false};
	gfs::for_each_parallel(6, 2, [&](size_t i){
		if (i == 0){
			slow_running = true;
			std::this_thread::sleep_for(std::chrono::milliseconds(300));
			slow_running = false;
			return;
		}
		while (i == 1 && !slow_running){
			std::this_thread::yield();
		}
		done_while_slow += slow_running ? 1 : 0;
	});
	CHECK(done_while_slow == 5);  // the other thread took every other index meanwhile
}
