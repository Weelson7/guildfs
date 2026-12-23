// the registry: keys by name, per-class redundancy, and the credentials members present
#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "chunking/fixed/fixed.hpp"
#include "chunking/gear/gear.hpp"
#include "config.hpp"
#include "control/local_store/local_store.hpp"
#include "fetch/dynamic/dynamic.hpp"
#include "fetch/static/static.hpp"
#include "file/api.hpp"
#include "identity/delegation_chain/delegation_chain.hpp"
#include "identity/delegation_chain/revocations.hpp"
#include "liveness/heartbeat/heartbeat.hpp"
#include "liveness/swim/swim.hpp"
#include "placement/gcrush/gcrush.hpp"
#include "registry/registry.hpp"
#include "support/certificates.hpp"
#include "support/network.hpp"
#include "support/os.hpp"
#include "support/refusing.hpp"
#include "support/scratch_dir.hpp"
#include "wire/bytes.hpp"
#include "write/chain/chain.hpp"
#include "write/direct/direct.hpp"

namespace{

const char *const GUILD = R"([[peer]]
name = "nas"
host = "10.0.0.1"
port = 7101
capacity = 100
keeper = true

[[peer]]
name = "laptop"
host = "10.0.0.2"
port = 7101
capacity = 100
)";

// the registry of a guild of `config` that lists no peers
std::unique_ptr<gfs::IRegistry> registry_of(const gfs::GuildConfig &config){
	gfs::GuildFile file;
	file.config = config;
	return gfs::make_registry(file);
}

// how many revocations of the root `control` holds whose signature holds, as a fresh registry of
// `file` reads and keeps them
size_t revocations_in(const gfs::GuildFile &file, gfs::IControlPlaneBackend &control){
	const auto registry = gfs::make_registry(file);
	gfs::LocalStore kept;
	REQUIRE(registry->read_revocations(control, &kept).ok());
	const gfs::Versioned record = kept.get(gfs::test::text("revocations")).value();
	return record.siblings.empty() ? 0 : record.siblings[0].size() / gfs::REVOCATION_BYTES;
}

// the dot counter `state` keeps for its writer
uint64_t counter_in(gfs::test::FlakyControl &state){
	const gfs::Versioned stored = state.store.get(gfs::test::text("quorum/counter")).value();
	return stored.siblings.empty() ? 0 : gfs::Reader(stored.siblings[0]).u64();
}

}  // namespace

TEST_CASE("registry: credentials grant each member exactly its capabilities, under both backends"){
	for (const char *identity : {"delegation_chain", "flat_acl"}){
		CAPTURE(identity);
		gfs::GuildFile file = gfs::parse_guild_file(GUILD).value();
		file.config.identity = identity;
		const auto registry = gfs::make_registry(file);
		const auto members = gfs::members_of(file);
		const auto backend = registry->identity(members);
		const auto allows = [&](const gfs::Member &m, gfs::Capability c){
			return backend->authorize(registry->credential_for(m), gfs::CLIENT_LAYER, c).ok();
		};
		const gfs::Member &client = members[0];
		const gfs::Member &keeper = members[1];
		const gfs::Member &desktop = members[2];
		for (const gfs::Member *m : {&client, &keeper, &desktop}){
			CHECK(allows(*m, gfs::Capability::read));
			CHECK_FALSE(allows(*m, gfs::Capability::admin));
		}
		// only clients write paths, a peer reads and stores, a keeper also repairs
		CHECK(allows(client, gfs::Capability::write));
		CHECK_FALSE(allows(keeper, gfs::Capability::write));
		CHECK_FALSE(allows(desktop, gfs::Capability::write));
		CHECK_FALSE(allows(client, gfs::Capability::store_plaintext));
		CHECK(allows(desktop, gfs::Capability::store_plaintext));
		CHECK(allows(keeper, gfs::Capability::keeper));
		CHECK_FALSE(allows(desktop, gfs::Capability::keeper));
		// a member of another guild is refused
		gfs::GuildFile other = file;
		other.config.seed = 99;
		const auto stranger = gfs::make_registry(other);
		const gfs::Member outsider = gfs::members_of(other)[1];
		CHECK_FALSE(
			backend->authorize(stranger->credential_for(outsider), gfs::CLIENT_LAYER, gfs::Capability::read)
				.ok());
	}
}

