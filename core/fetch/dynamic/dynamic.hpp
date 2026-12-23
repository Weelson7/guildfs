// calls pulled, not dealt, as OpenMP's schedule(dynamic): a holder with a free slot takes the next
// call nobody made, so a fast holder serves more. Hedged as MapReduce's backup tasks (Dean and
// Ghemawat, OSDI 2004): a call out past the hedge delay is made again on another holder. run()
// returns once its answer is known; a loser ends by its deadline, joined by the next run() or the
// destructor.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "common/config.hpp"
#include "fetch/api.hpp"

namespace gfs{

// when a call is hedged: once out `factor` times the median of its read's served calls, never
// sooner than `floor`
struct Hedge{
	uint32_t factor = HEDGE_FACTOR;
	std::chrono::milliseconds floor = HEDGE_FLOOR;
};

class DynamicScheduler final : public IPieceScheduler{
public:
	explicit DynamicScheduler(Hedge hedge = {}) : hedge_(hedge) {}
	DynamicScheduler(const DynamicScheduler &) = delete;
	DynamicScheduler &operator=(const DynamicScheduler &) = delete;
	// waits for the losers still running, each until its call's deadline at most
	~DynamicScheduler() override { reap(true); }

	[[nodiscard]] size_t run(const PieceCalls &calls) const override;

	struct Read;

private:
	// a try that was still running when its read returned
	struct Loser{
		std::shared_ptr<Read> read;
		size_t at = 0;
		std::thread thread;
	};

	void reap(bool all) const;

	Hedge hedge_;
	mutable std::mutex mutex_;  // guards losers_
	mutable std::vector<Loser> losers_;
};

}  // namespace gfs
