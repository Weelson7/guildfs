// runs fn(i) for each i below n on up to `width` threads, the caller's among them
// each thread takes the next i when free, like schedule(dynamic), so a slow call holds up only itself
// its threads last one call: OpenMP's team, kept between calls, spun idle for 60% of a writer's
// processor time and gained nothing over them (performance.md, iteration 1)
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <thread>
#include <vector>

namespace gfs{

template <typename Fn>
void for_each_parallel(size_t n, size_t width, const Fn &fn){
	std::atomic<size_t> next{0};
	const auto work = [&]{
		for (size_t i = next++; i < n; i = next++){
			fn(i);
		}
	};
	std::vector<std::thread> threads;
	for (size_t t = 1; t < std::min(n, width); ++t){
		threads.emplace_back(work);
	}
	work();
	for (std::thread &t : threads){
		t.join();
	}
}

}  // namespace gfs