TEST_CASE("registry: an approval counts only from a decider the guild names"){
	const gfs::GuildConfig config;
	const auto registry = registry_of(config);
	const auto approve = static_cast<uint16_t>(gfs::Capability::approve_critical_delete);
	// both hold a certificate that grants approving; the guild names only the first
	const gfs::Member named{.id = gfs::key_for(config, gfs::Role::user, "ann").public_key,
	                        .capabilities = static_cast<uint16_t>(gfs::CLIENT_CAPABILITIES | approve)};
	gfs::Member invited = named;
	invited.id = gfs::key_for(config, gfs::Role::user, "bob").public_key;
	const auto identity = registry->identity({named});
	const auto asks = [&](const gfs::Member &m, gfs::Capability c){
		return identity->authorize(registry->credential_for(m), gfs::CLIENT_LAYER, c);
	};
	CHECK(asks(named, gfs::Capability::approve_critical_delete).ok());
	const gfs::Result<void> refused = asks(invited, gfs::Capability::approve_critical_delete);
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("not a decider the guild names") != std::string::npos);
	CHECK(asks(invited, gfs::Capability::write).ok());  // what it does alone, it still may
	const gfs::Credential who = registry->credential_for(invited);
	CHECK_FALSE(identity
	                ->authorize_at(who, gfs::CLIENT_LAYER, gfs::Capability::approve_critical_delete,
	                               registry->clock()())
	                .ok());
	CHECK(identity->authorize_at(who, gfs::CLIENT_LAYER, gfs::Capability::read, registry->clock()()).ok());
}

TEST_CASE("registry: a keeper's powers count only for a keeper the guild names"){
	const gfs::GuildConfig config;
	const auto registry = registry_of(config);
	// both hold a certificate that grants KEEPER and DELETE, as a relay's did; the guild names one
	const gfs::Member named{.id = gfs::key_for(config, gfs::Role::peer, "k").public_key,
	                        .capabilities = gfs::peer_capabilities(true, true)};
	gfs::Member relay = named;
	relay.id = gfs::key_for(config, gfs::Role::peer, "relay").public_key;
	const auto identity = registry->identity({named, {.id = relay.id, .capabilities = 0}});
	for (const gfs::Capability c : {gfs::Capability::keeper, gfs::Capability::remove}){
		CHECK(identity->authorize(registry->credential_for(named), gfs::CLIENT_LAYER, c).ok());
		const gfs::Result<void> refused = identity->authorize_at(registry->credential_for(relay),
		                                                         gfs::CLIENT_LAYER, c, registry->clock()());
		REQUIRE_FALSE(refused.ok());
		CHECK(refused.error().message.find("not a keeper the guild names") != std::string::npos);
	}
	CHECK(
		identity->authorize(registry->credential_for(relay), gfs::CLIENT_LAYER, gfs::Capability::relay).ok());
}

