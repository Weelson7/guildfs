// guild.toml and guildfs.ini: the text formats they are written in, and what the composition root
// reads from them
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "config.hpp"
#include "control/local_store/local_store.hpp"
#include "engine/api.hpp"
#include "registry/registry.hpp"
#include "setup.hpp"
#include "support/fixtures.hpp"
#include "support/os.hpp"
#include "support/refusing.hpp"
#include "support/scratch_dir.hpp"
#include "text.hpp"

namespace{

const char *const SAMPLE = R"(# a guild of three
[guild]   # what every member shares

[[peer]]
name = "nas"
host = "127.0.0.1"
port = 7101
region = 1
owner = 2
capacity = 1000
keeper = true

[[peer]]
name = "laptop"
host = "localhost"
port = 7102
capacity = 0

[[peer]]
name = "nas2"
host = "127.0.0.1"
port = 7103
capacity = 5
)";

bool fails_with(std::string_view text, const std::string &reason){
	const auto r = gfs::parse_guild_file(text);
	if (r.ok()){
		return false;
	}
	CAPTURE(r.error().message);
	return r.error().message.find(reason) != std::string::npos;
}

bool setup_fails_with(std::string_view text, const std::string &reason){
	const auto r = gfs::parse_setup(text);
	if (r.ok()){
		return false;
	}
	CAPTURE(r.error().message);
	return r.error().message.find(reason) != std::string::npos;
}

}  // namespace

TEST_CASE("toml: tables, arrays of tables, strings, integers and booleans, with their lines"){
	const auto doc = gfs::parse_toml(
		"top = true\n[t]\na = \"x\\ty\\n\"\nb = -12\nc = false\n"
		"[[arr]]\nk = 1\n[[arr]]\nk = 2 # two\n");
	REQUIRE(doc.ok());
	const gfs::TextTable &t = doc.value().tables.at("t");
	CHECK(doc.value().tables.at("").keys.at("top").kind == gfs::Kind::boolean);
	CHECK(t.keys.at("a").text == "x\ty\n");
	CHECK(t.keys.at("a").kind == gfs::Kind::string);
	CHECK(t.keys.at("b").text == "-12");
	CHECK(t.keys.at("b").kind == gfs::Kind::integer);
	CHECK(t.keys.at("b").line == 4);
	CHECK(t.line == 2);
	CHECK(t.keys.at("c").text == "false");
	REQUIRE(doc.value().arrays.at("arr").size() == 2);
	CHECK(doc.value().arrays.at("arr")[1].keys.at("k").text == "2");
	CHECK(doc.value().arrays.at("arr")[1].line == 8);
}

TEST_CASE("toml: every malformed line is an error naming its line"){
	const std::vector<std::pair<std::string, std::string>> cases{
		{R"(a = "open)", "unterminated string"}, {R"(a = "\q")", "unknown escape"},
		{"a = 1.5", "unsupported value"},        {"a = \"x\" y", "after the value"},
		{"a = 1\na = 2", "defined twice"},       {"[t]\n[t]", "defined twice"},
		{"[t", "unterminated table header"},     {"[bad name]", "bad table name"},
		{"= 3", "expected key = value"},         {"just words", "expected key = value"},
	};
	for (const auto &entry : cases){
		const std::string &text = entry.first;
		const std::string &reason = entry.second;
		CAPTURE(text);
		const auto r = gfs::parse_toml(text);
		REQUIRE_FALSE(r.ok());
		CHECK(r.error().message.find(reason) != std::string::npos);
		CHECK(r.error().message.find("guild.toml line ") != std::string::npos);
	}
	CHECK(gfs::parse_toml("[t]\nk = 1\n\n# done").ok());
	CHECK(gfs::parse_toml("a-b = 1\nc_d = 2").ok());
	CHECK(gfs::parse_toml("a = \"ends in a backslash\\").error().message.find("unterminated") !=
	      std::string::npos);
	CHECK(gfs::parse_toml("a =").error().message.find("unsupported value ''") != std::string::npos);
	CHECK(gfs::parse_toml("a = 12x").error().message.find("unsupported value '12x'") != std::string::npos);
	CHECK(gfs::parse_toml("\xEF\xBB\xBF[t] # comment\nk = 1\n[[a]]   # entry\n").ok());
	CHECK(gfs::parse_toml("[t]\n[[t]]").error().message.find("both a table and an array") !=
	      std::string::npos);
	CHECK(gfs::parse_toml("[[t]]\n[t]").error().message.find("both a table and an array") !=
	      std::string::npos);
	CHECK(gfs::parse_toml("; not a comment").error().message.find("line 1") != std::string::npos);
}

TEST_CASE("ini: sections and bare values, '#' and ';' comments, errors naming the line"){
	const auto doc = gfs::parse_ini(
		"\xEF\xBB\xBF# top\n[a]\nk = some value # kept\nempty =\n; note\n[b] # c\nx=1\n", "f.ini");
	REQUIRE(doc.ok());
	CHECK(doc.value().tables.at("a").keys.at("k").text == "some value # kept");
	CHECK(doc.value().tables.at("a").keys.at("k").kind == gfs::Kind::bare);
	CHECK(doc.value().tables.at("a").keys.at("empty").text.empty());
	CHECK(doc.value().tables.at("b").keys.at("x").text == "1");
	CHECK(doc.value().tables.at("b").keys.at("x").line == 7);
	CHECK_FALSE(doc.value().tables.contains(""));
	const std::vector<std::pair<std::string, std::string>> cases{
		{"\nk = 1", "f.ini line 2: expected a [section] before any key"},
		{"[a]\n[[b]]", "f.ini line 2: bad table name '[b]'"},
		{"[a]\nk = 1\nk = 2", "f.ini line 3: key 'k' defined twice"},
		{"[a]\n[a]", "f.ini line 2: table [a] defined twice"},
		{"[a]\nwords", "f.ini line 2: expected key = value"},
	};
	for (const auto &entry : cases){
		CAPTURE(entry.first);
		const auto r = gfs::parse_ini(entry.first, "f.ini");
		REQUIRE_FALSE(r.ok());
		CHECK(r.error().message == entry.second);
	}
}

