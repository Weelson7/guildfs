#include "chunking/gear/gear.hpp"

#include <array>

namespace gfs{

// NOLINTBEGIN(readability-magic-numbers): splitmix64's constants (Steele et al., OOPSLA 2014)
// the gear table: a fixed pseudo-random value per byte, the same on every peer
constexpr std::array<uint64_t, 256> GEAR = []{
	std::array<uint64_t, 256> table{};
	uint64_t x = 0;
	for (uint64_t &v : table){
		x += 0x9e3779b97f4a7c15ULL;
		uint64_t z = (x ^ (x >> 30U)) * 0xbf58476d1ce4e5b9ULL;
		z = (z ^ (z >> 27U)) * 0x94d049bb133111ebULL;
		v = z ^ (z >> 31U);
	}
	return table;
}();
// NOLINTEND(readability-magic-numbers)

size_t GearChunker::cut(ByteView window) const{
	uint64_t h = 0;
	for (size_t i = min_size_; i < window.size(); ++i){
		h = (h << 1U) + GEAR[std::to_integer<uint8_t>(window[i])];
		if ((h & mask_) == 0){
			return i + 1;
		}
	}
	return window.size();
}

}  // namespace gfs
