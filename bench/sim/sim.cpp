#include "sim/sim.hpp"

#include <algorithm>
#include <chrono>
#include <deque>
#include <queue>
#include <string>
#include <tuple>

namespace gfs{

namespace{

// transfers per unit after which the simulator gives up on a scenario (sources that never come back)
constexpr uint64_t SIM_MAX_TRANSFERS_PER_UNIT = 100;

struct Source{
	const SourceSpec *spec = nullptr;
	double free_at_s = 0.0;
};

struct Transfer{
	double done_s = 0.0;
	uint64_t sequence = 0;  // breaks ties in issue order, so the run is deterministic
	FetchLog log;
	bool operator>(const Transfer &other) const{
		return std::tie(done_s, sequence) > std::tie(other.done_s, other.sequence);
	}
};

// the first outage of `spec` overlapping [start, end), if any
const Outage *outage_in(const SourceSpec &spec, double start, double end){
	const auto it = std::ranges::find_if(
		spec.outages, [&](const Outage &o) { return o.from_s < end && o.until_s > start; });
	return it == spec.outages.end() ? nullptr : &*it;
}

class Simulation{
public:
	Simulation(const FetchScenario &scenario, ISourceRouter &router)
		: scenario_(&scenario), router_(&router){
		for (const SourceSpec &s : scenario.sources){
			sources_[s.peer] = Source{.spec = &s, .free_at_s = 0.0};
			candidates_.push_back(s.peer);
		}
		for (uint32_t u = 0; u < scenario.units; ++u){
			pending_.push_back(u);
		}
	}

	Result<FetchResult> run(){
		for (double now_s = 0.0;;){
			while (!pending_.empty() && running_.size() < scenario_->in_flight){
				const Result<void> issued = issue(now_s);
				if (!issued.ok()){
					return issued.error();
				}
			}
			if (running_.empty()){
				return std::move(result_);
			}
			const Transfer t = running_.top();
			running_.pop();
			complete(t);
			if (result_.log.size() > uint64_t{scenario_->units} * SIM_MAX_TRANSFERS_PER_UNIT){
				return Error{"sim: more than " + std::to_string(SIM_MAX_TRANSFERS_PER_UNIT) +
				             " transfers per unit; the sources never recover"};
			}
			now_s = t.done_s;
		}
	}

private:
	// a transfer runs from when the uplink frees up; an outage fails it when it begins
	Result<void> issue(double now_s){
		const uint32_t unit = pending_.front();
		pending_.pop_front();
		const Result<PeerId> peer = router_->choose(candidates_, scenario_->unit_bytes);
		if (!peer.ok()){
			return peer.error();
		}
		const auto it = sources_.find(peer.value());
		if (it == sources_.end()){
			return Error{"sim: router chose peer " + short_hex(peer.value()) + ", not a source"};
		}
		Source &source = it->second;
		const double start = std::max(now_s, source.free_at_s);
		const double end = start + static_cast<double>(scenario_->unit_bytes) / source.spec->bytes_per_s;
		const Outage *outage = outage_in(*source.spec, start, end);
		const double timeout_s = std::chrono::duration<double>(RPC_TIMEOUT).count();
		const double done = outage == nullptr ? end : std::max(now_s, outage->from_s) + timeout_s;
		// a failed transfer does not occupy the uplink; the next one meets the outage in turn
		source.free_at_s = outage == nullptr ? end : start;
		running_.push(Transfer{.done_s = done,
		                       .sequence = sequence_++,
		                       .log = {.unit = unit,
		                               .peer = peer.value(),
		                               .issued_s = now_s,
		                               .done_s = done,
		                               .ok = outage == nullptr}});
		return {};
	}

	void complete(const Transfer &t){
		router_->observe(TransferSample{.peer = t.log.peer,
		                                .bytes = t.log.ok ? scenario_->unit_bytes : 0,
		                                .duration_ns = static_cast<uint64_t>(
											std::chrono::duration_cast<std::chrono::nanoseconds>(
												std::chrono::duration<double>(t.log.done_s - t.log.issued_s))
												.count()),
		                                .ok = t.log.ok});
		if (t.log.ok){
			result_.bytes[t.log.peer] += scenario_->unit_bytes;
			result_.makespan_s = std::max(result_.makespan_s, t.done_s);
		} else{
			pending_.push_back(t.log.unit);
		}
		result_.log.push_back(t.log);
	}

	const FetchScenario *scenario_;
	ISourceRouter *router_;
	std::map<PeerId, Source> sources_;
	std::vector<PeerId> candidates_;
	std::deque<uint32_t> pending_;
	std::priority_queue<Transfer, std::vector<Transfer>, std::greater<>> running_;
	uint64_t sequence_ = 0;
	FetchResult result_;
};

}  // namespace

Result<FetchResult> simulate_fetch(const FetchScenario &scenario, ISourceRouter &router){
	if (scenario.sources.empty() || scenario.in_flight == 0){
		return Error{"sim: a fetch needs a source and at least one transfer in flight"};
	}
	for (const SourceSpec &s : scenario.sources){
		if (s.bytes_per_s <= 0.0){
			return Error{"sim: source " + short_hex(s.peer) + " has no bandwidth"};
		}
	}
	return Simulation(scenario, router).run();
}

}  // namespace gfs
