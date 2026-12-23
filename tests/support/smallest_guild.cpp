#include "support/smallest_guild.hpp"

#include <memory>
#include <string>
#include <utility>

#include "engine/api.hpp"
#include "registry/registry.hpp"
#include "setup.hpp"
#include "transport/in_process/in_process.hpp"

namespace gfs::test{

struct Guild::Parts{
	struct Peer{
		std::unique_ptr<IStorageBackend> storage;
		std::unique_ptr<Node> node;
		std::unique_ptr<ITransport> transport;
	};

	explicit Parts(const GuildConfig &config){
		GuildFile file;
		file.config = config;
		registry = make_registry(file);
	}

	std::unique_ptr<IRegistry> registry;  // before identity, which reads it
	std::unique_ptr<IIdentityBackend> identity;
	Algorithms algorithms;
	InProcessHub hub;
	std::unique_ptr<ITransport> client_transport;
	std::vector<Peer> peers;
	Topology topology;
};

namespace{

Result<void> add_peers(Guild::Parts &parts, const GuildConfig &config){
	parts.topology.epoch = FIRST_EPOCH;
	for (uint32_t n = 1; n <= config.peers; ++n){
		const PeerId id = key_for(config, Role::peer, std::to_string(n)).public_key;
		Result<std::unique_ptr<IStorageBackend>> storage =
			parts.registry->storage(config.peer_capacity_bytes, {});
		if (!storage.ok()){
			return storage.error();
		}
		Guild::Parts::Peer peer;
		peer.storage = std::move(storage).value();
		peer.node = std::make_unique<Node>(*parts.identity, *peer.storage);
		peer.transport =
			std::make_unique<InProcessTransport>(parts.hub, Credential{.subject = id, .proof = {}});
		peer.transport->serve(
			[node = peer.node.get()](const Credential &from, FrameType type, ByteView payload){
				return node->handle(from, type, payload);
			});
		parts.topology.peers.push_back(PeerDescriptor{.id = id,
		                                              .domains = {0, 0, n},
		                                              .capacity_weight = 1.0,
		                                              .free_bytes = config.peer_capacity_bytes,
		                                              .alive = true});
		parts.peers.push_back(std::move(peer));
	}
	return {};
}

}  // namespace

Guild::Guild(std::unique_ptr<Parts> parts) : parts_(std::move(parts)) {}

Guild::~Guild() = default;

Result<SegmentRecord> Guild::write(const SegmentWrite &write){
	return write_segment(parts_->algorithms.services(parts_->client_transport.get(), write.storage_class),
	                     parts_->topology, write);
}

Result<Bytes> Guild::read(const SegmentRead &read, StorageClass storage_class){
	return read_segment(parts_->algorithms.services(parts_->client_transport.get(), storage_class), read);
}

const Topology &Guild::topology() const { return parts_->topology; }

GuildConfig small_config(){
	GuildConfig config;
	config.transport = "in_process";
	config.storage = "in_memory";
	config.redundancy = "replication";
	return config;
}

Result<std::unique_ptr<Guild>> compose(const GuildConfig &config){
	if (config.peers == 0){
		return Error{"a guild needs at least one peer"};
	}
	GuildConfig on_a_machine = config;
	on_a_machine.transport = "tcp_direct";
	const std::optional<std::string> why = invalid(on_a_machine);
	if (why || config.transport != "in_process"){
		return Error{why.value_or("unknown transport implementation '" + config.transport + "'")};
	}
	auto parts = std::make_unique<Guild::Parts>(config);
	const Member client{.id = key_for(config, Role::client).public_key, .capabilities = CLIENT_CAPABILITIES};
	parts->algorithms = parts->registry->algorithms(seed_secret(config));
	parts->identity = parts->registry->identity({client});
	parts->client_transport =
		std::make_unique<InProcessTransport>(parts->hub, parts->registry->credential_for(client));
	const Result<void> peers = add_peers(*parts, config);
	if (!peers.ok()){
		return peers.error();
	}
	return std::make_unique<Guild>(std::move(parts));
}

}  // namespace gfs::test