TEST_CASE("registry: revocations are one record, joined across writers; junk and failures are not"){
	const gfs::GuildFile file = gfs::parse_guild_file(GUILD).value();
	const auto registry = gfs::make_registry(file);
	REQUIRE(registry->root_key() != nullptr);
	const gfs::KeyPair root_key = *registry->root_key();
	gfs::test::FlakyControl control;
	const gfs::PeerId nas = gfs::peer_id(file, file.peers[0]);
	const gfs::PeerId laptop = gfs::peer_id(file, file.peers[1]);
	REQUIRE(registry->revoke(control, root_key, laptop, 0).ok());
	REQUIRE(registry->revoke(control, root_key, laptop, 0).ok());  // the same one again
	// another writer, who did not see that record, adds a revocation and junk as a sibling
	gfs::Revocation forged = gfs::revocation_of(root_key, nas, 0);
	forged.serial += 2;  // its signature no longer matches
	gfs::Bytes concurrent = gfs::encode_revocation(forged);
	concurrent.resize(concurrent.size() + 5);  // and a cut entry after it
	const gfs::Bytes key = gfs::test::text("revocations");
	REQUIRE(control.put(key, concurrent, {}).ok());
	CHECK(revocations_in(file, control) == 1);
	const auto reader = gfs::make_registry(file);
	REQUIRE(reader->read_revocations(control, nullptr).ok());
	const gfs::Topology read = reader->without_revoked(gfs::layout_of(file));
	CHECK(read.peers[0].alive);
	CHECK_FALSE(read.peers[1].alive);
	// only a founder revokes, and its next addition joins the siblings into one record
	CHECK(registry->revoke(control, gfs::new_key(), nas, 0).error().message == "only a founder revokes");
	CHECK(control.get(key).value().siblings.size() == 2);
	REQUIRE(registry->revoke(control, root_key, nas, 0).ok());
	CHECK(control.get(key).value().siblings.size() == 1);
	CHECK(control.get(key).value().siblings[0].size() == 2 * gfs::REVOCATION_BYTES);
	CHECK(revocations_in(file, control) == 2);
	control.fail_get = true;
	CHECK(registry->revoke(control, root_key, laptop, 0).error().message == "flaky control: get");
	CHECK(registry->read_revocations(control, nullptr).error().message == "flaky control: get");
}

TEST_CASE("registry: revocations are kept in the state, and a keeper puts back what was lost"){
	const gfs::GuildFile file = gfs::parse_guild_file(GUILD).value();
	const auto issuer = gfs::make_registry(file);
	REQUIRE(issuer->root_key() != nullptr);
	gfs::test::FlakyControl control;
	gfs::LocalStore state;
	REQUIRE(issuer->revoke(control, *issuer->root_key(), gfs::peer_id(file, file.peers[1]), 0).ok());
	const auto registry = gfs::make_registry(file);
	CHECK(registry->sync_revocations(control, state, true).empty());
	CHECK(revocations_in(file, state) == 1);
	// a member with WRITE empties the record: a keeper puts it back, a peer that is none does not
	const gfs::Bytes key = gfs::test::text("revocations");
	REQUIRE(control.put(key, {}, control.get(key).value().context).ok());
	CHECK(registry->sync_revocations(control, state, false).empty());
	CHECK(registry->sync_revocations(control, state, true) == "revocations: put back what the record lost");
	CHECK(revocations_in(file, control) == 1);
	REQUIRE(control.put(key, {}, control.get(key).value().context).ok());
	control.fail_put = true;
	CHECK(registry->sync_revocations(control, state, true) == "revocations: flaky control: put");
	control.fail_get = true;
	CHECK(registry->sync_revocations(control, state, true) == "revocations: flaky control: get");
	// a state that refuses them is said too, beside what else failed
	gfs::test::FlakyControl refusing;
	refusing.fail_put = true;
	CHECK(registry->sync_revocations(control, refusing, true) ==
	      "revocations: not kept: flaky control: put; revocations: flaky control: get");
	control.fail_get = false;
	CHECK(registry->sync_revocations(control, refusing, false) ==
	      "revocations: not kept: flaky control: put");
	CHECK(registry->read_revocations(control, &refusing).error().message == "flaky control: put");
}

