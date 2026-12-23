// BoundedQueue, with the stress test TSan runs (Roadmap P3): many producers, one consumer, a small
// queue, and every value delivered exactly once in per-producer order
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/bounded_queue.hpp"

namespace{

gfs::BoundedQueue<int>::Deadline in(std::chrono::milliseconds ms){
	return std::chrono::steady_clock::now() + ms;
}

constexpr std::chrono::milliseconds LONG{10'000};
constexpr std::chrono::milliseconds SHORT{20};

}  // namespace

TEST_CASE("bounded queue: first in, first out, within its capacity"){
	gfs::BoundedQueue<int> queue(3);
	for (int i = 0; i < 3; ++i){
		int v = i;
		CHECK(queue.push(v, in(LONG)));
	}
	int extra = 9;
	CHECK_FALSE(queue.push(extra, in(SHORT)));  // full
	CHECK(extra == 9);
	CHECK(queue.pop(in(LONG)) == 0);
	int next = 3;
	CHECK(queue.push(next, in(LONG)));
	CHECK(queue.pop(in(LONG)) == 1);
	CHECK(queue.pop(in(LONG)) == 2);
	CHECK(queue.pop(in(LONG)) == 3);
	CHECK_FALSE(queue.pop(in(SHORT)).has_value());
}

TEST_CASE("bounded queue: holds move-only values and releases them when popped"){
	gfs::BoundedQueue<std::unique_ptr<std::string>> queue(2);
	auto a = std::make_unique<std::string>("a");
	REQUIRE(queue.push(a, in(LONG)));
	CHECK(a == nullptr);
	const auto out = queue.pop(in(LONG));
	REQUIRE(out.has_value());
	CHECK((out && **out == "a"));
}

TEST_CASE("bounded queue: close wakes waiters, refuses pushes and still drains"){
	gfs::BoundedQueue<int> queue(1);
	int one = 1;
	REQUIRE(queue.push(one, in(LONG)));
	std::thread blocked([&]{
		int two = 2;
		CHECK_FALSE(queue.push(two, in(LONG)));  // waits on the full queue until closed
	});
	queue.close();
	blocked.join();
	CHECK_FALSE(queue.drained());
	CHECK(queue.pop(in(LONG)) == 1);
	CHECK(queue.drained());
	CHECK_FALSE(queue.pop(in(LONG)).has_value());
	int three = 3;
	CHECK_FALSE(queue.push(three, in(LONG)));
}

TEST_CASE("bounded queue: every wait ends by its deadline"){
	gfs::BoundedQueue<int> queue(1);
	const auto start = std::chrono::steady_clock::now();
	CHECK_FALSE(queue.pop(in(SHORT)).has_value());
	int one = 1;
	REQUIRE(queue.push(one, in(SHORT)));
	int two = 2;
	CHECK_FALSE(queue.push(two, in(SHORT)));
	CHECK(two == 2);
	CHECK(std::chrono::steady_clock::now() - start < LONG);
}

TEST_CASE("bounded queue: 8 producers, one consumer, each value once and in producer order"){
	constexpr int PRODUCERS = 8;
	constexpr int EACH = 5000;
	gfs::BoundedQueue<std::pair<int, int>> queue(4);
	std::vector<std::thread> producers;
	producers.reserve(PRODUCERS);
	for (int p = 0; p < PRODUCERS; ++p){
		producers.emplace_back([&queue, p]{
			for (int i = 0; i < EACH; ++i){
				std::pair<int, int> v{p, i};
				CHECK(queue.push(v, in(LONG)));
			}
		});
	}
	std::map<int, int> next;
	int received = 0;
	while (received < PRODUCERS * EACH){
		const auto v = queue.pop(in(LONG));
		REQUIRE(v.has_value());
		const auto [producer, sequence] = v.value_or(std::pair{-1, -1});
		CHECK(sequence == next[producer]);
		++next[producer];
		++received;
	}
	for (std::thread &t : producers){
		t.join();
	}
	for (int p = 0; p < PRODUCERS; ++p){
		CHECK(next[p] == EACH);
	}
}

TEST_CASE("bounded queue: a push into a full queue gives up at its deadline"){
	gfs::BoundedQueue<int> queue(1);
	int one = 1;
	int two = 2;
	REQUIRE(queue.push(one, in(LONG)));
	CHECK_FALSE(queue.push(two, in(std::chrono::milliseconds{20})));
	CHECK(two == 2);  // left untouched
	CHECK(queue.pop(in(LONG)) == 1);
}
