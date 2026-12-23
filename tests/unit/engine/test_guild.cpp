// the guild as the engine runs it: layouts with the members announced since, when a peer scrubs,
// and an endpoint that admits nobody
#include <doctest/doctest.h>

#include <chrono>
#include <string>
#include <vector>

#include "config.hpp"
#include "engine/api.hpp"
#include "support/fixtures.hpp"
#include "support/refusing.hpp"

TEST_CASE("engine guild: announced members join the layout; only new keepers start an epoch"){
	const gfs::GuildFile file = gfs::parse_guild_file(
									"[[peer]]\nname = \"k\"\nhost = \"h\"\nport = 1\ncapacity = 1\n"
									"keeper = true\n")
	                                .value();
	const gfs::Topology keepers = gfs::keepers_of(file, gfs::layout_of(file));
	const auto member = [](uint8_t n, bool keeper){
		return gfs::Announcement{.id = gfs::test::keys(n).public_key,
		                         .domains = {1, 2, 3},
		                         .capacity_bytes = 10,
		                         .keeper = keeper,
		                         .addresses = {},
		                         .timestamp_us = 0,
		                         .proof = {},
		                         .signature = {}};
	};
	const gfs::Layouts stored = gfs::with_members(file, std::vector{member(50, false)}, keepers);
	CHECK(stored.peers.peers.size() == 2);
	CHECK(stored.keepers.peers.size() == 1);
	CHECK(stored.keepers.epoch == keepers.epoch);
	const gfs::Layouts kept =
		gfs::with_members(file, std::vector{member(50, false), member(51, true)}, keepers);
	// a member that announces itself a keeper joins as a peer: only guild.toml names a keeper
	CHECK(kept.peers.peers.size() == 3);
	CHECK(kept.keepers.peers.size() == 1);
	CHECK(kept.keepers.epoch == keepers.epoch);
	// a member guild.toml already lists is not listed twice
	gfs::Announcement known = member(52, true);
	known.id = gfs::peer_id(file, file.peers[0]);
	CHECK(gfs::with_members(file, std::vector{known}, keepers).peers.peers.size() == 1);
	// member records that could not be read add nobody
	CHECK(gfs::with_members(file, gfs::Error{"unreachable"}, keepers).peers.peers.size() == 1);
}

TEST_CASE("engine guild: a scrub is due once an interval has passed since the last, restarts included"){
	using std::chrono::seconds;
	gfs::test::FlakyControl state;
	constexpr uint64_t S = 1'000'000;
	CHECK_FALSE(gfs::scrub_due(state, 10 * S, seconds(5)));  // the first call notes the time
	CHECK_FALSE(gfs::scrub_due(state, 14 * S, seconds(5)));
	CHECK(gfs::scrub_due(state, 15 * S, seconds(5)));
	CHECK_FALSE(gfs::scrub_due(state, 16 * S, seconds(5)));  // counted from 15 now
	CHECK(gfs::scrub_due(state, 20 * S, seconds(5)));
	// a time in the future counts as now, a damaged one is noted again
	CHECK_FALSE(gfs::scrub_due(state, 1 * S, seconds(5)));
	const gfs::Bytes key = gfs::test::text("scrubbed");
	REQUIRE(state.put(key, gfs::test::text("junk"), state.get(key).value().context).ok());
	CHECK_FALSE(gfs::scrub_due(state, 30 * S, seconds(5)));
	REQUIRE(state.put(key, gfs::test::text("nine byte"), state.get(key).value().context).ok());
	CHECK_FALSE(gfs::scrub_due(state, 30 * S, seconds(5)));
	CHECK(gfs::scrub_due(state, 35 * S, seconds(5)));
	state.fail_get = true;
	CHECK_FALSE(gfs::scrub_due(state, 99 * S, seconds(5)));
}

TEST_CASE("engine guild: an endpoint that serves no calls admits nobody"){
	const gfs::Credential anyone{.subject = gfs::key_for({}, gfs::Role::peer, "x").public_key, .proof = {}};
	CHECK(gfs::admit_nobody(anyone).error().message.find("serves no calls") != std::string::npos);
}
