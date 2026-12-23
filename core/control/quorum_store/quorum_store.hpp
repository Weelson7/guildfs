// QuorumStore: the client side of path records quorum-replicated on keepers (Architecture §13.2,
// Dynamo, Garage). A put succeeds once METADATA_QUORUM of the key's replicas stored it; a get merges
// the answers, writes the merge back to stale replicas, and below a quorum answers marked incomplete.
// Thread-safe. Puts of one key go one after the other: one writer's dots on a key must follow each
// other, since covers() reads a counter as all below it. Contexts are encoded version vectors.
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <vector>

#include "common/call.hpp"
#include "control/api.hpp"
#include "control/quorum_store/records.hpp"

namespace gfs{

// what the store reaches the keepers through, handed in by whoever builds it
struct QuorumServices{
	std::function<Result<Bytes>(const Call &)> call;  // asks one keeper, through the transport
	// the `count` peers of `layout` that hold what `seed` names, as placement picks them
	std::function<Result<std::vector<PeerId>>(const Topology &layout, const UnitId &seed, uint32_t count)>
		place;
	const KeyPair *signer = nullptr;  // signs this writer's siblings
	// NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
	Bytes proof{};                                     // the signer's chain
	Salt salt{};                                       // its writer id's, unique to its durable counter
	std::function<Result<uint64_t>()> next_counter{};  // strictly increasing across restarts
	// NOLINTEND(readability-redundant-member-init)
	bool parallel = false;  // set only over a transport whose call() may run on several threads
	size_t parallel_calls = MAX_PARALLEL_CALLS;                  // keepers asked at once, when parallel
	std::chrono::milliseconds down_memory = KEEPER_DOWN_MEMORY;  // how long a failed keeper waits
	// keepers taken as failed for the first down_memory: asked only when the others fall short
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	std::vector<PeerId> unreached{};
	// how long a put waits for another put of its key to end; 0: the two rounds a put may take
	std::chrono::milliseconds put_wait{0};
	// the keys whose siblings a read never lets one replace another (RecordReplica's append_only)
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	std::function<bool(ByteView key)> append_only{};
};

class QuorumStore final : public IControlPlaneBackend{
public:
	// `keepers` is the layout whose peers hold records
	QuorumStore(QuorumServices services, Topology keepers);

	[[nodiscard]] Topology layout() const override;
	[[nodiscard]] Result<void> publish_layout(const Topology &next) override;
	[[nodiscard]] Result<Versioned> get(ByteView key) override;
	[[nodiscard]] Result<void> put(ByteView key, ByteView value, ByteView context) override;
	[[nodiscard]] Result<Scan> scan(const ScanFrom &from) override;

private:
	struct Keepers{
		Topology current;
		Topology previous;
	};
	[[nodiscard]] Keepers keepers() const;
	// the replicas of `key` in the current layout of `at` and, with `both`, in the previous one
	[[nodiscard]] Result<std::vector<PeerId>> replicas_for(const Keepers &at, ByteView key,
	                                                       bool both = false) const;
	// what the `replicas` of `key` answered, merged; the merge is written back to each replica that
	// answered with less (read repair)
	[[nodiscard]] Result<Versioned> settle(const Keepers &at, ByteView key,
	                                       const std::vector<PeerId> &replicas,
	                                       const std::vector<Result<Bytes>> &answers) const;
	struct Round;
	[[nodiscard]] Round round(const std::vector<PeerId> &all, const ScanFrom &from) const;
	[[nodiscard]] Result<Versioned> scanned(const Keepers &at, const Bytes &key, const Round &in) const;
	// waits, as long as a put can last, until no other put of `key` is in flight and marks this
	// one; false if it timed out
	[[nodiscard]] bool claim(const Bytes &key);
	void release(const Bytes &key);
	[[nodiscard]] Result<void> put_claimed(ByteView key, ByteView value, ByteView context);
	// sends `payload` to each of `peers` and returns each answer or error, by peer index; the
	// timeout covers the payload or an answer of `answer_bytes`. A peer that failed in the last
	// down_memory is asked only when the others fall short of a quorum.
	[[nodiscard]] std::vector<Result<Bytes>> ask(const std::vector<PeerId> &peers, FrameType type,
	                                             ByteView payload, uint64_t answer_bytes = 0) const;
	// which of `peers` failed an ask in the last down_memory
	[[nodiscard]] std::vector<bool> down_now(const std::vector<PeerId> &peers) const;
	void ask_some(const std::vector<PeerId> &peers, const std::vector<bool> &asking, const Call &call,
	              std::vector<Result<Bytes>> &out) const;

	QuorumServices services_;
	// a shared mutex, not a queue: every call reads the layouts, publish_layout alone changes them
	mutable std::shared_mutex layout_mutex_;
	Topology keepers_;
	Topology previous_;  // the layout before the last publish_layout, still read from
	// a mutex, not a queue: the counter is read, then written, in the writer's state
	std::mutex counter_mutex_;
	// a mutex and condition variable, not a queue: the keys with a put in flight, which a put of
	// the same key waits on; never held across a call
	std::mutex writing_mutex_;
	std::condition_variable written_;
	std::set<Bytes> writing_;
	// a mutex, not a queue: the asks of one call update the table in place. Keepers that failed an
	// ask, skipped until then while the others make a quorum.
	mutable std::mutex down_mutex_;
	mutable std::map<PeerId, std::chrono::steady_clock::time_point> down_until_;
};

}  // namespace gfs
