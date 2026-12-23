#include "repair/full/full.hpp"

#include <numeric>

namespace gfs{

std::vector<size_t> FullScan::active(std::span<ScanFile> files){
	std::vector<size_t> all(files.size());
	std::iota(all.begin(), all.end(), size_t{0});
	return all;
}

}  // namespace gfs
