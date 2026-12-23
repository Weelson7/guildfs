// discrete-event simulator (Roadmap P2, after Scavenger's sim/): one reader fetches units from
// source peers through any ISourceRouter, keeping a fixed number of transfers in flight
// each source's uplink is a FIFO server of fixed bandwidth, down for given intervals (churn); a
// transfer that meets an outage fails then, costing the reader RPC_TIMEOUT, and is fetched again
// a pure function of its inputs and the router's behaviour
#pragma once

#include <cstdint>
#include <map>
#include <vector>

#include "common/result.hpp"
#include "common/types.hpp"
#include "routing/api.hpp"

namespace gfs{

struct Outage{
	double from_s = 0.0;
	double until_s = 0.0;
};

struct SourceSpec{
	PeerId peer;
	double bytes_per_s = 0.0;
	std::vector<Outage> outages;
};

struct FetchScenario{
	std::vector<SourceSpec> sources;
	uint64_t unit_bytes = 0;
	uint32_t units = 0;
	uint32_t in_flight = 1;
};

struct FetchLog{
	uint32_t unit = 0;
	PeerId peer;
	double issued_s = 0.0;
	double done_s = 0.0;
	bool ok = false;
	auto operator<=>(const FetchLog &) const = default;
};

struct FetchResult{
	double makespan_s = 0.0;
	std::map<PeerId, uint64_t> bytes;  // delivered by each source
	std::vector<FetchLog> log;         // every transfer, in completion order
};

[[nodiscard]] Result<FetchResult> simulate_fetch(const FetchScenario &scenario, ISourceRouter &router);

}  // namespace gfs