TEST_CASE("guild file: peers, with defaults for the rest, under the setup's config"){
	gfs::GuildConfig config;
	config.seed = 7;
	config.placement = "round_robin";
	const auto file = gfs::parse_guild_file(SAMPLE, config);
	REQUIRE(file.ok());
	const gfs::GuildConfig &c = file.value().config;
	CHECK(c.seed == 7);
	CHECK(c.placement == "round_robin");
	CHECK(c.identity == "delegation_chain");
	REQUIRE(file.value().peers.size() == 3);
	CHECK(file.value().peers[0].keeper);
	CHECK_FALSE(file.value().peers[1].keeper);
	CHECK(file.value().peers[1].capacity_bytes == 0);
	const gfs::Topology t = gfs::layout_of(file.value());
	REQUIRE(t.peers.size() == 3);
	CHECK(t.peers[0].domains[0] == 1);
	CHECK(t.peers[0].domains[1] == 2);
	// peers on one host share its domain, another host has another
	CHECK(t.peers[0].domains[2] == t.peers[2].domains[2]);
	CHECK(t.peers[0].domains[2] != t.peers[1].domains[2]);
	CHECK(t.peers[0].id != t.peers[1].id);
	CHECK(t.peers[0].free_bytes == 1000);
}

TEST_CASE("guild file: settings, modules and a peer's data are refused, being guildfs.ini's"){
	CHECK(fails_with("[guild]\nseed = 1", "[guild] holds the root key alone: 'seed'"));
	CHECK(fails_with("[guild]\narchive_replicas = 2", "is a setting of guildfs.ini"));
	CHECK(fails_with("[implementations]\nplacement = \"gcrush\"",
	                 "[implementations] is in guildfs.ini now, as [modules]"));
	CHECK(fails_with("[[peer]]\nname = \"a\"\nhost = \"h\"\nport = 1\ncapacity = 1\ndata = \"/d\"",
	                 "[[peer]] 1: data is in the peer's guildfs.ini now, as [machine] data"));
}

TEST_CASE("guild file: a peer's key follows its name, not its place in the file"){
	const auto file = gfs::parse_guild_file(SAMPLE).value();
	gfs::GuildFile reordered = file;
	std::swap(reordered.peers[0], reordered.peers[2]);
	CHECK(gfs::layout_of(reordered).peers[2].id == gfs::layout_of(file).peers[0].id);
	CHECK(gfs::peer_id(file, file.peers[0]) == gfs::layout_of(file).peers[0].id);
	const auto members = gfs::members_of(file);
	REQUIRE(members.size() == 4);
	CHECK(members[0].capabilities == gfs::CLIENT_CAPABILITIES);
	CHECK(members[1].capabilities == gfs::peer_capabilities(true));
	CHECK(members[2].capabilities == gfs::peer_capabilities(false));
}

TEST_CASE("guild file: users, each named once, are members with their own keys"){
	const std::string two =
		std::string(SAMPLE) + "[[user]]\nname = \"alice\"\napprover = true\n" + "[[user]]\nname = \"bob\"\n";
	const auto file = gfs::parse_guild_file(two);
	REQUIRE(file.ok());
	REQUIRE(file.value().users.size() == 2);
	CHECK(file.value().users[0].approver);
	CHECK_FALSE(file.value().users[1].approver);
	const auto members = gfs::members_of(file.value());
	REQUIRE(members.size() == 6);
	CHECK(members[4].id == gfs::user_member(file.value(), file.value().users[0]).id);
	CHECK(members[4].id != members[5].id);
	CHECK(fails_with("[[user]]\napprover = true", "[[user]] 1: needs a name of its own"));
	CHECK(fails_with("[[user]]\nname = \"a\"\n[[user]]\nname = \"a\"", "[[user]] 2"));
	CHECK(fails_with("[[user]]\nname = \"a\"\nrole = 1", "unknown key 'role'"));
	CHECK(fails_with(std::string(SAMPLE) + "[[user]]\nname = \"nas\"\n", "[[user]] 1"));
}

TEST_CASE("guild file: typos, wrong types and impossible values are errors naming the line"){
	CHECK(fails_with("[[peers]]\nname = \"a\"", "unknown table [[peers]]"));
	CHECK(fails_with("[[peer]]\nname = \"a\"\nhost = \"h\"\nport = 1\nkeeper = 1",
	                 "guild.toml line 5: [[peer]] 1 keeper has the wrong type"));
	CHECK(fails_with("[[peer]]\nname = 1", "name has the wrong type"));
	CHECK(fails_with("[guild]\nroot = 1", "root has the wrong type"));
	CHECK(fails_with("[[peer]]\nname = \"a\"\nhost = \"h\"\nport = 1",
	                 "needs a name, a host, a port and a capacity"));
	CHECK(fails_with("[[peer]]\nname = \"a\"\nhost = \"h\"\ncapacity = 1", "needs a name"));
	CHECK(fails_with("[[peer]]\nname = \"a\"\nhost = \"h\"\nport = 70000",
	                 "port = 70000 is not a whole number from 1 to 65535"));
	CHECK(fails_with("[[peer]]\nname = \"a\"\nhost = \"h\"\nport = 0\ncapacity = 1",
	                 "port = 0 is not a whole number from 1 to 65535"));
	CHECK(fails_with("[[peer]]\nname = \"a\"\nhost = \"h\"\nport = 1\ncapacity = -1",
	                 "capacity = -1 is not a whole number"));
	const std::string one = "[[peer]]\nname = \"a\"\nhost = \"h\"\nport = 1\ncapacity = 1\n";
	CHECK(fails_with(one + "[[peer]]\nname = \"a\"\nhost = \"h\"\nport = 2\ncapacity = 1",
	                 "reuses the name or the address"));
	CHECK(fails_with(one + "[[peer]]\nname = \"b\"\nhost = \"h\"\nport = 1\ncapacity = 1", "address h:1"));
	CHECK(fails_with("[peers]\nx = 1", "unknown table [peers]"));
	CHECK(fails_with("x = 1", "unknown table []"));
	CHECK(fails_with("[guild", "unterminated"));
	CHECK(gfs::parse_guild_file("").ok());
	// two errors in one table: the first is reported, and an unknown key does not hide it
	CHECK(fails_with("[[peer]]\nport = -1\ncapacity = -1\nbogus = 1", "port = -1"));
	CHECK(fails_with("[[peer]]\nname = \"a\"\nhost = \"h\"\nport = 1\ncapacity = 1\nbogus = 1",
	                 "guild.toml line 6: [[peer]] 1 unknown key 'bogus'"));
	CHECK(fails_with("[[peer]]\nhost = \"h\"\nport = 1\ncapacity = 1", "needs a name"));
	CHECK(fails_with("[[peer]]\nname = \"a\"\nport = 1\ncapacity = 1", "needs a name"));
}

