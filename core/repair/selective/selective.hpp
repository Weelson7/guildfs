// the advanced scan, selective scheduling as GridGraph skips inactive blocks: a pass looks only at
// the files that can need work. A settled file is skipped until a holder changes state, a delay or
// audit it waits on falls due, or a new version is listed. Every SCAN_FULL_EVERY passes it looks at
// every file again. The files are listed again only on such a full pass, when a holder changed
// state or a scrub found damage: a file written since is healthy until one of those.
#pragma once

#include <map>
#include <optional>
#include <random>
#include <set>
#include <string>

#include "repair/api.hpp"

namespace gfs{

class SelectiveScan final : public IRepairScan{
public:
	[[nodiscard]] bool lists(const RepairInputs &in, const Topology &keepers) override;
	[[nodiscard]] std::vector<size_t> active(std::span<ScanFile> files) override;
	void settled(const ScanFile &file, const Manifest &m) override;

private:
	// a holder as a pass saw it: since when this peer suspects it, and whether it is a live keeper
	struct Holder{
		std::optional<SteadyTime> since;
		bool kept = false;
		bool operator==(const Holder &) const = default;
	};
	// a settled file: the version a pass read, and when it needs a look again without any change
	struct Settled{
		uint64_t version = 0;
		std::optional<SteadyTime> due;
		uint64_t audit_pass = 0;
	};

	bool forget_changed(const RepairInputs &in, const Topology &keepers);

	std::map<std::string, Settled, std::less<>> files_;
	std::map<PeerId, Holder> holders_;
	std::map<PeerId, std::set<std::string>> held_;  // the settled files each peer holds a unit of
	uint64_t passes_ = 0;
	uint64_t damage_ = 0;  // RepairInputs::damage at the last pass
	SteadyTime now_;
	uint32_t audit_odds_ = 0;
	std::minstd_rand draw_{std::random_device{}()};
};

}  // namespace gfs
