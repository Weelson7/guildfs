// Roadmap P0 gate: the smallest possible guild, built by tests/support/smallest_guild, starts,
// stores one unit and reads it back; tools/gates/p0.py runs the cases named "smallest guild*"
#include <doctest/doctest.h>

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "support/fixtures.hpp"
#include "support/smallest_guild.hpp"

namespace{

const gfs::LayerId LAYER{0};

}  // namespace

TEST_CASE("smallest guild: starts, stores one unit and reads it back"){
	auto guild = gfs::test::compose(gfs::test::small_config());
	REQUIRE(guild.ok());
	REQUIRE(guild.value()->topology().peers.size() == 1);
	const gfs::Bytes data = gfs::test::text("the smallest possible guild");
	const auto stored = guild.value()->write(
		gfs::SegmentWrite{.layer = LAYER, .storage_class = gfs::StorageClass::swarm, .data = data});
	REQUIRE(stored.ok());
	REQUIRE(stored.value().holders.size() == 1);
	const auto back = guild.value()->read(gfs::SegmentRead{.layer = LAYER, .record = &stored.value()},
	                                      gfs::StorageClass::swarm);
	REQUIRE(back.ok());
	CHECK(back.value() == data);
}

TEST_CASE("smallest guild: several peers and replicas through the same composition root"){
	gfs::GuildConfig config = gfs::test::small_config();
	config.peers = 4;
	auto guild = gfs::test::compose(config);
	REQUIRE(guild.ok());
	const gfs::Bytes data = gfs::test::pattern(200'000);
	const auto stored = guild.value()->write(
		gfs::SegmentWrite{.layer = LAYER, .storage_class = gfs::StorageClass::archive, .data = data});
	REQUIRE(stored.ok());
	CHECK(stored.value().holders.size() == gfs::R_DEFAULT_ARCHIVE);
	const auto back = guild.value()->read(gfs::SegmentRead{.layer = LAYER, .record = &stored.value()},
	                                      gfs::StorageClass::archive);
	REQUIRE(back.ok());
	CHECK(back.value() == data);
	// read as another class, the units do not match the scheme, and the read fails cleanly
	CHECK_FALSE(
		guild.value()
			->read(gfs::SegmentRead{.layer = LAYER, .record = &stored.value()}, gfs::StorageClass::critical)
			.ok());
	REQUIRE(back.ok());
	CHECK(back.value() == data);
}

TEST_CASE("composition root rejects unknown implementations and impossible configs by name"){
	gfs::GuildConfig config = gfs::test::small_config();
	config.placement = "crush";
	auto unknown = gfs::test::compose(config);
	REQUIRE_FALSE(unknown.ok());
	CHECK(unknown.error().message == "unknown placement implementation 'crush'");
	for (const gfs::ModuleChoice &module : gfs::MODULES){
		const std::string kind(module.name);
		CAPTURE(kind);
		config = gfs::test::small_config();
		config.*module.field = "nope";
		const auto r = gfs::test::compose(config);
		REQUIRE_FALSE(r.ok());
		CHECK(r.error().message == "unknown " + kind + " implementation 'nope'");
	}
	config = gfs::test::small_config();
	config.replicas[1] = 0;
	CHECK(gfs::test::compose(config).error().message.find(
			  "archive replication needs 1 to " + std::to_string(gfs::MAX_REPLICAS)) != std::string::npos);
	config = gfs::test::small_config();
	config.replicas[2] = 256;
	CHECK_FALSE(gfs::test::compose(config).ok());
	config = gfs::test::small_config();
	config.peers = 0;
	CHECK_FALSE(gfs::test::compose(config).ok());
}

TEST_CASE("smallest guild: peers have distinct keys that the seed reproduces"){
	gfs::GuildConfig config = gfs::test::small_config();
	config.peers = 3;
	auto a = gfs::test::compose(config);
	auto b = gfs::test::compose(config);
	config.seed = 1;
	auto c = gfs::test::compose(config);
	REQUIRE((a.ok() && b.ok() && c.ok()));
	const auto &peers = a.value()->topology().peers;
	CHECK(peers[0].id != peers[1].id);
	CHECK(peers[1].id != peers[2].id);
	for (size_t i = 0; i < peers.size(); ++i){
		CHECK(peers[i].id == b.value()->topology().peers[i].id);
		CHECK(peers[i].id != c.value()->topology().peers[i].id);
	}
}

TEST_CASE("smallest guild: the client is refused once its certificate expires"){
	uint64_t now = 1'800'000'000'000'000;
	gfs::GuildConfig config = gfs::test::small_config();
	config.clock = [&now] { return now; };
	auto guild = gfs::test::compose(config);
	REQUIRE(guild.ok());
	const gfs::Bytes data = gfs::test::text("dated");
	const gfs::SegmentWrite write{.layer = LAYER, .storage_class = gfs::StorageClass::swarm, .data = data};
	REQUIRE(guild.value()->write(write).ok());
	const auto lifetime = std::chrono::duration_cast<std::chrono::microseconds>(gfs::CERTIFICATE_LIFETIME);
	now += static_cast<uint64_t>(lifetime.count()) + 1;
	const auto refused = guild.value()->write(write);
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("expired") != std::string::npos);
}

TEST_CASE("smallest guild: the flat_acl test baseline still composes"){
	gfs::GuildConfig config = gfs::test::small_config();
	config.identity = "flat_acl";
	auto guild = gfs::test::compose(config);
	REQUIRE(guild.ok());
	const gfs::Bytes data = gfs::test::text("baseline");
	const auto stored = guild.value()->write(
		gfs::SegmentWrite{.layer = LAYER, .storage_class = gfs::StorageClass::swarm, .data = data});
	REQUIRE(stored.ok());
	const auto back = guild.value()->read(gfs::SegmentRead{.layer = LAYER, .record = &stored.value()},
	                                      gfs::StorageClass::swarm);
	REQUIRE(back.ok());
	CHECK(back.value() == data);
}