TEST_CASE("guild file: a peer behind a relay is reached through it, then on its own address"){
	const std::string head =
		"[[peer]]\nname = \"r\"\nhost = \"10.0.0.1\"\nport = 1\ncapacity = 1\nrelays = true\n"
		"[[peer]]\nname = \"n\"\nhost = \"192.168.1.2\"\nport = 2\ncapacity = 1\n";
	const auto file = gfs::parse_guild_file(head + "relay = \"r\"\n");
	REQUIRE(file.ok());
	const auto book = gfs::address_book(file.value());
	const std::vector<gfs::PeerAddress> &n = book.at(gfs::peer_id(file.value(), file.value().peers[1]));
	REQUIRE(n.size() == 2);
	CHECK(n[0].kind == gfs::PathKind::relayed);
	CHECK(n[0].host == "10.0.0.1");
	CHECK(n[0].relay == gfs::peer_id(file.value(), file.value().peers[0]));
	CHECK(n[1].kind == gfs::PathKind::direct);
	CHECK(n[1].host == "192.168.1.2");
	// no such peer, itself, or a peer that does not relay: refused
	for (const char *relay : {"nobody", "n"}){
		CHECK(fails_with(head + "relay = \"" + relay + "\"\n", "names relay"));
	}
	CHECK(
		fails_with("[[peer]]\nname = \"r\"\nhost = \"h\"\nport = 1\ncapacity = 1\n"
	               "[[peer]]\nname = \"n\"\nhost = \"h\"\nport = 2\ncapacity = 1\n"
	               "relay = \"r\"\n",
	               "names relay"));
	// a relay behind a relay, or one naming itself
	CHECK(fails_with(head + "relay = \"r2\"\n[[peer]]\nname = \"r2\"\nhost = \"h\"\nport = 3\n"
	                        "capacity = 1\nrelays = true\nrelay = \"r\"\n",
	                 "names relay"));
	CHECK(
		fails_with("[[peer]]\nname = \"r\"\nhost = \"h\"\nport = 1\ncapacity = 1\n"
	               "relays = true\nrelay = \"r\"\n",
	               "names relay"));
	// a file not read through the checks, naming no such relay: the peer's own address is all
	gfs::GuildFile unchecked = file.value();
	unchecked.peers[1].relay = "nobody";
	CHECK(gfs::address_book(unchecked).at(gfs::peer_id(unchecked, unchecked.peers[1]))[0].kind ==
	      gfs::PathKind::direct);
	// keys are 64 hex digits
	CHECK_FALSE(gfs::parse_key("abcd").ok());
	CHECK(gfs::parse_key(std::string(64, 'a')).ok());
}

TEST_CASE("guild file: loaded from disk, or an error naming the path"){
	const gfs::test::ScratchDir dir;
	std::ofstream(dir.path() / "guild.toml") << SAMPLE;
	gfs::GuildConfig config;
	config.seed = 5;
	const auto file = gfs::load_guild_file(dir.path() / "guild.toml", config);
	REQUIRE(file.ok());
	CHECK(file.value().peers.size() == 3);
	CHECK(file.value().config.seed == 5);
	const auto missing = gfs::load_guild_file(dir.path() / "none.toml");
	REQUIRE_FALSE(missing.ok());
	CHECK(missing.error().message.find("none.toml") != std::string::npos);
}

TEST_CASE("guild file: a root key makes every member name its own key, and only then"){
	const std::string root = gfs::hex_of(gfs::test::keys(1).public_key);
	const std::string peer = gfs::hex_of(gfs::test::keys(2).public_key);
	const std::string user = gfs::hex_of(gfs::test::keys(3).public_key);
	const std::string one_peer = "[[peer]]\nname = \"p\"\nhost = \"h\"\nport = 1\ncapacity = 1\n";
	const auto file =
		gfs::parse_guild_file("[guild]\nroot = \"" + root + "\"\n" + one_peer + "key = \"" + peer +
	                          "\"\n[[user]]\nname = \"u\"\n" + "key = \"" + user + "\"\n");
	REQUIRE(file.ok());
	CHECK(file.value().config.root == gfs::test::keys(1).public_key);
	CHECK(gfs::peer_id(file.value(), file.value().peers[0]) == gfs::test::keys(2).public_key);
	CHECK(gfs::user_member(file.value(), file.value().users[0]).id == gfs::test::keys(3).public_key);
	CHECK(gfs::members_of(file.value()).size() == 2);  // no seed-derived client
	CHECK(fails_with("[guild]\nroot = \"" + root + "\"\n" + one_peer, "needs a key of its own"));
	CHECK(fails_with("[guild]\nroot = \"" + root + "\"\n" + one_peer + "key = \"" + peer + "\"\n" +
	                     "[[peer]]\nname = \"q\"\nhost = \"h\"\nport = 2\ncapacity = 1\n" + "key = \"" +
	                     peer + "\"\n",
	                 "needs a key of its own"));  // two members, one key
	CHECK(fails_with(one_peer + "key = \"" + peer + "\"\n", "names a root"));
	CHECK(fails_with("[guild]\nroot = \"" + root.substr(1) + "\"\n", "lowercase hex digits"));
	CHECK(fails_with("[guild]\nroot = \"" + std::string(64, 'G') + "\"\n", "lowercase hex digits"));
	CHECK(gfs::hex_of(gfs::test::keys(1).public_key) == root);
}

