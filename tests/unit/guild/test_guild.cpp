// the guild's description: which configurations can run, the keys it derives, and who joins
#include <doctest/doctest.h>

#include <string>
#include <utility>

#include "guild/guild.hpp"

TEST_CASE("guild: invalid() says why a configuration cannot run on a machine"){
	const auto why = [](const gfs::GuildConfig &c, bool joins = false){
		return gfs::invalid(c, joins).value_or("");
	};
	gfs::GuildConfig c;
	CHECK(why(c, true).empty());  // a peer may join: rendezvous, delegation_chain
	c.identity = "flat_acl";
	CHECK(why(c).empty());
	CHECK(why(c, true).find("identity delegation_chain") != std::string::npos);
	c = {};
	c.discovery = "static_address_book";
	CHECK(why(c, true).find("discovery rendezvous") != std::string::npos);
	c.control = "local_store";
	CHECK(why(c).empty());
	c.discovery = "rendezvous";
	CHECK(why(c).find("needs control quorum_store") != std::string::npos);
	c = {};
	c.transport = "in_process";
	CHECK(why(c).find("a machine needs tcp_direct") != std::string::npos);
	c = {};
	c.cipher = "aes";
	CHECK(why(c) == "unknown cipher implementation 'aes'");
	c = {};
	c.replicas[0] = 0;
	CHECK(why(c).find("swarm replication needs 1 to") != std::string::npos);
	c.replicas[0] = gfs::MAX_REPLICAS + 1;
	CHECK(why(c).find("not " + std::to_string(gfs::MAX_REPLICAS + 1)) != std::string::npos);
	for (const auto &[k, m] : {std::pair{0U, 2U}, {2U, 0U}, {12U, 5U}}){
		c = {};
		c.erasure_data = k;
		c.erasure_parity = m;
		CHECK(why(c).find("erasure needs at least one data and one parity unit") != std::string::npos);
	}
}

TEST_CASE("guild: a peer joins from a keeper's address when unreachable and naming no relay"){
	gfs::GuildFile file{.config = {}, .peers = {}, .users = {}};
	file.peers.resize(2);
	file.peers[0].name = "nas";
	CHECK_FALSE(gfs::joins(file));
	file.peers[1].reachable = false;
	CHECK(gfs::joins(file));
	file.peers[1].relay = "nas";
	CHECK_FALSE(gfs::joins(file));
}

TEST_CASE("guild: keys depend on role, name and seed"){
	gfs::GuildConfig config;
	const gfs::PeerId nas = gfs::key_for(config, gfs::Role::peer, "nas").public_key;
	CHECK(nas == gfs::key_for(config, gfs::Role::peer, "nas").public_key);
	CHECK(nas != gfs::key_for(config, gfs::Role::peer, "nas2").public_key);
	CHECK(nas != gfs::key_for(config, gfs::Role::client, "nas").public_key);
	config.seed = 1;
	CHECK(nas != gfs::key_for(config, gfs::Role::peer, "nas").public_key);
}
