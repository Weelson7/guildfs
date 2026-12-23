// QuorumStore over keepers in one process: each keeper is a RecordReplica on an in-memory
// LocalStore behind an in-process endpoint
// a keeper can be taken down (it then refuses every call, as after a crash or across a partition)
// or slowed; writers 100 and up may read and write
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "control/local_store/local_store.hpp"
#include "control/quorum_store/quorum_store.hpp"
#include "control/quorum_store/records.hpp"
#include "control/quorum_store/replica.hpp"
#include "identity/flat_acl/flat_acl.hpp"
#include "placement/gcrush/gcrush.hpp"
#include "support/fixtures.hpp"
#include "transport/in_process/in_process.hpp"

namespace gfs::test{

inline constexpr uint8_t FIRST_WRITER = 100;
inline constexpr LayerId RECORDS_LAYER{0};

// what the app hands a QuorumStore: calls over `transport`, keepers placed by `placement`
inline QuorumServices services_over(ITransport &transport, const IPlacementStrategy &placement){
	return {
		.call = [&transport](const Call &call) { return transport.call(call); },
		.place =
			[&placement](const Topology &layout, const UnitId &seed, uint32_t count){
				return placement.place(
					layout,
					{.seed = seed, .units = count, .unit_bytes = 0, .storage_class = StorageClass::archive});
			},
		.proof = {},
		.next_counter = {}};
}

// what the app hands a RecordReplica: `identity`'s answers
inline RecordReplica::Authorize authorize_by(const IIdentityBackend &identity){
	return [&identity](const Credential &who, LayerId layer, Capability capability){
		return identity.authorize(who, layer, capability);
	};
}

struct Keeper{
	PeerId id;
	LocalStore records;
	std::unique_ptr<RecordReplica> replica;
	std::unique_ptr<InProcessTransport> endpoint;
	bool down = false;
	std::chrono::milliseconds delay{0};  // before each answer

	// the record this keeper holds for `key`, as stored
	[[nodiscard]] Record held(ByteView key){
		const Versioned v = records.get(key).value();
		return v.siblings.empty() ? Record{} : decode_record(v.siblings[0]).value();
	}
};

// all of it public: a test fixture whose parts the tests reach into
struct QuorumKeepers{
	explicit QuorumKeepers(uint8_t count) : layout_(topology(count, GiB)){
		std::vector<AclEntry> acl;
		for (uint8_t w = FIRST_WRITER; w < FIRST_WRITER + 10; ++w){
			acl.push_back(
				AclEntry{.subject = keys(w).public_key,
			             .layer = RECORDS_LAYER,
			             .capabilities = static_cast<uint16_t>(static_cast<uint16_t>(Capability::read) |
			                                                   static_cast<uint16_t>(Capability::write))});
		}
		identity_ = std::make_unique<FlatAcl>(std::move(acl));
		for (const PeerDescriptor &p : layout_.peers){
			auto k = std::make_unique<Keeper>();
			k->id = p.id;
			k->replica = std::make_unique<RecordReplica>(authorize_by(*identity_), k->records, RECORDS_LAYER);
			k->endpoint =
				std::make_unique<InProcessTransport>(hub_, Credential{.subject = p.id, .proof = {}});
			k->endpoint->serve([k = k.get()](const Credential &from, FrameType type, ByteView payload){
				std::this_thread::sleep_for(k->delay);
				return k->down ? Result<Bytes>(Error{"keeper is down"})
				               : k->replica->handle(from, type, payload);
			});
			keepers.push_back(std::move(k));
		}
	}

	// a QuorumStore for writer `n` (from FIRST_WRITER), with its own durable counter
	// with `parallel` it asks the keepers at once, each on its own thread
	// a failed keeper is skipped for `down_memory` after, none by default
	[[nodiscard]] std::unique_ptr<QuorumStore> writer(uint8_t n, bool parallel = false,
	                                                  std::chrono::milliseconds down_memory = {},
	                                                  std::chrono::milliseconds put_wait = {}){
		const KeyPair &k = *signers_.emplace_back(std::make_unique<KeyPair>(keys(n)));
		transports_.push_back(
			std::make_unique<InProcessTransport>(hub_, Credential{.subject = k.public_key, .proof = {}}));
		auto counter = std::make_shared<uint64_t>(0);
		QuorumServices services = services_over(*transports_.back(), placement_);
		services.signer = &k;
		services.salt = {n};
		services.next_counter = [counter] { return Result<uint64_t>(++*counter); };
		services.parallel = parallel;
		services.down_memory = down_memory;
		services.put_wait = put_wait;
		services.parallel_calls = parallel_calls;
		return std::make_unique<QuorumStore>(std::move(services), layout_);
	}

	[[nodiscard]] Keeper &keeper(const PeerId &id){
		for (auto &k : keepers){
			if (k->id == id){
				return *k;
			}
		}
		return *keepers.front();
	}

	std::vector<std::unique_ptr<Keeper>> keepers;
	size_t parallel_calls = MAX_PARALLEL_CALLS;      // the writers' from then on
	std::vector<std::unique_ptr<KeyPair>> signers_;  // the writers' keys, which their stores point to
	Topology layout_;
	InProcessHub hub_;
	Gcrush placement_;
	std::unique_ptr<FlatAcl> identity_;
	std::vector<std::unique_ptr<InProcessTransport>> transports_;
};

// the control conformance suite's view: one writer over its own keepers
class QuorumGuild final : public IControlPlaneBackend{
public:
	explicit QuorumGuild(uint8_t keepers = 3) : keepers_(keepers), store_(keepers_.writer(FIRST_WRITER)) {}

	[[nodiscard]] Topology layout() const override { return store_->layout(); }
	[[nodiscard]] Result<void> publish_layout(const Topology &next) override{
		return store_->publish_layout(next);
	}
	[[nodiscard]] Result<Versioned> get(ByteView key) override { return store_->get(key); }
	[[nodiscard]] Result<void> put(ByteView key, ByteView value, ByteView context) override{
		return store_->put(key, value, context);
	}
	[[nodiscard]] Result<Scan> scan(const ScanFrom &from) override { return store_->scan(from); }

private:
	QuorumKeepers keepers_;
	std::unique_ptr<QuorumStore> store_;
};

}  // namespace gfs::test