namespace{

const char *const SETUP = R"(# one machine
[machine]
guild = /etc/guildfs/guild.toml
peer = nas
peer_identity = nas.id
data = /srv/guildfs
listen_host = 0.0.0.0
listen_port = 7100
user = alice
identity = alice.id
state = state

[modules]
placement = round_robin
routing = greedy_nearest
redundancy = erasure
codec = lz4
cipher = xchacha
; a comment
identity = flat_acl
control = local_store
storage = in_memory
transport = tcp_direct
discovery = static_address_book
chunking = fixed
liveness = heartbeat
write = direct

[identity]
seed = 7

[redundancy]
swarm_replicas = 2
archive_replicas = 4
critical_replicas = 5
erasure_data = 6
erasure_parity = 3

[deletion]
critical_approvals = 1

[repair]
scan_seconds = 10
archive_delay_seconds = 20
critical_delay_seconds = 30
scrub_seconds = 0

[tuning]
relay_upgrade_seconds = 5
keeper_down_seconds = 6
heartbeat_seconds = 2
audit_odds = 4
full_scan_every = 7
eta_scale = 20
chain_cache_entries = 64
piece_threads = 2
sessions_per_peer = 1
hedge_factor = 5
hedge_floor_ms = 20
parallel_calls = 3
write_spares = 0
)";

}  // namespace

TEST_CASE("setup: every section and key of guildfs.ini"){
	const auto setup = gfs::parse_setup(SETUP);
	REQUIRE(setup.ok());
	const gfs::GuildConfig &c = setup.value().config;
	CHECK(c.placement == "round_robin");
	CHECK(c.routing == "greedy_nearest");
	CHECK(c.redundancy == "erasure");
	CHECK(c.codec == "lz4");
	CHECK(c.cipher == "xchacha");
	CHECK(c.identity == "flat_acl");
	CHECK(c.control == "local_store");
	CHECK(c.storage == "in_memory");
	CHECK(c.transport == "tcp_direct");
	CHECK(c.discovery == "static_address_book");
	CHECK(c.chunking == "fixed");
	CHECK(c.liveness == "heartbeat");
	CHECK(c.write == "direct");
	CHECK(c.seed == 7);
	CHECK(c.replicas == std::array<uint32_t, gfs::STORAGE_CLASSES>{2, 4, 5});
	CHECK(c.erasure_data == 6);
	CHECK(c.erasure_parity == 3);
	CHECK(c.critical_approvals == 1);
	CHECK(c.repair_scan == std::chrono::seconds(10));
	CHECK(c.repair_delay_archive == std::chrono::seconds(20));
	CHECK(c.repair_delay_critical == std::chrono::seconds(30));
	CHECK(c.scrub_interval == std::chrono::seconds(0));
	const gfs::Tuning &t = c.tuning;
	CHECK(t.relay_upgrade == std::chrono::seconds(5));
	CHECK(t.keeper_down == std::chrono::seconds(6));
	CHECK(t.heartbeat == std::chrono::seconds(2));
	CHECK(t.audit_odds == 4);
	CHECK(t.full_scan_every == 7);
	CHECK(t.eta_scale == 20);
	CHECK(t.chain_cache_entries == 64);
	CHECK(t.piece_threads == 2);
	CHECK(t.sessions_per_peer == 1);
	CHECK(t.hedge_factor == 5);
	CHECK(t.hedge_floor == std::chrono::milliseconds(20));
	CHECK(t.parallel_calls == 3);
	CHECK(t.write_spares == 0);
	const gfs::Machine &m = setup.value().machine;
	CHECK(m.guild == "/etc/guildfs/guild.toml");
	CHECK(m.peer == "nas");
	CHECK(m.peer_identity == "nas.id");
	CHECK(m.data == "/srv/guildfs");
	CHECK(m.listen_host == "0.0.0.0");
	CHECK(m.listen_port == 7100);
	CHECK(m.user == "alice");
	CHECK(m.identity == "alice.id");
	CHECK(m.state == "state");
}

TEST_CASE("setup: every key has a default, and the defaults run on a machine"){
	const auto setup = gfs::parse_setup("# nothing\n[modules]\n");
	REQUIRE(setup.ok());
	const gfs::GuildConfig defaults;
	for (const gfs::ModuleChoice &module : gfs::MODULES){
		CHECK(setup.value().config.*module.field == defaults.*module.field);
		CHECK(defaults.*module.field == module.implementations[0]);
	}
	CHECK(setup.value().config.replicas == defaults.replicas);
	CHECK(setup.value().config.repair_scan == defaults.repair_scan);
	CHECK(setup.value().machine.guild == "guild.toml");
	CHECK(setup.value().machine.state == ".guildfs");
	CHECK(setup.value().machine.peer.empty());
	CHECK(setup.value().machine.listen_port == 0);
	CHECK_FALSE(gfs::invalid(defaults).has_value());
}

TEST_CASE("setup: unknown sections and keys, bad numbers and names are errors naming the line"){
	const std::vector<std::pair<std::string, std::string>> cases{
		{"[modules]\nplacement = crush",
	     "guildfs.ini line 2: [modules] placement = crush is no implementation of it"},
		{"[modules]\ncodec =", "line 2: [modules] codec =  is no implementation of it"},
		{"\n[nodes]\nx = 1", "guildfs.ini line 2: unknown section [nodes]"},
		{"[repair]\nscan = 3", "guildfs.ini line 2: [repair] unknown key 'scan'"},
		{"[repair]\nscan_seconds = soon",
	     "line 2: [repair] scan_seconds = soon is not a whole number from 1 to 4294967295"},
		{"[repair]\nscan_seconds = 12s", "scan_seconds = 12s is not a whole number"},
		{"[redundancy]\narchive_replicas = 0", "archive_replicas = 0 is not a whole number from 1"},
		{"[redundancy]\ncritical_replicas = 99999", "is not a whole number from 1"},
		{"[identity]\nseed = -1", "seed = -1 is not a whole number"},
		{"[machine]\nlisten_port = 70000", "from 0 to 65535"},
		{"[machine]\nport = 1", "[machine] unknown key 'port'"},
		{"\n\nkey = 1", "guildfs.ini line 3: expected a [section] before any key"},
		{"[modules]\ncontrol = local_store", "guildfs.ini: discovery rendezvous keeps member"},
		{"[modules]\ntransport = in_process", "a machine needs tcp_direct"},
		{"[redundancy]\nerasure_data = 10\nerasure_parity = 9", "at most 16 in all"},
	};
	for (const auto &entry : cases){
		CAPTURE(entry.first);
		CHECK(setup_fails_with(entry.first, entry.second));
	}
	// the first error of a section is the one reported, and an unknown key does not hide it
	CHECK(setup_fails_with("[repair]\nbogus = 1\nscan_seconds = x\nscrub_seconds = y", "scan_seconds = x"));
	CHECK(gfs::parse_setup("[modules]\ncontrol = local_store\ndiscovery = static_address_book").ok());
}

