// the baseline: every pass visits every durable file, in the order every scan shares
#pragma once

#include "repair/api.hpp"

namespace gfs{

class FullScan final : public IRepairScan{
public:
	[[nodiscard]] std::vector<size_t> active(std::span<ScanFile> files) override;
};

}  // namespace gfs
