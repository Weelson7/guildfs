#include "fetch/dynamic/dynamic.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <optional>
#include <utility>

namespace gfs{

using Clock = std::chrono::steady_clock;

struct DynamicScheduler::Read{
	// one call made to one holder
	struct Try{
		size_t call = 0;
		size_t holder = 0;
		Clock::time_point start;
		bool ended = false;
	};
	// whether a holder served the call, how many of its tries run, and when the last one began
	struct Call{
		bool served = false;
		size_t running = 0;
		Clock::time_point last;
	};

	explicit Read(const PieceCalls &c)
		: fetch(c.fetch),
		  holders(c.holders.begin(), c.holders.end()),
		  calls(c.calls),
		  tried(c.calls * c.holders.size(), 0),
		  running(c.holders.size(), 0),
		  failed(c.holders.size(), 0) {}

	std::function<bool(size_t, const PeerId &)> fetch;
	std::vector<PeerId> holders;
	std::mutex mutex;  // guards everything below
	std::condition_variable changed;
	std::vector<Try> tries;
	std::vector<Call> calls;
	std::vector<uint8_t> tried;         // [call * holders + holder]: whether it was asked that call
	std::vector<size_t> running;        // per holder: its tries still running
	std::vector<uint8_t> failed;        // per holder: whether it failed a call of this read
	std::vector<Clock::duration> took;  // how long each served call's first good try took
	size_t busy = 0;                    // tries still running
};

namespace{

using Read = DynamicScheduler::Read;

// the floor alone until the first call comes back
Clock::duration hedge_delay(const Read &r, const Hedge &h){
	const Clock::duration floor = h.floor;
	if (r.took.empty()){
		return floor;
	}
	std::vector<Clock::duration> took = r.took;
	const auto mid = took.begin() + static_cast<std::ptrdiff_t>(took.size() / 2);
	std::nth_element(took.begin(), mid, took.end());
	return std::max(floor, *mid * h.factor);
}

bool asked(const Read &r, size_t call, size_t holder){
	return r.tried[call * r.holders.size() + holder] != 0;
}

// whether every holder failed the call
bool dead(const Read &r, size_t i){
	const Read::Call &c = r.calls[i];
	bool all = true;
	for (size_t h = 0; h < r.holders.size(); ++h){
		all = all && asked(r, i, h);
	}
	return !c.served && c.running == 0 && all;
}

// whether a holder failed a call of this read, or has one out since before `late`
bool suspect(const Read &r, size_t h, Clock::time_point late){
	return r.failed[h] != 0 || std::ranges::any_of(r.tries, [&](const Read::Try &t){
			   return !t.ended && t.holder == h && t.start <= late;
		   });
}

// whether a holder that is not suspect has not been asked call i
bool others_left(const Read &r, size_t i, Clock::time_point late){
	for (size_t h = 0; h < r.holders.size(); ++h){
		if (!asked(r, i, h) && !suspect(r, h, late)){
			return true;
		}
	}
	return false;
}

// the call holder h takes next, of the first `limit`: the first no try is running for, else the
// one out longest since before `late`. A suspect holder takes only a call no other holder is left
// for.
std::optional<size_t> next_call(const Read &r, size_t h, Clock::time_point late, size_t limit){
	const bool doubtful = suspect(r, h, late);
	std::optional<size_t> hedge;
	Clock::time_point oldest = late;
	for (size_t i = 0; i < limit; ++i){
		const Read::Call &c = r.calls[i];
		if (c.served || asked(r, i, h) || (doubtful && others_left(r, i, late))){
			continue;
		}
		if (c.running == 0){
			return i;
		}
		if (c.last <= oldest){
			oldest = c.last;
			hedge = i;
		}
	}
	return hedge;
}

void end_try(Read &r, size_t k, bool ok){
	const std::scoped_lock lock(r.mutex);
	Read::Try &t = r.tries[k];
	Read::Call &c = r.calls[t.call];
	t.ended = true;
	--c.running;
	--r.running[t.holder];
	--r.busy;
	if (ok && !c.served){
		c.served = true;
		r.took.push_back(Clock::now() - t.start);
	}
	r.failed[t.holder] = ok ? r.failed[t.holder] : 1;
	r.changed.notify_all();
}

// makes call i to holder h on a thread of its own; under r's lock
void launch(const std::shared_ptr<Read> &r, size_t i, size_t h, std::vector<std::thread> &threads){
	const size_t k = r->tries.size();
	r->tries.push_back({.call = i, .holder = h, .start = Clock::now(), .ended = false});
	r->tried[i * r->holders.size() + h] = 1;
	++r->calls[i].running;
	r->calls[i].last = r->tries.back().start;
	++r->running[h];
	++r->busy;
	threads.emplace_back([r, k, i, holder = r->holders[h]] { end_try(*r, k, r->fetch(i, holder)); });
}

// gives each holder with a free slot its next calls, up to the first call every holder failed
void start(const std::shared_ptr<Read> &r, size_t width, Clock::time_point late,
           std::vector<std::thread> &threads){
	const size_t n = std::max<size_t>(1, r->holders.size());
	const size_t slots = (width + n - 1) / n;
	size_t limit = 0;
	while (limit < r->calls.size() && !dead(*r, limit)){
		++limit;
	}
	for (size_t h = 0; h < r->holders.size(); ++h){
		while (r->busy < width && r->running[h] < slots){
			const std::optional<size_t> i = next_call(*r, h, late, limit);
			if (!i.has_value()){
				break;
			}
			launch(r, *i, h, threads);
		}
	}
}

// how many calls from the first were served, once that is known and only losers still run
std::optional<size_t> finished(const Read &r){
	for (size_t i = 0; i < r.calls.size(); ++i){
		if (!r.calls[i].served){
			const bool running =
				std::ranges::any_of(r.calls, [](const Read::Call &c) { return !c.served && c.running > 0; });
			return dead(r, i) && !running ? std::optional<size_t>(i) : std::nullopt;
		}
	}
	return r.calls.size();
}

// when the next running try will be out longer than `delay`, if one will
std::optional<Clock::time_point> next_late(const Read &r, Clock::duration delay){
	const Clock::time_point now = Clock::now();
	std::optional<Clock::time_point> next;
	for (const Read::Try &t : r.tries){
		const Clock::time_point at = t.start + delay;
		if (!t.ended && at > now && at < next.value_or(Clock::time_point::max())){
			next = at;
		}
	}
	return next;
}

}  // namespace

size_t DynamicScheduler::run(const PieceCalls &c) const{
	reap(false);
	const auto r = std::make_shared<Read>(c);
	std::vector<std::thread> threads;
	std::unique_lock lock(r->mutex);
	std::optional<size_t> answer = finished(*r);
	while (!answer.has_value()){
		const Clock::duration delay = hedge_delay(*r, hedge_);
		start(r, c.width, Clock::now() - delay, threads);
		// until a try is late or ends; bounded all the same, and the loop looks again
		r->changed.wait_until(lock, next_late(*r, delay).value_or(Clock::now() + RPC_TIMEOUT));
		answer = finished(*r);
	}
	lock.unlock();
	{
		const std::scoped_lock keep(mutex_);
		for (size_t k = 0; k < threads.size(); ++k){
			losers_.push_back({.read = r, .at = k, .thread = std::move(threads[k])});
		}
	}
	reap(false);
	return *answer;
}

// joins the losers that ended, or all of them
void DynamicScheduler::reap(bool all) const{
	const std::scoped_lock lock(mutex_);
	std::erase_if(losers_, [all](Loser &l){
		bool ended = all;
		{
			const std::scoped_lock read(l.read->mutex);
			ended = ended || l.read->tries[l.at].ended;
		}
		if (ended){
			l.thread.join();
		}
		return ended;
	});
}

}  // namespace gfs