TEST_CASE("setup: loaded from disk, relative paths from its directory; a missing file is defaults"){
	const gfs::test::ScratchDir dir;
	const std::filesystem::path ini = dir.path() / "guildfs.ini";
	const auto missing = gfs::load_setup(ini);
	REQUIRE(missing.ok());
	CHECK(missing.value().machine.guild == (dir.path() / "guild.toml").string());
	CHECK(missing.value().machine.state == (dir.path() / ".guildfs").string());
	CHECK(missing.value().machine.data.empty());
	// an absolute path stays as written: on Windows, with a drive letter and backslashes
	const std::string elsewhere = (dir.path() / "elsewhere" / "guild.toml").string();
	std::ofstream(ini) << "[machine]\nguild = " << elsewhere << "\ndata = d\n";
	const auto read = gfs::load_setup(ini);
	REQUIRE(read.ok());
	CHECK(read.value().machine.guild == elsewhere);
	CHECK(read.value().machine.data == (dir.path() / "d").string());
	std::ofstream(dir.path() / "bad.ini") << "[nodes]\n";
	CHECK(gfs::load_setup(dir.path() / "bad.ini").error().message.find("bad.ini line 1") !=
	      std::string::npos);
	if (gfs::test::permission_bits_apply()){
		std::filesystem::permissions(ini, std::filesystem::perms::none);
		CHECK(gfs::load_setup(ini).error().message.find("cannot read") != std::string::npos);
	}
}

TEST_CASE("setup: the reference guildfs.ini lists every key, each at its default"){
	const std::filesystem::path path = std::filesystem::path(GFS_SOURCE_DIR) / "guildfs.ini";
	const auto reference = gfs::load_setup(path);
	REQUIRE(reference.ok());
	const gfs::Setup defaults = gfs::parse_setup("").value();
	const gfs::GuildConfig &c = reference.value().config;
	for (const gfs::ModuleChoice &module : gfs::MODULES){
		CHECK(c.*module.field == defaults.config.*module.field);
	}
	CHECK(c.seed == defaults.config.seed);
	CHECK(c.replicas == defaults.config.replicas);
	CHECK(c.erasure_data == defaults.config.erasure_data);
	CHECK(c.erasure_parity == defaults.config.erasure_parity);
	CHECK(c.critical_approvals == defaults.config.critical_approvals);
	CHECK(c.repair_scan == defaults.config.repair_scan);
	CHECK(c.repair_delay_archive == defaults.config.repair_delay_archive);
	CHECK(c.repair_delay_critical == defaults.config.repair_delay_critical);
	CHECK(c.scrub_interval == defaults.config.scrub_interval);
	const gfs::Tuning &t = c.tuning;
	const gfs::Tuning &d = defaults.config.tuning;
	CHECK(t.relay_upgrade == d.relay_upgrade);
	CHECK(t.keeper_down == d.keeper_down);
	CHECK(t.heartbeat == d.heartbeat);
	CHECK(t.audit_odds == d.audit_odds);
	CHECK(t.full_scan_every == d.full_scan_every);
	CHECK(t.eta_scale == d.eta_scale);
	CHECK(t.chain_cache_entries == d.chain_cache_entries);
	CHECK(t.piece_threads == d.piece_threads);
	CHECK(t.sessions_per_peer == d.sessions_per_peer);
	CHECK(t.hedge_factor == d.hedge_factor);
	CHECK(t.hedge_floor == d.hedge_floor);
	CHECK(t.parallel_calls == d.parallel_calls);
	CHECK(t.write_spares == d.write_spares);
	const gfs::Machine &m = reference.value().machine;
	CHECK(m.guild == (path.parent_path() / "guild.toml").string());
	CHECK(m.state == (path.parent_path() / ".guildfs").string());
	CHECK((m.peer + m.peer_identity + m.data + m.listen_host + m.user + m.identity).empty());
	CHECK(m.listen_port == 0);
	std::ifstream in(path);
	const std::string text((std::istreambuf_iterator<char>(in)), {});
	size_t keys = 0;
	for (const auto &[name, table] : gfs::parse_ini(text, "guildfs.ini").value().tables){
		keys += table.keys.size();
	}
	CHECK(keys == 49);  // [machine] 10, [modules] 15, [identity] 1, [redundancy] 5, [deletion] 1,
	                    // [repair] 4, [tuning] 13
}

