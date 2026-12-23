// an in-process network of storage peers 1..n and a client (peer 0) that may read, write and
// free units in layer 0, built from the baseline implementations, for engine tests
#pragma once

#include <functional>
#include <memory>
#include <vector>

#include "engine/api.hpp"
#include "identity/flat_acl/flat_acl.hpp"
#include "storage/in_memory/in_memory.hpp"
#include "support/fixtures.hpp"
#include "transport/in_process/in_process.hpp"

namespace gfs::test{

// grants keys(first) to keys(last) `capabilities` in layer 0: the authors and approvers of engine
// tests, whose manifests carry no chain under FlatAcl
inline std::vector<AclEntry> signers(uint8_t first, uint8_t last, uint16_t capabilities){
	std::vector<AclEntry> entries;
	for (unsigned i = first; i <= last; ++i){
		entries.push_back(AclEntry{
			.subject = keys(static_cast<uint8_t>(i)).public_key, .layer = {0}, .capabilities = capabilities});
	}
	return entries;
}

inline constexpr uint16_t WRITE_AND_APPROVE = static_cast<uint16_t>(
	static_cast<uint16_t>(Capability::write) | static_cast<uint16_t>(Capability::approve_critical_delete));

struct StoragePeer{
	std::unique_ptr<InMemoryStorage> storage;
	std::unique_ptr<Node> node;
	std::unique_ptr<InProcessTransport> transport;
	std::unique_ptr<Chains> chains;  // the chained puts passing through, ended before the transport
};

struct Network{
	// the client may also free units, as a keeper does once a deletion's retention ends
	static constexpr uint16_t READ_WRITE = static_cast<uint16_t>(Capability::read) |
	                                       static_cast<uint16_t>(Capability::write) |
	                                       static_cast<uint16_t>(Capability::remove);

	// a real key with the client's rights, which signs chained writes
	static KeyPair writer() { return keys(200); }

	// a keyed network's peers are keys(i), so the acknowledgements they sign verify; the others are
	// peer(i), and theirs do not
	explicit Network(uint8_t n, uint64_t capacity = MiB, bool keyed = false)
		: identity(std::vector<AclEntry>{
			  AclEntry{.subject = peer(0), .layer = {0}, .capabilities = READ_WRITE},
			  AclEntry{.subject = writer().public_key, .layer = {0}, .capabilities = READ_WRITE}}),
		  client(hub, Credential{.subject = peer(0), .proof = {}}),
		  eligible(topology(n, capacity)){
		for (uint8_t i = 1; i <= n; ++i){
			const KeyPair key = keyed ? keys(i) : KeyPair{.public_key = peer(i), .secret_key = {}};
			eligible.peers[i - 1].id = key.public_key;
			StoragePeer p;
			p.storage = std::make_unique<InMemoryStorage>(capacity);
			p.node = std::make_unique<Node>(identity, *p.storage, [this] { return node_clock(); });
			p.transport =
				std::make_unique<InProcessTransport>(hub, Credential{.subject = key.public_key, .proof = {}});
			p.chains = std::make_unique<Chains>(*p.transport, key);
			p.transport->serve([node = p.node.get(), chains = p.chains.get()](
								   const Credential &from, FrameType type, ByteView payload){
				const auto store = [&](ByteView frame) { return node->handle(from, type, frame); };
				return type == FrameType::shard_put_chain ? chains->part(payload, store) : store(payload);
			});
			peers.push_back(std::move(p));
		}
	}

	std::function<uint64_t()> node_clock = wall_us;  // the holders' own clock
	FlatAcl identity;
	InProcessHub hub;
	InProcessTransport client;
	Topology eligible;
	std::vector<StoragePeer> peers;
};

}  // namespace gfs::test