TEST_CASE("registry: a stored revocation whose signature fails is neither read nor kept"){
	const gfs::GuildFile file = gfs::parse_guild_file(GUILD).value();
	const auto registry = gfs::make_registry(file);
	REQUIRE(registry->root_key() != nullptr);
	gfs::Revocation forged = gfs::revocation_of(*registry->root_key(), gfs::peer_id(file, file.peers[1]), 0);
	forged.signature[0] = static_cast<uint8_t>(forged.signature[0] ^ 1U);
	gfs::LocalStore control;
	const gfs::Bytes key = gfs::test::text("revocations");
	REQUIRE(control.put(key, gfs::encode_revocation(forged), {}).ok());
	CHECK(revocations_in(file, control) == 0);
	// kept in the state it was read from, the record loses it
	CHECK(registry->sync_revocations(control, control, false).empty());
	CHECK(control.get(key).value().siblings == std::vector<gfs::Bytes>{gfs::Bytes{}});
}

TEST_CASE("registry: a revoked peer gets no units, and a peer already down stays down"){
	const gfs::GuildFile file = gfs::parse_guild_file(GUILD).value();
	const auto registry = gfs::make_registry(file);
	REQUIRE(registry->root_key() != nullptr);
	gfs::Topology layout = gfs::layout_of(file);
	REQUIRE(layout.peers.size() >= 2);
	layout.peers[1].alive = false;
	gfs::LocalStore control;
	REQUIRE(registry->revoke(control, *registry->root_key(), layout.peers[0].id, 0).ok());
	const gfs::Topology kept = registry->without_revoked(layout);
	CHECK_FALSE(kept.peers[0].alive);
	CHECK_FALSE(kept.peers[1].alive);
}

TEST_CASE("registry: a founder makes a founder, whose invitations hold once the guild names it"){
	const uint64_t now = gfs::wall_us();
	const gfs::Identity first = gfs::new_root(now);
	const gfs::Identity second = gfs::invite(first, "founder", gfs::new_key(), now).value();
	CHECK(second.layer_secret == first.layer_secret);
	const gfs::Identity ann = gfs::invite(first, "member", gfs::new_key(), now).value();
	CHECK(gfs::invite(ann, "founder", gfs::new_key(), now).error().message ==
	      "invite: only a founder makes a founder");
	const gfs::Identity bob = gfs::invite(second, "member", gfs::new_key(), now).value();
	gfs::GuildConfig config;
	config.root = first.key.public_key;
	const auto admits = [&](const gfs::Identity &who){
		const auto registry = registry_of(config);
		return registry->identity({})
		    ->authorize({.subject = who.key.public_key, .proof = who.chain}, gfs::CLIENT_LAYER,
		                gfs::Capability::write)
		    .ok();
	};
	// until a charter names the second founder, its chains end at a key the guild does not trust
	CHECK(admits(ann));
	CHECK_FALSE(admits(bob));
	CHECK_FALSE(admits(second));
	config.founders = {first.key.public_key, second.key.public_key};
	CHECK(admits(ann));
	CHECK(admits(bob));
	CHECK(admits(second));
	// the first founder lost and replaced: the guild keeps its name, and the members it invited go
	config.founders = {second.key.public_key};
	CHECK(admits(bob));
	CHECK_FALSE(admits(ann));
}