TEST_CASE("setup: a machine's clock runs ahead by what its setup says, for a drill"){
	const uint64_t before = gfs::wall_us();
	CHECK(gfs::parse_setup("").value().config.clock() < before + 60'000'000);
	const gfs::Setup drill = gfs::parse_setup("[machine]\nclock_ahead_seconds = 3600\n").value();
	const uint64_t ahead = drill.config.clock();
	CHECK(ahead >= before + 3'600'000'000);
	CHECK(ahead < before + 3'660'000'000);
	CHECK_FALSE(gfs::parse_setup("[machine]\nclock_ahead_seconds = -1\n").ok());
	// a hundred years ahead cannot be meant, nor a scan that never rests
	CHECK_FALSE(gfs::parse_setup("[machine]\nclock_ahead_seconds = 3153600000\n").ok());
	CHECK(gfs::parse_setup("[repair]\nscan_seconds = 0\n").error().message.find("from 1 to") !=
	      std::string::npos);
}

namespace{

using gfs::test::keys;

// a guild of two founders, keys(1) and keys(2), two keepers of two owners and one approver
std::string chartered(const std::string &charter = "archive_replicas = 2\ncritical_replicas = 2\n"){
	const auto key = [](uint8_t n) { return "\"" + gfs::hex_of(keys(n).public_key) + "\"\n"; };
	return "[guild]\nroot = " + key(1) + "[charter]\nquorum = 2\ncritical_approvals = 1\n" +
	       "cipher = \"xchacha\"\ncodec = \"lz4\"\nredundancy = \"replication\"\n" + charter +
	       "[[founder]]\nkey = " + key(1) + "[[founder]]\nkey = " + key(2) +
	       "[[peer]]\nname = \"nas\"\nhost = \"10.0.0.1\"\nport = 7101\ncapacity = 9\nkeeper = "
	       "true\n" +
	       "owner = 1\nkey = " + key(3) +
	       "[[peer]]\nname = \"vps\"\nhost = \"10.0.0.2\"\nport = 7101\ncapacity = 9\nkeeper = "
	       "true\n" +
	       "owner = 2\nkey = " + key(4) + "[[user]]\nname = \"ann\"\napprover = true\nkey = " + key(5);
}

// `text` with the seal of keys(n) over its charter, as `guildfs seal` adds it
std::string sealed_by(const std::string &text, uint8_t n){
	const gfs::Charter c = gfs::parse_guild_file(text, {}, false).value().charter.value_or(gfs::Charter{});
	const gfs::Seal s = gfs::seal(c, keys(n));
	return text + "[[seal]]\nfounder = \"" + gfs::hex_of(s.founder) + "\"\nsignature = \"" +
	       gfs::to_hex(std::as_bytes(std::span(s.signature))) + "\"\n";
}

std::string refusal(const std::string &text){
	const auto file = gfs::parse_guild_file(text);
	return file.ok() ? "" : file.error().message;
}

}  // namespace

TEST_CASE("guild file: a guild with founders runs on its charter, sealed by a quorum of them"){
	const std::string text = chartered();
	CHECK(refusal(text) == "guild.toml charter 1 is sealed by 0 of the 2 founders it needs");
	CHECK(refusal(sealed_by(text, 1)).find("sealed by 1 of the 2") != std::string::npos);
	// a stranger's seal, and a founder's twice, add nothing
	CHECK(refusal(sealed_by(sealed_by(text, 1), 9)).find("sealed by 1 of the 2") != std::string::npos);
	CHECK(refusal(sealed_by(sealed_by(text, 1), 1)).find("sealed by 1 of the 2") != std::string::npos);
	// a machine whose guildfs.ini asks for another rule or format than the charter's is refused, by
	// the key; one that asks for the same, or for nothing, runs on the charter
	const std::string whole = sealed_by(sealed_by(text, 1), 2);
	gfs::GuildConfig machine;
	machine.routing = "greedy_nearest";
	gfs::GuildConfig other = machine;
	other.replicas = {4, 5, 5};
	CHECK(gfs::parse_guild_file(whole, other).error().message ==
	      "guild.toml charter 1 rules [redundancy] replicas otherwise than this machine's guildfs.ini: "
	      "remove the key there");
	other = machine;
	other.cipher = "plain";
	CHECK(gfs::parse_guild_file(whole, other).error().message.find("rules [modules] cipher otherwise") !=
	      std::string::npos);
	other = machine;
	other.critical_approvals = 5;
	CHECK(gfs::parse_guild_file(whole, other).error().message.find("[deletion] critical_approvals") !=
	      std::string::npos);
	machine.cipher = "xchacha";  // what the charter says: asking for the same is no override
	const auto file = gfs::parse_guild_file(whole, machine);
	REQUIRE(file.ok());
	const gfs::GuildConfig &c = file.value().config;
	CHECK(c.replicas == std::array<uint32_t, gfs::STORAGE_CLASSES>{gfs::R_DEFAULT_SWARM, 2, 2});
	CHECK(c.cipher == "xchacha");
	CHECK(c.codec == "lz4");
	CHECK(c.critical_approvals == 1);
	CHECK(c.routing == "greedy_nearest");  // a machine's own choice stays
	CHECK(c.founders == std::vector{keys(1).public_key, keys(2).public_key});
	REQUIRE(file.value().charter.has_value());
	const gfs::Charter charter = file.value().charter.value_or(gfs::Charter{});
	CHECK(charter.keepers.size() == 2);
	CHECK(charter.deciders.size() == 3);  // the founders and the approver
	CHECK(std::ranges::find(charter.formats, "cipher=xchacha") != charter.formats.end());
	CHECK(std::ranges::find(charter.formats, "codec=lz4") != charter.formats.end());
	CHECK(charter.repair_delay_archive_s == gfs::GuildConfig{}.repair_delay_archive.count());
	CHECK(file.value().seals.size() == 2);
	// a change of a rule after sealing breaks every seal
	std::string changed = sealed_by(sealed_by(text, 1), 2);
	changed.replace(changed.find("archive_replicas = 2"), 20, "archive_replicas = 1");
	CHECK(refusal(changed).find("sealed by 0 of the 2") != std::string::npos);
}

TEST_CASE("guild file: a charter that cannot be kept, or is badly written, is refused"){
	CHECK(refusal(chartered("critical_replicas = 3\n")) ==
	      "guild.toml charter 1 promises more copies or units of a segment than it has keepers of distinct "
	      "owners");
	CHECK(refusal(chartered("version = 0\n")).find("version") != std::string::npos);
	CHECK(refusal(chartered("copies = 3\n")).find("unknown key 'copies'") != std::string::npos);
	CHECK(refusal("[charter]\nquorum = 1\n").find("needs [guild] root") != std::string::npos);
	const std::string rootless = "[[founder]]\nkey = \"" + gfs::hex_of(keys(1).public_key) + "\"\n";
	CHECK(refusal(rootless).find("needs [guild] root") != std::string::npos);
	CHECK(refusal(chartered() + "[[founder]]\nname = \"x\"\n").find("[[founder]] 3") != std::string::npos);
	CHECK(refusal(chartered() + "[[founder]]\n") == "guild.toml [[founder]] 3: needs a key");
	const std::string founder = "founder = \"" + gfs::hex_of(keys(1).public_key) + "\"\n";
	CHECK(refusal(chartered() + "[[seal]]\n" + founder + "signature = \"abcd\"\n") ==
	      "guild.toml [[seal]] 1: needs a founder's key and a signature in hex");
	CHECK(refusal(chartered() + "[[seal]]\nsignature = \"abcd\"\n").find("[[seal]] 1") != std::string::npos);
	CHECK(refusal(chartered() + "[[seal]]\nby = 1\n").find("[[seal]] 1") != std::string::npos);
}

TEST_CASE("guild file: a charter lists only keepers and approvers; a seal or root alone is no charter"){
	const auto key = [](uint8_t n) { return "\"" + gfs::hex_of(keys(n).public_key) + "\"\n"; };
	const std::string more = chartered() +
	                         "[[peer]]\nname = \"pc\"\nhost = \"10.0.0.3\"\nport = 7101\n"
	                         "capacity = 9\nkey = " +
	                         key(6) + "[[user]]\nname = \"bob\"\nkey = " + key(7);
	const auto file = gfs::parse_guild_file(sealed_by(sealed_by(more, 1), 2));
	REQUIRE(file.ok());
	const gfs::Charter charter = file.value().charter.value_or(gfs::Charter{});
	CHECK(charter.keepers.size() == 2);
	CHECK(charter.deciders.size() == 3);
	const std::string founder = "founder = \"" + gfs::hex_of(keys(1).public_key) + "\"\n";
	const std::string zeros = "signature = \"" + std::string(2 * gfs::SIGNATURE_SIZE, '0') + "\"\n";
	CHECK(refusal("[[seal]]\n" + founder + zeros).find("needs [guild] root") != std::string::npos);
	CHECK(refusal("[guild]\nroot = " + key(1) + "[charter]\nquorum = 1\n").find("and a [[founder]]") !=
	      std::string::npos);
	CHECK(refusal(chartered() + "[[seal]]\n" + founder + "signature = \"not hex\"\n") ==
	      "guild.toml [[seal]] 1: needs a founder's key and a signature in hex");
}

TEST_CASE("guild file: a founder seals the charter of the guild file as it stands"){
	const gfs::test::ScratchDir dir;
	const std::string guild = (dir.path() / "guild.toml").string();
	std::ofstream(guild) << chartered();
	const auto identity = [&](uint8_t n){
		const std::string file = (dir.path() / ("k" + std::to_string(n))).string();
		const gfs::Identity id{.key = keys(n),
		                       .chain = gfs::root_chain(keys(n), keys(1).public_key, gfs::wall_us()),
		                       .layer_secret = {}};
		REQUIRE(gfs::save_identity(file, id).ok());
		return file;
	};
	std::string sealed = chartered();
	for (const uint8_t n : {uint8_t{1}, uint8_t{2}}){
		const auto block = gfs::seal_charter(guild, identity(n));
		REQUIRE(block.ok());
		CHECK(block.value().find(gfs::hex_of(keys(n).public_key)) != std::string::npos);
		sealed += block.value();
	}
	CHECK(gfs::parse_guild_file(sealed).ok());
	CHECK(gfs::seal_charter(guild, identity(9)).error().message.find("is no founder") != std::string::npos);
	CHECK_FALSE(gfs::seal_charter(guild, (dir.path() / "missing").string()).ok());
	CHECK_FALSE(gfs::seal_charter((dir.path() / "nowhere.toml").string(), identity(1)).ok());
	const std::string plain = (dir.path() / "plain.toml").string();
	std::ofstream(plain) << SAMPLE;
	CHECK(gfs::seal_charter(plain, identity(1)).error().message.find("holds no charter") !=
	      std::string::npos);
}

TEST_CASE("guild file: a client that opens refuses a charter older than the one its state keeps"){
	const gfs::test::ScratchDir dir;
	const std::string founder = (dir.path() / "k1").string();
	REQUIRE(
		gfs::save_identity(founder, {.key = keys(1),
	                                 .chain = gfs::root_chain(keys(1), keys(1).public_key, gfs::wall_us()),
	                                 .layer_secret = {}})
			.ok());
	const auto file = [](const std::string &text){
		return gfs::parse_guild_file(sealed_by(sealed_by(text, 1), 2)).value();
	};
	const std::string rules = "archive_replicas = 2\ncritical_replicas = 2\n";
	gfs::Machine machine;
	machine.state = (dir.path() / "state").string();
	machine.identity = founder;
	// whatever else its start needs, the first open kept charter 2 before it read a record
	(void)gfs::open_client(file(chartered("version = 2\n" + rules)), machine);
	const auto older = gfs::open_client(file(chartered(rules)), machine);
	REQUIRE_FALSE(older.ok());
	CHECK(older.error().message == "guild.toml: charter 1 is older than the charter 2 this member accepted");
}

TEST_CASE("guild file: a member keeps the charter it accepted and takes only the one after it"){
	const auto file = [](const std::string &text){
		return gfs::parse_guild_file(sealed_by(sealed_by(text, 1), 2)).value();
	};
	const auto refused = [](const gfs::GuildFile &f, gfs::IControlPlaneBackend &state){
		const gfs::Result<void> kept = gfs::keep_charter(f, state);
		return kept.ok() ? "" : kept.error().message;
	};
	const std::string rules = "archive_replicas = 2\ncritical_replicas = 2\n";
	const gfs::GuildFile first = file(chartered(rules));
	const gfs::GuildFile second = file(chartered("version = 2\n" + rules));
	gfs::test::FlakyControl state;
	CHECK(refused(first, state).empty());
	CHECK(refused(first, state).empty());
	CHECK(refused(second, state).empty());
	CHECK(refused(first, state) == "guild.toml: charter 1 is older than the charter 2 this member accepted");
	CHECK(refused(file(chartered("version = 2\narchive_replicas = 1\ncritical_replicas = 2\n")), state) ==
	      "guild.toml: charter 2 is not the charter 2 this member accepted");
	// another guild's founders, who sealed their own rules: not a quorum of the ones kept
	std::string foreign = chartered("version = 3\n" + rules);
	const std::string second_founder = gfs::hex_of(keys(2).public_key);
	foreign.replace(foreign.find(second_founder), second_founder.size(), gfs::hex_of(keys(6).public_key));
	const gfs::GuildFile theirs = gfs::parse_guild_file(sealed_by(sealed_by(foreign, 1), 6)).value();
	CHECK(refused(theirs, state)
	          .starts_with("guild.toml: charter 3 is sealed by 1 of the 2 founders it needs"));
	// a guild without a charter keeps none; what cannot be read or decoded stops the start
	gfs::test::FlakyControl other;
	CHECK(refused(gfs::parse_guild_file(SAMPLE).value(), other).empty());
	CHECK(other.store.get(gfs::test::text("charter")).value().siblings.empty());
	REQUIRE(other.put(gfs::test::text("charter"), gfs::test::text("junk"), {}).ok());
	CHECK(refused(first, other).find("is malformed") != std::string::npos);
	other.fail_get = true;
	CHECK(refused(first, other) == "flaky control: get");
}

TEST_CASE("guild file: a keeper publishes its charter, a member says once the guild sealed a newer"){
	const std::string rules = "archive_replicas = 2\ncritical_replicas = 2\n";
	const auto file = [](const std::string &text){
		return gfs::parse_guild_file(sealed_by(sealed_by(text, 1), 2)).value();
	};
	const gfs::GuildFile first = file(chartered(rules));
	const gfs::GuildFile second = file(chartered("version = 2\n" + rules));
	// the first charter at `version`, of the guild `guild`, sealed by keys(n) for each n of `by`
	REQUIRE(first.charter.has_value());
	const gfs::Charter base = first.charter.value_or(gfs::Charter{});
	const auto sealed_as = [&](uint64_t version, const std::vector<uint8_t> &by, const gfs::Hash &guild){
		gfs::SealedCharter s{.charter = base, .seals = {}};
		s.charter.version = version;
		s.charter.guild = guild;
		for (const uint8_t n : by){
			s.seals.push_back(gfs::seal(s.charter, keys(n)));
		}
		return gfs::encode_sealed(s);
	};
	const gfs::Hash ours = base.guild;
	const gfs::Bytes key = gfs::test::text("charter");
	gfs::test::FlakyControl control;
	std::atomic<uint64_t> told{0};
	const auto says = [&](const gfs::GuildFile &f) { return gfs::watch_charter(f, control, told); };
	const auto holds = [&] { return control.store.get(key).value().siblings; };
	const auto store = [&](const gfs::Bytes &value){
		REQUIRE(control.put(key, value, control.store.get(key).value().context).ok());
	};
	// no record: nothing to say, and a keeper stores its own; then it holds the same one
	CHECK(says(first).empty());
	REQUIRE(gfs::publish_charter(first, control).ok());
	CHECK(holds() == std::vector<gfs::Bytes>{sealed_as(1, {1, 2}, ours)});
	REQUIRE(gfs::publish_charter(first, control).ok());
	CHECK(says(first).empty());
	// the next, sealed by a quorum: said once, and a keeper on the one before leaves it there
	store(sealed_as(2, {1, 2}, ours));
	CHECK(says(first) ==
	      "guildfs: the guild sealed charter 2; this member runs charter 1 until it is restarted "
	      "with it");
	CHECK(says(first).empty());
	// from then on the member also reads and writes the records on the next charter's keepers
	REQUIRE(control.published.peers.size() == base.keepers.size());
	CHECK(control.published.epoch == 1);
	for (const gfs::CharterKeeper &k : base.keepers){
		const auto at = std::ranges::find(control.published.peers, k.key, &gfs::PeerDescriptor::id);
		REQUIRE(at != control.published.peers.end());
		CHECK(at->domains[1] == k.owner);
	}
	control.published = {};
	REQUIRE(gfs::publish_charter(first, control).ok());
	CHECK(holds() == std::vector<gfs::Bytes>{sealed_as(2, {1, 2}, ours)});
	// an older one: nothing to say, and a keeper on the newer replaces it
	store(sealed_as(1, {1, 2}, ours));
	told = 0;
	CHECK(says(second).empty());
	REQUIRE(gfs::publish_charter(second, control).ok());
	CHECK(holds() == std::vector<gfs::Bytes>{sealed_as(2, {1, 2}, ours)});
	// sealed by too few, a forged seal, another guild's, junk: ignored, then overwritten
	gfs::Bytes forged = sealed_as(2, {1, 2}, ours);
	forged.back() ^= std::byte{1};
	const gfs::Hash theirs = gfs::hash_bytes(gfs::test::text("another guild"));
	for (const gfs::Bytes &record : {sealed_as(2, {1}, ours), forged, sealed_as(2, {1, 2}, theirs),
	                                 sealed_as(3, {1, 2}, theirs), gfs::test::text("junk")}){
		store(record);
		CHECK(says(first).empty());
		REQUIRE(gfs::publish_charter(first, control).ok());
		CHECK(holds() == std::vector<gfs::Bytes>{sealed_as(1, {1, 2}, ours)});
	}
	// a version skipped: it cannot be checked, which is said once, naming both
	store(sealed_as(3, {1, 2}, ours));
	CHECK(says(first) ==
	      "guildfs: the keepers hold charter 3; this member runs charter 1, which "
	      "cannot check it: a version was skipped");
	CHECK(says(first).empty());
	CHECK(control.published.peers.empty());  // and its keepers are not taken
	// another charter of this member's own version, sealed by a quorum of its founders: one of
	// them sealed both, which is said once; with too few seals it is junk
	gfs::SealedCharter rival{.charter = base, .seals = {}};
	rival.charter.critical_approvals = 0;
	rival.seals = {gfs::seal(rival.charter, keys(1))};
	told = 0;
	store(gfs::encode_sealed(rival));
	CHECK(says(first).empty());
	rival.seals.push_back(gfs::seal(rival.charter, keys(2)));
	store(gfs::encode_sealed(rival));
	CHECK(says(first).find("another charter 1 than the one this member runs") != std::string::npos);
	CHECK(says(first).empty());
	// a guild without a charter does none of this; a record that cannot be read says nothing
	gfs::test::FlakyControl other;
	const gfs::GuildFile plain = gfs::parse_guild_file(SAMPLE).value();
	REQUIRE(gfs::publish_charter(plain, other).ok());
	CHECK(gfs::watch_charter(plain, other, told).empty());
	CHECK(other.store.get(key).value().siblings.empty());
	control.fail_get = true;
	CHECK(says(first).empty());
	CHECK(gfs::publish_charter(first, control).error().message == "flaky control: get");
}
