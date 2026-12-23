#include "fetch/static/static.hpp"

#include <cstdint>
#include <vector>

#include "common/parallel.hpp"

namespace gfs{

size_t StaticScheduler::run(const PieceCalls &c) const{
	const size_t n = c.holders.size();
	std::vector<uint8_t> served(c.calls, 0);  // one byte per call, each written by its own thread
	for_each_parallel(c.calls, c.width, [&](size_t i) { served[i] = c.fetch(i, c.holders[i % n]) ? 1 : 0; });
	for (size_t i = 0; i < c.calls; ++i){
		for (size_t h = 0; served[i] == 0 && h < n; ++h){
			served[i] = h != i % n && c.fetch(i, c.holders[h]) ? 1 : 0;
		}
		if (served[i] == 0){
			return i;
		}
	}
	return c.calls;
}

}  // namespace gfs