TEST_CASE("registry: any founder revokes any member, and a member's own entry is dropped"){
	const uint64_t now = gfs::wall_us();
	const gfs::Identity first = gfs::new_root(now);
	const gfs::Identity second = gfs::invite(first, "founder", gfs::new_key(), now).value();
	const gfs::Identity ann = gfs::invite(first, "member", gfs::new_key(), now).value();
	const gfs::Identity bob = gfs::invite(second, "member", gfs::new_key(), now).value();
	gfs::GuildConfig config;
	config.root = first.key.public_key;
	config.founders = {first.key.public_key, second.key.public_key};
	const auto issuer = registry_of(config);
	gfs::LocalStore control;
	REQUIRE(issuer->revoke(control, second.key, bob.key.public_key, 0).ok());
	const gfs::Identity cat = gfs::invite(first, "member", gfs::new_key(), now).value();
	// the first founder's member, by the second: from an hour ahead, so it is served until then
	REQUIRE(issuer->revoke(control, second.key, ann.key.public_key, 0).ok());
	REQUIRE(issuer->revoke(control, second.key, cat.key.public_key, now + 3'600'000'000).ok());
	// a member's own entry in the record is dropped at the next addition, the founders' are kept
	const gfs::Bytes key = gfs::test::text("revocations");
	const gfs::Bytes junk = gfs::encode_revocation(gfs::revoke(ann.key, 1));
	REQUIRE(control.put(key, junk, {}).ok());  // a sibling, as from a writer who saw nothing
	REQUIRE(issuer->revoke(control, first.key, gfs::new_key().public_key, 0).ok());
	CHECK(control.get(key).value().siblings[0].size() == 4 * gfs::REVOCATION_BYTES);
	const auto reader = registry_of(config);
	REQUIRE(reader->read_revocations(control, nullptr).ok());
	const auto identity = reader->identity({});
	const auto admits = [&](const gfs::Identity &who){
		return identity
		    ->authorize({.subject = who.key.public_key, .proof = who.chain}, gfs::CLIENT_LAYER,
		                gfs::Capability::write)
		    .ok();
	};
	CHECK_FALSE(admits(bob));
	CHECK_FALSE(admits(ann));
	CHECK(admits(cat));
	CHECK(reader->revoked(cat.key.public_key));
	CHECK_FALSE(reader->revoked(second.key.public_key));
	// no unit goes to a revoked peer, from the moment its revocation is known
	gfs::Topology layout;
	for (const gfs::PeerId &id : {cat.key.public_key, bob.key.public_key, second.key.public_key}){
		layout.peers.push_back({});
		layout.peers.back().id = id;
		layout.peers.back().alive = true;
	}
	const gfs::Topology kept = reader->without_revoked(layout);
	CHECK_FALSE(kept.peers[0].alive);
	CHECK_FALSE(kept.peers[1].alive);
	CHECK(kept.peers[2].alive);
}

TEST_CASE("registry: each storage class writes its own spec, and every replication count reads"){
	gfs::GuildConfig config;
	config.redundancy = "replication";
	config.replicas = {1, 2, 4};
	const gfs::Algorithms a = registry_of(config)->algorithms({});
	const gfs::RedundancyChoice choice = a.choice();
	for (const auto c : {gfs::StorageClass::swarm, gfs::StorageClass::archive, gfs::StorageClass::critical}){
		CAPTURE(gfs::name_of(c));
		const gfs::RedundancySpec spec = choice.spec_for(c);
		CHECK(gfs::unit_count(spec) == config.replicas.at(static_cast<size_t>(c)));
		REQUIRE(choice.scheme_for(spec) != nullptr);
		CHECK(choice.scheme_for(spec)->unit_count() == gfs::unit_count(spec));
		CHECK(a.services(nullptr, c).redundancy == choice.scheme_for(spec));
	}
	// a count no class writes today still reads back, as guild.toml may have changed since
	const auto *three =
		choice.scheme_for({.kind = gfs::RedundancyKind::replication, .data_units = 3, .parity_units = 0});
	REQUIRE(three != nullptr);
	CHECK(three->unit_count() == 3);
	CHECK(choice.scheme_for({.kind = gfs::RedundancyKind::replication, .data_units = 0, .parity_units = 0}) ==
	      nullptr);
	CHECK(choice.scheme_for({.kind = gfs::RedundancyKind::replication,
	                         .data_units = static_cast<uint8_t>(gfs::MAX_REPLICAS + 1),
	                         .parity_units = 0}) == nullptr);
	CHECK(choice.scheme_for({.kind = gfs::RedundancyKind::erasure, .data_units = 2, .parity_units = 2})
	          ->unit_count() == 4);
	CHECK(choice.scheme_for({.kind = gfs::RedundancyKind::replication, .data_units = 2, .parity_units = 1}) ==
	      nullptr);
	// under erasure, Archive and Critical write k + m units, and any code up to 16 units reads
	gfs::GuildConfig coded;
	coded.redundancy = "erasure";
	coded.erasure_data = 2;
	coded.erasure_parity = 1;
	const gfs::Algorithms e = registry_of(coded)->algorithms({});
	CHECK(e.choice().spec_for(gfs::StorageClass::archive).kind == gfs::RedundancyKind::erasure);
	CHECK(e.choice().spec_for(gfs::StorageClass::swarm).kind == gfs::RedundancyKind::replication);
	REQUIRE(e.choice().scheme_for(e.choice().spec_for(gfs::StorageClass::critical)) != nullptr);
	CHECK(e.choice().scheme_for(e.choice().spec_for(gfs::StorageClass::critical))->unit_count() == 3);
	CHECK(e.choice().scheme_for(
			  {.kind = gfs::RedundancyKind::erasure, .data_units = 10, .parity_units = 7}) == nullptr);
	for (const gfs::RedundancySpec bad :
	     {gfs::RedundancySpec{.kind = gfs::RedundancyKind::erasure, .data_units = 0, .parity_units = 2},
	      gfs::RedundancySpec{.kind = gfs::RedundancyKind::erasure, .data_units = 2, .parity_units = 0}}){
		CHECK(e.choice().scheme_for(bad) == nullptr);
	}
	// xchacha seals with the layer secret, which a seed guild derives from its seed
	config.cipher = "xchacha";
	CHECK(registry_of(config)->algorithms(gfs::seed_secret(config)).cipher->overhead() == gfs::AEAD_TAG_SIZE);
	CHECK(registry_of(config)
	          ->algorithms({})
	          .cipher->key_for(gfs::CLIENT_LAYER, {}, 0)
	          .error()
	          .message.find("no secret") != std::string::npos);
	const gfs::Secret secret = gfs::seed_secret(config);
	CHECK(gfs::seed_secret(config) == secret);
	config.seed += 1;
	CHECK(gfs::seed_secret(config) != secret);
}

TEST_CASE("registry: the engine's modules are the ones guildfs.ini names"){
	gfs::test::Network net(1);
	gfs::GuildConfig config;
	const gfs::Algorithms defaults = registry_of(config)->algorithms({});
	CHECK(dynamic_cast<const gfs::GearChunker *>(defaults.chunker.get()) != nullptr);
	CHECK(dynamic_cast<const gfs::ChainWriter *>(defaults.writer.get()) != nullptr);
	const gfs::Services services = defaults.services(nullptr, gfs::StorageClass::swarm);
	CHECK(services.chunker == defaults.chunker.get());
	CHECK(services.writer == defaults.writer.get());
	CHECK(dynamic_cast<const gfs::DynamicScheduler *>(services.fetch) != nullptr);
	const auto swim = registry_of(config)->liveness(net.client, gfs::test::peer(0), {});
	CHECK(dynamic_cast<const gfs::Swim *>(swim.get()) != nullptr);
	CHECK(registry_of(config)->repair() != nullptr);  // selective
	config.repair = "full";
	CHECK(registry_of(config)->repair() != nullptr);
	config.chunking = "fixed";
	config.liveness = "heartbeat";
	config.write = "direct";
	config.fetch = "static";
	const gfs::Algorithms baselines = registry_of(config)->algorithms({});
	CHECK(dynamic_cast<const gfs::StaticScheduler *>(baselines.fetch.get()) != nullptr);
	CHECK(dynamic_cast<const gfs::DirectWriter *>(baselines.writer.get()) != nullptr);
	CHECK(dynamic_cast<const gfs::FixedChunker *>(baselines.chunker.get()) != nullptr);
	const auto heartbeat = registry_of(config)->liveness(net.client, gfs::test::peer(0), {});
	CHECK(dynamic_cast<const gfs::Heartbeat *>(heartbeat.get()) != nullptr);
	CHECK_FALSE(heartbeat->dead(gfs::test::peer(1)));
}

TEST_CASE("registry: a quorum writer's id and counter outlive it; their failures are passed on"){
	gfs::test::Network net(1);
	const gfs::Gcrush placement;
	gfs::test::FlakyControl state;
	const gfs::KeyPair key = gfs::test::keys(1);
	const auto registry = registry_of({});
	gfs::KeeperRecords on{.transport = &net.client,
	                      .placement = &placement,
	                      .keepers = {},
	                      .state = &state,
	                      .signer = {.key = &key, .proof = {}}};
	// each put draws the next counter before it asks the keepers, of which there are none here
	const gfs::Bytes path = gfs::test::text("a");
	const auto first = registry->records(on);
	REQUIRE(first.ok());
	(void)first.value()->put(path, path, {});
	CHECK(counter_in(state) == 1);
	const gfs::Bytes writer = gfs::test::text("quorum/writer");
	const std::vector<gfs::Bytes> id = state.store.get(writer).value().siblings;
	REQUIRE(id.size() == 1);
	const auto again = registry->records(on);
	REQUIRE(again.ok());
	CHECK(state.store.get(writer).value().siblings == id);
	(void)again.value()->put(path, path, {});
	CHECK(counter_in(state) == 2);
	state.fail_put = true;
	CHECK(again.value()->put(path, path, {}).error().message.find("flaky control: put") != std::string::npos);
	state.fail_get = true;
	CHECK(again.value()->put(path, path, {}).error().message.find("flaky control: get") != std::string::npos);
	CHECK(registry->records(on).error().message == "flaky control: get");
	gfs::test::FlakyControl unsaved;
	unsaved.fail_put = true;
	on.state = &unsaved;
	CHECK(registry->records(on).error().message == "flaky control: put");
	gfs::test::FlakyControl damaged;
	REQUIRE(damaged.put(writer, gfs::test::text("short"), {}).ok());
	on.state = &damaged;
	CHECK(registry->records(on).error().message.find("damaged") != std::string::npos);
}

TEST_CASE("registry: a record's keepers do not depend on a keeper's capacity or host"){
	gfs::test::Network net(1);
	const gfs::Gcrush placement;
	const auto registry = registry_of({});
	const gfs::Topology keepers = gfs::test::topology(8, gfs::GiB);
	// another member's guild.toml gives one keeper more room and another a host of its own
	gfs::Topology told = keepers;
	told.peers[0].capacity_weight *= gfs::MiB;
	told.peers[1].domains.back() = told.peers[2].domains.back();
	const auto layout = [&](const gfs::Topology &t){
		return registry->records({.transport = &net.client, .placement = &placement, .keepers = t})
		    .value()
		    ->layout();
	};
	const gfs::Topology mine = layout(keepers);
	const gfs::Topology theirs = layout(told);
	for (uint8_t k = 0; k < 64; ++k){
		const gfs::Hash seed = gfs::hash_bytes(gfs::test::text("key " + std::to_string(k)));
		const gfs::PlacementRequest key{.seed = gfs::UnitId{.bytes = seed.bytes},
		                                .units = gfs::METADATA_REPLICAS,
		                                .unit_bytes = 0,
		                                .storage_class = gfs::StorageClass::archive};
		CHECK(placement.place(mine, key).value() == placement.place(theirs, key).value());
	}
}

TEST_CASE("guild file: discovery is the static book alone, or rendezvous over it"){
	gfs::GuildFile file = gfs::parse_guild_file(GUILD).value();
	const gfs::PeerId nas = gfs::peer_id(file, file.peers[0]);
	const auto rendezvous = gfs::make_registry(file);
	const auto identity = rendezvous->identity(gfs::members_of(file));
	gfs::LocalStore records;
	CHECK(rendezvous->addresses(nas).size() == 1);
	CHECK(rendezvous->members(records, *identity).value().empty());
	file.config.discovery = "static_address_book";
	const auto fixed = gfs::make_registry(file);
	CHECK(fixed->addresses(nas).size() == 1);
	CHECK(fixed->members(records, *identity).error().message.find("static_address_book") !=
	      std::string::npos);
}
