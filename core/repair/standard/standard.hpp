// the repair pass, its audits and the purge, over the files the scan it is given orders
#pragma once

#include <map>
#include <memory>

#include "repair/api.hpp"

namespace gfs{

class StandardRepair final : public IRepair{
public:
	explicit StandardRepair(std::unique_ptr<IRepairScan> scan) : scan_(std::move(scan)) {}

	[[nodiscard]] Result<RepairReport> repair(const RepairInputs &s, const Topology &keepers,
	                                          LayerId layer) override;
	[[nodiscard]] Result<RepairReport> purge(const RepairInputs &s, const Topology &keepers,
	                                         LayerId layer) override;

private:
	std::unique_ptr<IRepairScan> scan_;
	std::map<LayerId, FileList> listed_;  // each layer's files as last listed, while the scan keeps them
};

}  // namespace gfs
