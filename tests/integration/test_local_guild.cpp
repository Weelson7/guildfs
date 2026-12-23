// Roadmap P3: a guild of peers on loopback, each with its own TcpDirect endpoint and LocalDisk,
// and a client that keeps its records in a state directory, all composed from guildfs.ini and
// guild.toml text
// peers listen on ports the system picks, so no two test runs race for one
// tools/gates/p3.py runs the cases named "local guild*", the dataset matrix also under TSan
#include <doctest/doctest.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "config.hpp"
#include "control/local_store/local_store.hpp"
#include "control/quorum_store/records.hpp"
#include "discovery/rendezvous/rendezvous.hpp"
#include "discovery/static_address_book/static_address_book.hpp"
#include "engine/roles.hpp"
#include "file/api.hpp"
#include "net/api.hpp"
#include "registry/registry.hpp"
#include "setup.hpp"
#include "support/faults.hpp"
#include "support/fixtures.hpp"
#include "support/os.hpp"
#include "support/scratch_dir.hpp"
#include "support/whole.hpp"
#include "transport/tcp_direct/tcp_direct.hpp"
#include "wire/bytes.hpp"
#include "wire/unit_ref.hpp"

namespace fs = std::filesystem;

namespace{

struct Shape{
	uint32_t peers = 3;
	uint32_t non_keepers = 0;  // the last peers are not keepers
	uint32_t relays = 0;       // the first peers relay
	uint32_t regions = 1;
	uint32_t replicas = 3;  // of Archive and Critical
	std::string placement = "gcrush";
	std::string routing = "por";
	std::string storage = "local_disk";
	std::string control = "local_store";
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	std::string discovery{};  // by default rendezvous under quorum_store, else the static book
	std::string cipher = "plain";
	uint32_t repair_delay_s = 3600;  // of Archive and Critical; repairs are scanned every second
	uint32_t scrub_s = 3600;         // how often peers check their units
	bool keyed = false;              // a root key, and every peer's own key in an identity file
};

// the guildfs.ini every machine of `shape` shares; with local_store the member records that
// rendezvous reads are not kept, so the guild file's addresses are all
std::string guildfs_ini(const Shape &shape){
	const std::string r = std::to_string(shape.replicas);
	const std::string delay = std::to_string(shape.repair_delay_s);
	std::string discovery = shape.discovery;
	if (discovery.empty()){
		discovery = shape.control == "quorum_store" ? "rendezvous" : "static_address_book";
	}
	return "[identity]\nseed = 3\n[repair]\nscan_seconds = 1\nscrub_seconds = " +
	       std::to_string(shape.scrub_s) + "\narchive_delay_seconds = " + delay +
	       "\ncritical_delay_seconds = " + delay + "\n[redundancy]\narchive_replicas = " + r +
	       "\ncritical_replicas = " + r +
	       "\n[modules]\nredundancy = replication\nplacement = " + shape.placement +
	       "\nrouting = " + shape.routing + "\nstorage = " + shape.storage + "\ncontrol = " + shape.control +
	       "\ncipher = " + shape.cipher + "\ndiscovery = " + discovery + "\n";
}

// guild.toml for `shape`, peers p1..pN, on placeholder ports
std::string guild_toml(const Shape &shape){
	std::string t;
	for (uint32_t i = 0; i < shape.peers; ++i){
		const bool keeper = i + shape.non_keepers < shape.peers;
		t += "[[peer]]\nname = \"p" + std::to_string(i + 1) +
		     "\"\nhost = \"127.0.0.1\"\nport = " + std::to_string(i + 1) +
		     "\nregion = " + std::to_string(i % shape.regions) + "\nowner = " + std::to_string(i) +
		     "\ncapacity = " + std::to_string(4 * gfs::SEGMENT_SIZE) +
		     "\nkeeper = " + (keeper ? "true" : "false") +
		     "\nrelays = " + (i < shape.relays ? "true" : "false") + "\n";
	}
	return t;
}

// a port nothing listens on now, for a peer that must know its own before it starts
uint16_t free_port(){
	const gfs::Result<gfs::net::Socket> sock = gfs::net::listen("127.0.0.1", 0);
	REQUIRE(sock.ok());
	const uint16_t port = gfs::net::local_port(sock.value());
	gfs::net::close(sock.value());
	return port;
}

struct LocalGuild{
	explicit LocalGuild(Shape s) : shape(std::move(s)){
		const gfs::Setup setup = gfs::parse_setup(guildfs_ini(shape)).value();
		file = gfs::parse_guild_file(guild_toml(shape), setup.config).value();
		if (shape.keyed){
			file.config.root = gfs::init_root(identity("root")).value();
			for (gfs::PeerConfig &p : file.peers){
				p.key = gfs::invite_member(identity("root"), identity(p.name), p.keeper ? "keeper" : "peer")
				            .value();
			}
		}
		for (gfs::PeerConfig &p : file.peers){
			p.port = free_port();  // every port is in the file before a peer starts
		}
		for (const gfs::PeerConfig &p : file.peers){
			peers.push_back(gfs::start_peer(file, machine(p.name)).value());
		}
	}

	[[nodiscard]] gfs::test::Whole client(const gfs::GuildFile &with) const{
		return gfs::open_client(with, {.state = (dir.path() / "client").string()}).value();
	}

	// what guildfs.ini says on peer `name`'s machine: its data in the scratch directory, and in a
	// keyed guild its identity file
	[[nodiscard]] gfs::Machine machine(const std::string &name) const{
		return {.peer = name,
		        .peer_identity = shape.keyed ? identity(name) : "",
		        .data = (dir.path() / name).string()};
	}
	[[nodiscard]] gfs::test::Whole client() const { return client(file); }

	// the identity file of member `name` (or the root's), in a keyed guild
	[[nodiscard]] std::string identity(const std::string &name) const{
		return (dir.path() / (name + ".id")).string();
	}

	// unit files peer `n` (from 1) holds
	[[nodiscard]] size_t units_on(uint32_t n) const{
		size_t count = 0;
		std::error_code ec;
		const fs::path units = dir.path() / ("p" + std::to_string(n)) / "units";
		for (auto it = fs::recursive_directory_iterator(units, ec); !ec && it != fs::end(it);
		     it.increment(ec)){
			count += it->is_regular_file() ? 1 : 0;
		}
		return count;
	}

	gfs::test::ScratchDir dir;
	Shape shape;
	gfs::GuildFile file;
	std::vector<std::unique_ptr<gfs::RunningPeer>> peers;
};

// small files, one file larger than a segment, and a sparse binary
std::vector<std::pair<std::string, gfs::Bytes>> dataset(){
	std::vector<std::pair<std::string, gfs::Bytes>> files;
	for (uint8_t i = 0; i < 8; ++i){
		files.emplace_back("small/" + std::to_string(i), gfs::test::pattern(1 + i * 997U, i));
	}
	files.emplace_back("large", gfs::test::pattern(gfs::SEGMENT_SIZE + 4097, 9));
	gfs::Bytes sparse(3 * gfs::MiB);
	for (const size_t at : {size_t{0}, size_t{gfs::MiB}, sparse.size() - 1}){
		sparse[at] = std::byte{0x5A};
	}
	files.emplace_back("sparse.bin", std::move(sparse));
	files.emplace_back("empty", gfs::Bytes{});
	return files;
}

// what this process wrote to stderr, through `file`, until it said `text` or `wait` passed
std::string stderr_until(const fs::path &file, std::string_view text, std::chrono::seconds wait){
	(void)std::fflush(stderr);
	const int saved = dup(fileno(stderr));
	const std::unique_ptr<FILE, int (*)(FILE *)> into(std::fopen(file.string().c_str(), "wb"), &std::fclose);
	REQUIRE(into != nullptr);
	REQUIRE(dup2(fileno(into.get()), fileno(stderr)) >= 0);
	const auto deadline = std::chrono::steady_clock::now() + wait;
	std::string said;
	while (said.find(text) == std::string::npos && std::chrono::steady_clock::now() < deadline){
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		std::ifstream in(file, std::ios::binary);
		said.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
	}
	REQUIRE(dup2(saved, fileno(stderr)) >= 0);
	(void)close(saved);
	return said;
}

}  // namespace

TEST_CASE("local guild: the dataset matrix round-trips byte-identically"){
	for (const char *storage : {"local_disk", "in_memory"}){
		CAPTURE(storage);
		const LocalGuild g({.storage = storage});
		gfs::test::Whole c = g.client();
		for (const auto &file : dataset()){
			CAPTURE(file.first);
			const auto put = c.put(file.second, file.first, "archive");
			INFO((put.ok() ? std::string() : put.error().message));
			REQUIRE(put.ok());
		}
		for (const auto &file : dataset()){
			CAPTURE(file.first);
			const auto back = c.get(file.first);
			REQUIRE(back.ok());
			CHECK(back.value() == file.second);
		}
		CHECK(c.ls("small/").value().size() == 8);
	}
}

TEST_CASE("local guild: under xchacha, peers hold sealed units that members read back"){
	const gfs::Bytes data = gfs::test::pattern(3 * gfs::MiB + 5, 4);
	const LocalGuild seeded({.cipher = "xchacha"});
	gfs::test::Whole c = seeded.client();
	REQUIRE(c.put(data, "doc", "archive").ok());
	CHECK(c.get("doc").value() == data);
	const gfs::ByteView probe = gfs::ByteView(data).subspan(gfs::MiB, 64);
	std::error_code ec;
	for (auto it = fs::recursive_directory_iterator(seeded.dir.path() / "p1" / "units", ec);
	     !ec && it != fs::end(it); it.increment(ec)){
		const gfs::Result<gfs::Bytes> unit =
			it->is_regular_file() ? gfs::read_file(it->path()) : gfs::Result<gfs::Bytes>(gfs::Bytes{});
		CHECK((unit.ok() && std::search(unit.value().begin(), unit.value().end(), probe.begin(),
		                                probe.end()) == unit.value().end()));
	}
	// with a root key, the layer secret reaches users, not peers
	LocalGuild keyed({.peers = 3, .cipher = "xchacha", .keyed = true});
	const gfs::PeerId alice =
		gfs::invite_member(keyed.identity("root"), keyed.identity("alice"), "user").value();
	keyed.file.users = {{.name = "alice", .approver = false, .key = alice}};
	gfs::test::Whole member = gfs::open_client(keyed.file, {.identity = keyed.identity("alice"),
	                                                        .state = (keyed.dir.path() / "alice").string()})
	                              .value();
	REQUIRE(member.put(data, "doc", "archive").ok());
	CHECK(member.get("doc").value() == data);
	const auto root_id = gfs::load_identity(keyed.identity("root")).value();
	CHECK(gfs::load_identity(keyed.identity("alice")).value().layer_secret == root_id.layer_secret);
	CHECK_FALSE(gfs::load_identity(keyed.identity("p1")).value().layer_secret.has_value());
}

TEST_CASE("local guild: records outlive the client; history, rm and status work across runs"){
	const LocalGuild g({});
	{
		gfs::test::Whole c = g.client();
		REQUIRE(c.put(gfs::test::text("one"), "notes", "swarm").value() == 1);
		REQUIRE(c.put(gfs::test::text("two"), "notes", "archive").value() == 2);
	}
	gfs::test::Whole c = g.client();
	CHECK(c.get("notes").value() == gfs::test::text("two"));
	const auto history = c.history("notes").value();
	REQUIRE(history.size() == 2);
	CHECK(history[0].storage_class == "swarm");
	CHECK(history[1].size == 3);
	CHECK(c.rm("notes").value().version == 3);
	CHECK(c.ls("").value().empty());
	CHECK(c.history("notes").value().back().kind == "tombstone");
	CHECK_FALSE(c.get("notes").ok());
	CHECK_FALSE(c.rm("notes").ok());
	CHECK_FALSE(c.put(gfs::test::text("x"), "p", "gold").ok());
	for (const gfs::PeerStatus &s : c.status()){
		CHECK(s.reachable);
	}
}

TEST_CASE("local guild: a flipped byte on one disk is caught and read around"){
	const LocalGuild g({});
	gfs::test::Whole c = g.client();
	const gfs::Bytes data = gfs::test::pattern(50'000, 3);
	REQUIRE(c.put(data, "precious", "archive").ok());
	// flips one byte in every unit file of the first peer
	for (const auto &entry : fs::recursive_directory_iterator(g.dir.path() / "p1" / "units")){
		if (entry.is_regular_file()){
			std::fstream f(entry.path(), std::ios::in | std::ios::out | std::ios::binary);
			f.seekp(-1, std::ios::end);
			f.put('\x7f');
		}
	}
	for (int i = 0; i < 5; ++i){
		const auto back = c.get("precious");
		REQUIRE(back.ok());
		CHECK(back.value() == data);
	}
}

TEST_CASE("local guild: a peer that is down is reported, and reads go around it"){
	LocalGuild g({});
	gfs::test::Whole c = g.client();
	REQUIRE(c.put(gfs::test::text("still here"), "doc", "archive").ok());
	REQUIRE(c.put(gfs::test::text("cached"), "swarm", "swarm").ok());
	const auto health = [&]{
		std::vector<std::string> out;
		for (const gfs::FileEntry &e : c.ls("").value()){
			out.push_back(e.health);
		}
		return out;
	};
	CHECK(health() == std::vector<std::string>{"protected", "swarm"});
	g.peers[0].reset();
	CHECK(health() == std::vector<std::string>{"at risk", "swarm"});
	CHECK(c.get("doc").value() == gfs::test::text("still here"));
	const auto status = c.status();
	REQUIRE(status.size() == 3);
	CHECK_FALSE(status[0].reachable);
	CHECK(status[1].reachable);
	CHECK(status[0].address.find("127.0.0.1:") == 0);
	g.peers.clear();
	CHECK(health() == std::vector<std::string>{"unavailable", "swarm"});
	CHECK(c.revoke("p1").error().message.find("needs control quorum_store") != std::string::npos);
}

TEST_CASE("local guild: Critical needs R distinct regions; with R + 1, a dead peer is replaced"){
	{
		LocalGuild exact({.peers = 3, .regions = 3});
		gfs::test::Whole c = exact.client();
		REQUIRE(c.put(gfs::test::text("k1"), "vault/a", "critical").ok());
		exact.peers[1].reset();
		const auto refused = c.put(gfs::test::text("k2"), "vault/b", "critical");
		REQUIRE_FALSE(refused.ok());
		CHECK(c.ls("vault/").value().size() == 1);
	}
	LocalGuild spare({.peers = 4, .regions = 4});
	gfs::test::Whole c = spare.client();
	spare.peers[2].reset();
	for (int i = 0; i < 6; ++i){
		const std::string path = "vault/" + std::to_string(i);
		REQUIRE(c.put(gfs::test::text(path), path, "critical").ok());
		CHECK(c.get(path).value() == gfs::test::text(path));
	}
}

TEST_CASE("local guild: swapping placement and routing in guildfs.ini still round-trips"){
	const LocalGuild g({.placement = "gcrush", .routing = "por"});
	const auto files = dataset();
	{
		gfs::test::Whole c = g.client();
		for (size_t i = 0; i + 2 < files.size(); ++i){
			REQUIRE(c.put(files[i].second, files[i].first, "archive").ok());
		}
	}
	gfs::GuildFile swapped = g.file;
	swapped.config.placement = "round_robin";
	swapped.config.routing = "greedy_nearest";
	{
		gfs::test::Whole c = g.client(swapped);
		for (size_t i = 0; i + 2 < files.size(); ++i){
			CHECK(c.get(files[i].first).value() == files[i].second);
		}
		REQUIRE(c.put(gfs::test::text("written by round_robin"), "rr", "archive").ok());
	}
	CHECK(g.client().get("rr").value() == gfs::test::text("written by round_robin"));
}

TEST_CASE("local guild: roles refuse configurations they cannot run"){
	const LocalGuild g({});
	gfs::GuildFile in_process = g.file;
	in_process.config.transport = "in_process";
	CHECK_FALSE(gfs::start_peer(in_process, g.machine("p1")).ok());
	CHECK_FALSE(gfs::open_client(in_process, {.state = (g.dir.path() / "c2").string()}).ok());
	CHECK(gfs::start_peer(g.file, g.machine("nobody")).error().message.find("no peer named") !=
	      std::string::npos);
	CHECK(gfs::start_peer(g.file, g.machine("p1")).error().message.find("another process holds") !=
	      std::string::npos);
	gfs::Machine same_port = g.machine("p1");
	same_port.data = (g.dir.path() / "p1-copy").string();
	CHECK(gfs::start_peer(g.file, same_port).error().message.find("listen") != std::string::npos);
	gfs::GuildFile odd = g.file;
	odd.config.storage = "tape";
	odd.peers[0].port = 0;
	CHECK(gfs::start_peer(odd, g.machine("p1")).error().message.find("tape") != std::string::npos);
	gfs::GuildFile no_dir = g.file;
	gfs::Machine no_dir_at = g.machine("p1");
	no_dir_at.data.clear();
	no_dir.peers[0].port = 0;
	CHECK(gfs::start_peer(no_dir, no_dir_at).error().message.find("data directory") != std::string::npos);
	gfs::GuildFile memory = g.file;
	memory.config.storage = "in_memory";
	memory.peers[0].port = 0;
	// its state is still on disk, so it needs a data directory of its own
	CHECK(gfs::start_peer(memory, g.machine("p1")).error().message.find("another process holds") !=
	      std::string::npos);
	gfs::Machine memory_at = g.machine("p1");
	memory_at.data = (g.dir.path() / "p1-memory").string();
	CHECK(gfs::start_peer(memory, memory_at).ok());
	gfs::GuildFile bad_algorithm = g.file;
	bad_algorithm.config.routing = "magic";
	CHECK_FALSE(gfs::open_client(bad_algorithm, {.state = (g.dir.path() / "c3").string()}).ok());
	gfs::GuildFile bad_identity = g.file;
	bad_identity.config.identity = "trust_me";
	bad_identity.peers[1].port = 0;
	CHECK_FALSE(gfs::start_peer(bad_identity, g.machine("p2")).ok());
	std::ofstream(g.dir.path() / "not_a_dir") << "x";
	CHECK_FALSE(gfs::open_client(g.file, {.state = (g.dir.path() / "not_a_dir").string()}).ok());
	gfs::GuildFile bad_disk = g.file;
	gfs::Machine bad_disk_at = g.machine("p3");
	bad_disk_at.data = (g.dir.path() / "not_a_dir").string();
	bad_disk.peers[2].port = 0;
	CHECK_FALSE(gfs::start_peer(bad_disk, bad_disk_at).ok());
}

TEST_CASE("local guild: corrupt records in the client's state are dropped, not trusted"){
	const LocalGuild g({});
	fs::create_directories(g.dir.path() / "client");
	{
		auto store = gfs::LocalStore::open(g.dir.path() / "client" / "records").value();
		REQUIRE(store->put(gfs::test::text("head/0/bad"), gfs::test::text("junk"), {}).ok());
		REQUIRE(
			store->put(gfs::test::text("version/0/3:bad#00000000000000000001"), gfs::test::text("junk"), {})
				.ok());
	}
	gfs::test::Whole c = g.client();
	CHECK(c.ls("").value().empty());
	CHECK(c.history("bad").error().message.find("no version of it could be read") != std::string::npos);
	CHECK(c.history("never").error().message == "history never: no such file");
	CHECK(c.get("bad").error().message.find("none decodes") != std::string::npos);
	REQUIRE(c.put(gfs::test::text("good"), "bad", "swarm").ok());
	CHECK(c.get("bad").value() == gfs::test::text("good"));
	// one process at a time owns a state directory
	const auto second = gfs::open_client(g.file, {.state = (g.dir.path() / "client").string()});
	REQUIRE_FALSE(second.ok());
	CHECK(second.error().message.find("another process holds") != std::string::npos);
	gfs::test::Whole other = gfs::open_client(g.file, {.state = (g.dir.path() / "other").string()}).value();
	other = std::move(c);
	CHECK(other.status().size() == 3);
}

TEST_CASE("local guild: a peer restarted on its disk serves what it stored before"){
	LocalGuild g({});
	gfs::test::Whole c = g.client();
	const gfs::Bytes data = gfs::test::pattern(200'000, 4);
	REQUIRE(c.put(data, "kept", "archive").ok());
	for (auto &p : g.peers){
		p.reset();
	}
	// only the first peer comes back, on the same port and directory, which its guildfs.ini names here:
	// its guild file entry has moved, and it listens where it did
	gfs::GuildFile moved = g.file;
	moved.peers[0].host = "localhost";
	moved.peers[0].port = 1;
	gfs::Machine p1 = g.machine("p1");
	p1.listen_host = "127.0.0.1";
	p1.listen_port = g.file.peers[0].port;
	g.peers[0] = gfs::start_peer(moved, p1).value();
	CHECK(g.peers[0]->port() == g.file.peers[0].port);
	const auto back = c.get("kept");
	REQUIRE(back.ok());
	CHECK(back.value() == data);
}

TEST_CASE("local guild: a client of another guild is refused by every peer"){
	const LocalGuild g({});
	gfs::GuildFile stranger = g.file;
	stranger.config.seed = 4;  // another root, so another guild; same addresses
	gfs::test::Whole c = gfs::open_client(stranger, {.state = (g.dir.path() / "stranger").string()}).value();
	const auto r = c.put(gfs::test::text("intrusion"), "x", "archive");
	REQUIRE_FALSE(r.ok());
	// its peer keys differ too, so it cannot even reach the guild's peers
	for (const gfs::PeerStatus &s : c.status()){
		CHECK_FALSE(s.reachable);
	}
}

TEST_CASE("local guild: odd paths, a path at the length limit, and many small files"){
	const LocalGuild g({});
	gfs::test::Whole c = g.client();
	const std::vector<std::string> paths{"with space/and 'quotes\"",
	                                     "\xc3\xa9t\xc3\xa9/\xe6\x96\x87\xe4\xbb\xb6", "dots./..hidden",
	                                     std::string(gfs::MAX_PATH_BYTES, 'z')};
	for (const std::string &path : paths){
		CAPTURE(path.size());
		REQUIRE(c.put(gfs::test::text(path.substr(0, 16)), path, "swarm").ok());
		CHECK(c.get(path).value() == gfs::test::text(path.substr(0, 16)));
	}
	// what no folder or mount could show is refused, and stores nothing
	for (const char *path : {"trailing/", "/leading", "a//b", "with\ttab", ""}){
		CAPTURE(path);
		CHECK(c.put(gfs::test::text("x"), path, "swarm").error().message.find("a path is parts between") !=
		      std::string::npos);
	}
	CHECK(c.ls("").value().size() == paths.size());
	const std::string too_long(gfs::MAX_PATH_BYTES + 1, 'z');
	CHECK_FALSE(c.put(gfs::test::text("x"), too_long, "swarm").ok());
	CHECK_FALSE(c.ls(too_long).ok());
	CHECK_FALSE(c.history(too_long).ok());
	for (int i = 0; i < 300; ++i){
		REQUIRE(c.put(gfs::test::text(std::to_string(i)), "many/" + std::to_string(i), "swarm").ok());
	}
	const auto listed = c.ls("many/");
	REQUIRE(listed.ok());
	CHECK(listed.value().size() == 300);
	CHECK(c.get("many/299").value() == gfs::test::text("299"));
}

TEST_CASE("local guild: a full peer makes a write use a spare, in every class"){
	const Shape shape{.peers = 4};
	LocalGuild g(shape);
	// restarts peer 2 with room for nothing
	g.peers[1].reset();
	gfs::GuildFile tight = g.file;
	tight.peers[1].capacity_bytes = 0;
	gfs::Machine tight_at = g.machine("p2");
	tight_at.data = (g.dir.path() / "p2-empty").string();
	g.peers[1] = gfs::start_peer(tight, tight_at).value();
	gfs::test::Whole c = g.client();
	for (int i = 0; i < 10; ++i){
		const std::string path = "d/" + std::to_string(i);
		REQUIRE(c.put(gfs::test::pattern(1000, static_cast<uint8_t>(i)), path, "archive").ok());
		CHECK(c.get(path).value() == gfs::test::pattern(1000, static_cast<uint8_t>(i)));
		REQUIRE(
			c.put(gfs::test::pattern(900, static_cast<uint8_t>(i)), "s/" + std::to_string(i), "swarm").ok());
	}
}

TEST_CASE("local guild: Archive and Critical units go to keepers only, Swarm anywhere"){
	const LocalGuild g({.peers = 4, .non_keepers = 1, .regions = 4});  // Critical needs 3 regions
	gfs::test::Whole c = g.client();
	for (int i = 0; i < 12; ++i){
		const std::string path = "kept/" + std::to_string(i);
		REQUIRE(c.put(gfs::test::text(path), path, i % 2 == 0 ? "archive" : "critical").ok());
	}
	CHECK(g.units_on(4) == 0);
	const auto status = c.status();
	REQUIRE(status.size() == 4);
	CHECK(status[0].keeper);
	CHECK_FALSE(status[3].keeper);
	for (int i = 0; i < 12; ++i){
		REQUIRE(c.put(gfs::test::text("x"), "cache/" + std::to_string(i), "swarm").ok());
	}
	// the twelve cached files hold the same bytes, so they share one unit (Architecture §5.3)
	CHECK(g.units_on(1) + g.units_on(2) + g.units_on(3) + g.units_on(4) == 12 * 3 + 1);

	const LocalGuild none({.peers = 2, .non_keepers = 2});
	gfs::test::Whole d = none.client();
	CHECK(d.put(gfs::test::text("x"), "a", "archive").error().message.find("keeper") != std::string::npos);
	CHECK(d.put(gfs::test::text("x"), "a", "swarm").ok());
}

TEST_CASE("local guild: a peer's certificate lets it store and fetch units on another peer"){
	const LocalGuild g({});
	const gfs::PeerId p1 = gfs::peer_id(g.file, g.file.peers[0]);
	gfs::StaticAddressBook book({{p1,
	                              {gfs::PeerAddress{.kind = gfs::PathKind::direct,
	                                                .host = "127.0.0.1",
	                                                .port = g.file.peers[0].port,
	                                                .relay = {}}}}});
	const gfs::KeyPair self = gfs::key_for(g.file.config, gfs::Role::peer, "p3");
	const auto registry = gfs::make_registry(g.file);
	const gfs::Member member{.id = self.public_key, .capabilities = gfs::peer_capabilities(true)};
	const gfs::Bytes unit = gfs::test::text("repaired unit");
	const gfs::UnitRef ref{.layer = gfs::CLIENT_LAYER, .id = gfs::unit_id(unit)};
	gfs::Bytes put;
	gfs::encode_unit_ref(ref, put);
	gfs::Bytes get = put;
	gfs::Writer(get).u32(0);
	gfs::Writer(get).u32(1);
	put.insert(put.end(), unit.begin(), unit.end());
	const auto asking = [&book](const gfs::PeerId &peer) { return book.addresses(peer); };
	const auto call = [&](gfs::TcpDirect &t, gfs::FrameType type, const gfs::Bytes &payload){
		return t.call(
			{.to = p1, .type = type, .payload = payload, .timeout = std::chrono::milliseconds{5000}});
	};
	{
		// without its certificate, as every peer was before P4, it is refused
		auto bare = gfs::TcpDirect::open(
						{.self = self, .credential = {.subject = self.public_key, .proof = {}}}, asking)
		                .value();
		CHECK_FALSE(call(*bare, gfs::FrameType::shard_put, put).ok());
	}
	auto as_p3 =
		gfs::TcpDirect::open({.self = self, .credential = registry->credential_for(member)}, asking).value();
	REQUIRE(call(*as_p3, gfs::FrameType::shard_put, put).ok());
	const auto back = call(*as_p3, gfs::FrameType::shard_get, get);
	REQUIRE(back.ok());
	CHECK(back.value() == unit);
}

TEST_CASE("local guild: a guild with no peers is a clear error"){
	const LocalGuild empty({.peers = 0});
	gfs::test::Whole c = empty.client();
	CHECK(c.put(gfs::test::text("x"), "a", "swarm").error().message.find("lists no peers") !=
	      std::string::npos);
	CHECK(c.status().empty());
}

TEST_CASE("local guild: a peer joins by announcing itself; snapshots and caches go through it"){
	const LocalGuild g({.peers = 3, .control = "quorum_store"});
	// p4 is in its own guild.toml only, the others and the client learn it from its member record
	// it does not keep: a keeper nobody else names is no keeper, and its record is refused
	gfs::GuildFile with_p4 = g.file;
	gfs::PeerConfig p4 = g.file.peers.back();
	p4.name = "p4";
	p4.port = free_port();
	p4.owner = 9;
	p4.keeper = false;
	with_p4.peers.push_back(p4);
	const auto joined = gfs::start_peer(with_p4, g.machine("p4"));
	REQUIRE(joined.ok());
	// every peer scans each second; a client knows p4 once its record is on the keepers
	const std::string p4_id = gfs::short_hex(gfs::peer_id(with_p4, p4));
	const auto knows_p4 = [&g, &p4_id]{
		gfs::test::Whole probe = g.client();  // closed before the next opens on the same state
		return std::ranges::any_of(probe.status(),
		                           [&p4_id](const gfs::PeerStatus &s) { return s.id == p4_id; });
	};
	bool known = knows_p4();
	for (int i = 0; i < 50 && !known; ++i){
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		known = knows_p4();
	}
	REQUIRE(known);
	gfs::test::Whole c = g.client();
	REQUIRE(c.put(gfs::test::text("v1"), "docs/a", "archive").ok());
	REQUIRE(c.snapshot("monday", "docs/").value() == 1);
	REQUIRE(c.put(gfs::test::text("v2"), "docs/a", "archive").ok());
	CHECK(c.restore_snapshot("monday").value() == 1);
	CHECK(c.get("docs/a").value() == gfs::test::text("v1"));
	CHECK(c.drop_snapshot("monday").ok());
	// p4 is not in the client's guild.toml, so it is named by its key
	CHECK(c.cache("docs/a", gfs::hex_of(gfs::peer_id(with_p4, p4))).value() == 1);
	CHECK(c.cache("docs/a", "nobody").error().message.find("no peer or user named") != std::string::npos);
	// status lists p4 too, unnamed, as its member record says
	const std::vector<gfs::PeerStatus> status = c.status();
	REQUIRE(status.size() == 4);
	CHECK(status[3].name.empty());
	CHECK(status[3].id == gfs::short_hex(gfs::peer_id(with_p4, p4)));
	CHECK(status[3].address == "127.0.0.1:" + std::to_string(p4.port));
	CHECK(status[3].reachable);
	// a peer behind a relay starts like any other, and parks its connection there
	gfs::GuildFile behind = with_p4;
	gfs::PeerConfig p5 = p4;
	p5.name = "p5";
	p5.port = free_port();
	p5.relay = "p1";
	behind.peers.push_back(p5);
	CHECK(gfs::start_peer(behind, g.machine("p5")).ok());
}

TEST_CASE("local guild: a client open before a peer joins finds it once it reads the records again"){
	const LocalGuild g({.peers = 3, .control = "quorum_store"});
	gfs::test::Whole c = g.client();
	REQUIRE(c.put(gfs::test::text("v1"), "docs/a", "archive").ok());
	gfs::GuildFile with_p4 = g.file;
	gfs::PeerConfig p4 = g.file.peers.back();
	p4.name = "p4";
	p4.port = free_port();
	p4.owner = 9;
	p4.keeper = false;
	with_p4.peers.push_back(p4);
	// p4 places with another strategy: its record says so, and the others warn of it but take it
	with_p4.config.placement = "round_robin";
	CHECK(gfs::settings_of(with_p4.config) != gfs::settings_of(g.file.config));
	gfs::GuildConfig slower = g.file.config;
	slower.repair_scan = std::chrono::seconds(60);
	CHECK(gfs::settings_of(slower) == gfs::settings_of(g.file.config));
	const auto joined = gfs::start_peer(with_p4, g.machine("p4"));
	REQUIRE(joined.ok());
	// the client read the records when it opened, before p4 was there; p4 announces itself at its
	// first round, and the client reads them again each second (scan_seconds), not restarted
	CHECK(c.status().size() == 3);
	const std::string p4_hex = gfs::hex_of(gfs::peer_id(with_p4, p4));
	auto cached = c.cache("docs/a", p4_hex);
	for (int i = 0; i < 40 && !cached.ok(); ++i){
		std::this_thread::sleep_for(std::chrono::milliseconds(250));
		cached = c.cache("docs/a", p4_hex);
	}
	REQUIRE(cached.ok());
	CHECK(cached.value() == 1);
	const std::vector<gfs::PeerStatus> status = c.status();
	REQUIRE(status.size() == 4);
	CHECK(status[3].id == gfs::short_hex(gfs::peer_id(with_p4, p4)));
	CHECK(status[3].reachable);
}

TEST_CASE("local guild: a keeper behind a NAT with no relay named is asked after the others"){
	LocalGuild g({.peers = 3, .control = "quorum_store"});
	gfs::GuildFile hidden = g.file;
	hidden.peers[2].reachable = false;
	REQUIRE(gfs::hidden_keepers(hidden) == std::vector{gfs::peer_id(hidden, hidden.peers[2])});
	// p1 restarts taking p3 as down at first, and the client reads the member records from p1 and
	// p2 before it opens the path records; p1 and p2 make a quorum, and p3 is still written to
	g.peers[0].reset();
	g.peers[0] = gfs::start_peer(hidden, g.machine("p1")).value();
	gfs::test::Whole c = g.client(hidden);
	REQUIRE(c.put(gfs::test::text("behind"), "n", "archive").ok());
	CHECK(c.get("n").value() == gfs::test::text("behind"));
	CHECK(g.units_on(3) == 1);
}

TEST_CASE("local guild: a peer behind a NAT joins from one keeper's address and picks its relay"){
	LocalGuild g({.peers = 3, .relays = 2, .replicas = 2, .control = "quorum_store"});
	// of the two relays, the one with the smaller key is down: its record stays, it does not answer
	// the other restarts on the port it was given, which its record then names
	const gfs::PeerId r1 = gfs::peer_id(g.file, g.file.peers[0]);
	const gfs::PeerId r2 = gfs::peer_id(g.file, g.file.peers[1]);
	const size_t up = r1 < r2 ? 1 : 0;
	g.peers[1 - up].reset();
	g.peers[up].reset();
	g.peers[up] = gfs::start_peer(g.file, g.machine(g.file.peers[up].name)).value();
	// p4 and the client know the guild's keepers, which the guild file names (a keeper is a vote, so no
	// member record adds one), and nothing about each other
	const gfs::GuildFile keeper_only{.config = g.file.config, .peers = g.file.peers, .users = {}};
	gfs::GuildFile joining = keeper_only;
	gfs::PeerConfig p4 = g.file.peers[2];
	p4.name = "p4";
	p4.port = free_port();
	p4.keeper = false;
	p4.relays = false;
	p4.reachable = false;
	joining.peers.push_back(p4);
	// the relay announces itself at once, but its put waits for the down keeper's refusal, which
	// Windows reports after about two seconds: until its record is there, p4 finds no relay and stops
	auto joined = gfs::start_peer(joining, g.machine("p4"));
	for (int i = 0; i < 12 && !joined.ok(); ++i){
		std::this_thread::sleep_for(std::chrono::seconds(1));
		joined = gfs::start_peer(joining, g.machine("p4"));
	}
	REQUIRE(joined.ok());
	REQUIRE(g.client(keeper_only).put(gfs::test::text("joined"), "j", "archive").ok());
	// p4 announces itself at its first round, which Windows delays by the down keeper's refusal, and
	// a client knows only the members announced before it opened
	const std::string p4_hex = gfs::hex_of(gfs::peer_id(joining, p4));
	auto cached = g.client(keeper_only).cache("j", p4_hex);
	for (int i = 0; i < 12 && !cached.ok(); ++i){
		std::this_thread::sleep_for(std::chrono::seconds(1));
		cached = g.client(keeper_only).cache("j", p4_hex);
	}
	REQUIRE(cached.ok());
	CHECK(cached.value() == 1);
	// p4's member record, read from p3's disk, names the relay that answered as its first path
	g.peers[2].reset();
	auto records = gfs::LocalStore::open(g.dir.path() / "p3" / "records");
	REQUIRE(records.ok());
	const gfs::Versioned got =
		records.value()->get(gfs::text_bytes("member/" + gfs::hex_of(gfs::peer_id(joining, p4)))).value();
	REQUIRE(got.siblings.size() == 1);
	const gfs::Record kept = gfs::decode_record(got.siblings[0]).value();  // as the replica keeps it
	const gfs::Announcement a = gfs::decode_announcement(kept.back().value).value();
	CHECK(a.addresses.front().kind == gfs::PathKind::relayed);
	CHECK(a.addresses.front().relay == (r1 < r2 ? r2 : r1));
}

TEST_CASE("local guild: a peer behind a NAT with no relay to pick, no keeper or no socket stays down"){
	const LocalGuild g({.peers = 1, .control = "quorum_store"});
	gfs::GuildFile alone = g.file;
	gfs::PeerConfig p2 = g.file.peers[0];
	p2.name = "p2";
	p2.port = free_port();
	p2.reachable = false;
	alone.peers.push_back(p2);
	CHECK(gfs::start_peer(alone, g.machine("p2")).error().message.find("no member that relays answers") !=
	      std::string::npos);
	// with the one keeper it knows down, it cannot even read the member records
	gfs::GuildFile unreached = alone;
	unreached.peers[0].port = free_port();
	unreached.peers[1].keeper = false;
	CHECK(gfs::start_peer(unreached, g.machine("p2")).error().message.find("quorum_store: scan") !=
	      std::string::npos);
	// without a socket for the connection it reads the member records over
	if (const gfs::test::Faults faults; faults.fail_next(gfs::test::Syscall::socket, EMFILE)){
		CHECK_FALSE(gfs::start_peer(alone, g.machine("p2")).ok());
	}
}

TEST_CASE("local guild: with quorum_store, path records live on the keepers for every client"){
	LocalGuild g({.peers = 4, .control = "quorum_store"});
	{
		gfs::test::Whole a = g.client();
		REQUIRE(a.put(gfs::test::text("one"), "shared/doc", "archive").value() == 1);
	}
	// another client, with a state directory of its own, sees the file and writes over it
	gfs::test::Whole b = gfs::open_client(g.file, {.state = (g.dir.path() / "other").string()}).value();
	CHECK(b.get("shared/doc").value() == gfs::test::text("one"));
	REQUIRE(b.put(gfs::test::text("two"), "shared/doc", "archive").value() == 2);
	CHECK(b.ls("shared/").value().size() == 1);
	// a keeper down: a quorum of the other keepers still holds every record
	g.peers[0].reset();
	gfs::test::Whole a = g.client();
	CHECK(a.get("shared/doc").value() == gfs::test::text("two"));
	CHECK(a.history("shared/doc").value().size() == 2);
	CHECK(a.rm("shared/doc").value().deleted);
	CHECK_FALSE(b.get("shared/doc").ok());
	// deleted, but restorable while the retention lasts
	CHECK(b.restore("shared/doc").value() == 4);
	CHECK(a.get("shared/doc").value() == gfs::test::text("two"));
}

TEST_CASE("local guild: clients writing at once, to the same peers and one path, while one reads"){
	constexpr uint32_t WRITERS = 4;
	constexpr uint32_t FILES = 3;
	constexpr int READS = 5;
	const LocalGuild g({.peers = 6, .control = "quorum_store"});
	const gfs::Bytes before = gfs::test::pattern(2 * gfs::MiB, 200);
	const gfs::Bytes after = gfs::test::pattern(2 * gfs::MiB, 201);
	REQUIRE(g.client().put(before, "read/doc", "archive").ok());
	std::vector<gfs::test::Whole> clients;
	for (uint32_t i = 0; i <= WRITERS; ++i){
		const fs::path state = g.dir.path() / ("c" + std::to_string(i));
		clients.emplace_back(gfs::open_client(g.file, {.state = state.string()}).value());
	}
	// each file of its own content, so its units go to holders of their own
	const auto data = [](uint32_t w, uint32_t f){
		return gfs::test::pattern(gfs::MiB + uint64_t{w} * 4099 + uint64_t{f} * 131,
		                          static_cast<uint8_t>(w * 8 + f));
	};
	const auto path = [](uint32_t w, uint32_t f){
		return "w/" + std::to_string(w) + "/" + std::to_string(f);
	};
	std::atomic<uint32_t> written{0};
	std::atomic<int> whole{0};
	std::vector<std::thread> threads;
	for (uint32_t w = 0; w < WRITERS; ++w){
		threads.emplace_back([&, w]{
			for (uint32_t f = 0; f < FILES; ++f){
				written += clients[w].put(data(w, f), path(w, f), "archive").ok() ? 1 : 0;
			}
			written += clients[w].put(data(w, FILES), "one/path", "archive").ok() ? 1 : 0;
		});
	}
	// a reader during a rewrite gets the version before or the one after, whole
	threads.emplace_back([&]{
		for (int i = 0; i < READS; ++i){
			const gfs::Result<gfs::Bytes> got = clients[WRITERS].get("read/doc");
			whole += got.ok() && (got.value() == before || got.value() == after) ? 1 : 0;
		}
	});
	CHECK(g.client().put(after, "read/doc", "archive").ok());
	std::ranges::for_each(threads, [](std::thread &t) { t.join(); });
	CHECK(written == WRITERS * (FILES + 1));
	CHECK(whole == READS);
	gfs::test::Whole reader = g.client();
	for (uint32_t w = 0; w < WRITERS; ++w){
		for (uint32_t f = 0; f < FILES; ++f){
			CHECK(reader.get(path(w, f)).value() == data(w, f));
		}
	}
	const gfs::Bytes one = reader.get("one/path").value();
	bool one_of_them = false;
	for (uint32_t w = 0; w < WRITERS; ++w){
		one_of_them = one_of_them || one == data(w, FILES);
	}
	CHECK(one_of_them);
}

namespace{

constexpr uint32_t SHARED_THREADS = 8;
constexpr uint32_t SHARED_FILES = 3;

// each file of its own content, so its units go to holders of their own
gfs::Bytes shared_data(uint32_t t, uint32_t f){
	return gfs::test::pattern(64 * gfs::KiB + uint64_t{t} * 4099 + uint64_t{f} * 131,
	                          static_cast<uint8_t>(t * 8 + f));
}

std::string shared_path(uint32_t t, uint32_t f) { return "t/" + std::to_string(t) + "/" + std::to_string(f); }

// a listing during the writes: each file it lists is whole, at its first version
bool listed_right(gfs::test::Whole &c){
	const gfs::Result<std::vector<gfs::FileEntry>> listed = c.ls("t/");
	bool ok = listed.ok();
	for (const gfs::FileEntry &e : ok ? listed.value() : std::vector<gfs::FileEntry>{}){
		const auto t = static_cast<uint32_t>(e.path.at(2) - '0');
		const auto f = static_cast<uint32_t>(e.path.at(4) - '0');
		ok = ok && e.version == 1 && e.size == shared_data(t, f).size();
	}
	return ok;
}

// one thread's work on the shared client: paths of its own, written and read back, a file that
// thread 0 rewrites meanwhile, read whole, a listing from thread 1, then the path all share
// returns whether every result was right
bool share_turn(gfs::test::Whole &c, uint32_t t, const std::array<gfs::Bytes, 2> &doc){
	bool ok = t != 0 || c.put(doc[1], "read/doc", "archive").ok();
	for (uint32_t f = 0; f < SHARED_FILES; ++f){
		const gfs::Result<uint64_t> put = c.put(shared_data(t, f), shared_path(t, f), "archive");
		const gfs::Result<gfs::Bytes> got = c.get(shared_path(t, f));
		ok = ok && put.ok() && put.value() == 1 && got.ok() && got.value() == shared_data(t, f);
		const gfs::Result<gfs::Bytes> read = c.get("read/doc");
		ok = ok && read.ok() && (read.value() == doc[0] || read.value() == doc[1]);
		ok = ok && (t != 1 || listed_right(c));
	}
	return c.put(shared_data(t, SHARED_FILES), "one/path", "archive").ok() && ok;
}

// one Client shared by 8 threads; the puts of the one path are all kept, one of them current
void share_one_client(const LocalGuild &g){
	gfs::test::Whole c = g.client();
	const std::array<gfs::Bytes, 2> doc{gfs::test::pattern(gfs::MiB, 210), gfs::test::pattern(gfs::MiB, 211)};
	REQUIRE(c.put(doc[0], "read/doc", "archive").ok());
	std::atomic<uint32_t> good{0};
	std::vector<std::thread> threads;
	for (uint32_t t = 0; t < SHARED_THREADS; ++t){
		threads.emplace_back([&, t] { good += share_turn(c, t, doc) ? 1 : 0; });
	}
	std::ranges::for_each(threads, [](std::thread &t) { t.join(); });
	CHECK(good == SHARED_THREADS);
	CHECK(c.ls("t/").value().size() == SHARED_THREADS * SHARED_FILES);
	CHECK(c.get("read/doc").value() == doc[1]);
	CHECK(c.history("one/path").value().size() == SHARED_THREADS);
	const gfs::Bytes one = c.get("one/path").value();
	bool one_of_them = false;
	for (uint32_t t = 0; t < SHARED_THREADS; ++t){
		one_of_them = one_of_them || one == shared_data(t, SHARED_FILES);
	}
	CHECK(one_of_them);
}

}  // namespace

TEST_CASE("local guild: one client shared by 8 threads, under local_store and quorum_store"){
	share_one_client(LocalGuild({.peers = 3}));
	share_one_client(LocalGuild({.peers = 4, .control = "quorum_store"}));
}

TEST_CASE("local guild: quorum_store keepers in memory, and a record store that cannot open"){
	const LocalGuild g({.storage = "in_memory", .control = "quorum_store"});
	gfs::test::Whole c = g.client();
	REQUIRE(c.put(gfs::test::text("in memory"), "m", "archive").ok());
	CHECK(c.get("m").value() == gfs::test::text("in memory"));
	gfs::GuildFile blocked = g.file;
	std::ofstream(g.dir.path() / "a-file") << "x";
	gfs::Machine blocked_at = g.machine("p1");
	blocked_at.data = (g.dir.path() / "a-file").string();
	blocked.peers[0].port = 0;
	CHECK_FALSE(gfs::start_peer(blocked, blocked_at).ok());
	gfs::GuildFile diskless = g.file;  // its records in memory
	gfs::Machine diskless_at = g.machine("p1");
	diskless_at.data = "";
	diskless.peers[0].port = 0;
	CHECK(gfs::start_peer(diskless, diskless_at).ok());
	CHECK(c.restore("absent").error().message.find("no such file") != std::string::npos);
	// a keeper whose writer state is damaged does not start
	fs::create_directories(g.dir.path() / "broken");
	{
		auto broken = gfs::LocalStore::open(g.dir.path() / "broken" / "state");
		REQUIRE(broken.ok());
		REQUIRE(broken.value()->put(gfs::test::text("quorum/writer"), gfs::test::text("x"), {}).ok());
	}
	gfs::GuildFile damaged = g.file;
	damaged.config.storage = "local_disk";
	gfs::Machine damaged_at = g.machine("p1");
	damaged_at.data = (g.dir.path() / "broken").string();
	damaged.peers[0].port = 0;
	CHECK(gfs::start_peer(damaged, damaged_at).error().message.find("damaged") != std::string::npos);
	// a state directory whose writer id is damaged cannot write path records
	fs::create_directories(g.dir.path() / "damaged");
	{
		auto state = gfs::LocalStore::open(g.dir.path() / "damaged" / "records");
		REQUIRE(state.ok());
		REQUIRE(state.value()->put(gfs::test::text("quorum/writer"), gfs::test::text("x"), {}).ok());
	}
	CHECK(gfs::open_client(g.file, {.state = (g.dir.path() / "damaged").string()})
	          .error()
	          .message.find("damaged") != std::string::npos);
	gfs::GuildFile magic = g.file;
	magic.config.control = "magic";
	CHECK(gfs::open_client(magic, {.state = (g.dir.path() / "c4").string()}).error().message.find("magic") !=
	      std::string::npos);
}

TEST_CASE("local guild: a dead keeper's Critical units are rewritten after the delay, not before"){
	constexpr uint32_t DELAY_S = 4;
	LocalGuild g({.peers = 4, .regions = 4, .control = "quorum_store", .repair_delay_s = DELAY_S});
	gfs::test::Whole c = g.client();
	const gfs::Bytes data = gfs::test::pattern(100'000, 6);
	REQUIRE(c.put(data, "vault/key", "critical").ok());
	uint32_t victim = 0;
	uint32_t spare = 0;
	for (uint32_t n = 1; n <= 4; ++n){
		(g.units_on(n) > 0 ? victim : spare) = n;  // the last holder found, and the one peer without
	}
	REQUIRE(victim != 0);
	REQUIRE(spare != 0);
	const auto killed = std::chrono::steady_clock::now();
	g.peers[victim - 1].reset();
	std::chrono::milliseconds took{0};
	while (took < std::chrono::seconds(DELAY_S + 30)){
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		took =
			std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - killed);
		if (g.units_on(spare) > 0){
			break;
		}
	}
	MESSAGE("Critical repair took " << took.count() << " ms after the kill, delay " << DELAY_S << " s");
	CHECK(took >= std::chrono::seconds(DELAY_S));
	REQUIRE(g.units_on(spare) > 0);
	// no version was written: the spare is announced as the unit's holder, and a listing says so
	CHECK(c.history("vault/key").value().size() == 1);
	const gfs::PeerId took_over = gfs::peer_id(g.file, g.file.peers[spare - 1]);
	bool listed = false;
	for (int i = 0; i < 50 && !listed; ++i){
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		listed = c.ls("vault/").value()[0].holders.contains(took_over);
	}
	CHECK(listed);
	CHECK(c.get("vault/key").value() == data);
	// the spare saw it go: suspected at first, dead once DEAD_TIMEOUT has passed
	const gfs::PeerId gone = gfs::peer_id(g.file, g.file.peers[victim - 1]);
	std::string seen = g.peers[spare - 1]->liveness(gone);
	CHECK(seen != "alive");
	for (int i = 0; i < 100 && seen != "dead"; ++i){
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		seen = g.peers[spare - 1]->liveness(gone);
	}
	CHECK(seen == "dead");
}

TEST_CASE("local guild: a repair with nowhere to go is reported and leaves the file as it was"){
	LocalGuild g({.peers = 3, .control = "quorum_store", .repair_delay_s = 1, .scrub_s = 1});
	gfs::test::Whole c = g.client();
	const gfs::Bytes data = gfs::test::pattern(10'000, 8);
	REQUIRE(c.put(data, "notes.txt", "archive").ok());
	g.peers[2].reset();  // three units, now two keepers: no third place for the lost one
	// a scrub that cannot read its units directory is reported, and the peer keeps going; where
	// permission bits keep nobody out (Windows, root) there is no such scrub to wait for
	const fs::path units = g.dir.path() / "p1" / "units";
	if (gfs::test::permission_bits_apply()){
		fs::permissions(units, fs::perms::none);
		const std::string scrub = stderr_until(g.dir.path() / "scrub", ": scrub: ", std::chrono::seconds(20));
		CHECK(scrub.find(": scrub: ") != std::string::npos);
	}
	const std::string repair =
		stderr_until(g.dir.path() / "repair", ": repair notes.txt: ", std::chrono::seconds(20));
	fs::permissions(units, fs::perms::owner_all);
	CHECK(repair.find(": repair notes.txt: ") != std::string::npos);
	CHECK(c.history("notes.txt").value().size() == 1);
	CHECK(c.get("notes.txt").value() == data);
}

TEST_CASE("local guild: a unit damaged on disk is found by a scrub and its segment rewritten"){
	const LocalGuild g({.peers = 4, .regions = 4, .control = "quorum_store", .scrub_s = 1});
	gfs::test::Whole c = g.client();
	const gfs::Bytes data = gfs::test::pattern(100'000, 7);
	REQUIRE(c.put(data, "photos/cat.jpg", "archive").ok());
	fs::path unit;
	std::error_code ec;
	for (uint32_t n = 1; n <= 4 && unit.empty(); ++n){
		const fs::path units = g.dir.path() / ("p" + std::to_string(n)) / "units";
		for (auto it = fs::recursive_directory_iterator(units, ec); !ec && it != fs::end(it) && unit.empty();
		     it.increment(ec)){
			unit = it->is_regular_file() ? it->path() : fs::path{};
		}
	}
	REQUIRE_FALSE(unit.empty());
	const auto last_byte = [&unit]{
		std::ifstream f(unit, std::ios::binary);
		f.seekg(-1, std::ios::end);
		return f.get();
	};
	const int whole = last_byte();
	{
		std::fstream f(unit, std::ios::in | std::ios::out | std::ios::binary);
		f.seekp(-1, std::ios::end);
		f.put(static_cast<char>(whole ^ 1));  // the last byte of the unit, past its hash
	}
	// the holder stores its unit again in place: the file is whole again, and no version is written
	bool rewritten = false;
	for (int i = 0; i < 150 && !rewritten; ++i){
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		rewritten = last_byte() == whole;
	}
	REQUIRE(rewritten);
	CHECK(c.history("photos/cat.jpg").value().size() == 1);
	CHECK(c.get("photos/cat.jpg").value() == data);
	CHECK(c.ls("photos/").value()[0].health == "protected");
}

TEST_CASE("local guild: a revoked user's calls are refused, and what it wrote before stays"){
	LocalGuild g({.peers = 4, .non_keepers = 1, .control = "quorum_store"});
	g.file.users = {{.name = "alice", .approver = false, .key = {}}};
	const auto alice = [&]() -> gfs::test::Whole{
		return gfs::open_client(g.file, {.user = "alice", .state = (g.dir.path() / "alice").string()})
		    .value();
	};
	REQUIRE(alice().put(gfs::test::text("mine"), "a/doc", "archive").ok());
	gfs::test::Whole admin = g.client();
	CHECK(admin.get("a/doc").value() == gfs::test::text("mine"));
	gfs::test::Whole reader = gfs::open_client(g.file, {.state = (g.dir.path() / "reader").string()}).value();
	REQUIRE(reader.get("a/doc").ok());  // it read the revocations, none yet
	REQUIRE(admin.revoke("alice").ok());
	CHECK(admin.revoke("nobody").error().message.find("no peer or user named") != std::string::npos);
	// what alice signed before the revocation still counts: the file is not lost
	gfs::test::Whole fresh = gfs::open_client(g.file, {.state = (g.dir.path() / "fresh").string()}).value();
	CHECK(fresh.get("a/doc").value() == gfs::test::text("mine"));
	// peers read it within a repair scan (a second here), the non-keeper p4 too, then refuse alice's
	// sessions
	bool refused = false;
	for (int i = 0; i < 50 && !refused; ++i){
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		refused = !alice().status()[3].reachable;
	}
	CHECK(refused);
	CHECK_FALSE(alice().put(gfs::test::text("again"), "a/other", "swarm").ok());
	// revoked from the start, as a key that was never to be trusted, its versions go too
	// a client that opens now reads the revocation before its first file operation
	REQUIRE(admin.revoke("alice", 0).ok());
	gfs::test::Whole wary = gfs::open_client(g.file, {.state = (g.dir.path() / "wary").string()}).value();
	CHECK(wary.get("a/doc").error().message.find("none decodes") != std::string::npos);
	// a client open since reads them again once a repair scan passed
	bool distrusted = false;
	for (int i = 0; i < 50 && !distrusted; ++i){
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		distrusted = !reader.get("a/doc").ok();
	}
	CHECK(distrusted);
	REQUIRE(admin.revoke("p4").ok());  // a peer, by its name
	CHECK(admin.status()[3].revoked);
	CHECK_FALSE(admin.status()[0].revoked);
	// with every keeper gone, the non-keeper cannot read the revocations, says so, and keeps going
	for (size_t i = 0; i < 3; ++i){
		g.peers[i].reset();
	}
	const std::string said =
		stderr_until(g.dir.path() / "stderr", ": revocations: ", std::chrono::seconds(20));
	CHECK(said.find(": revocations: ") != std::string::npos);
	CHECK(admin.status()[3].reachable);
	// with every peer stopped, a client opens on the revocations it kept, and each operation that
	// needs the keepers says it could not reach them
	g.peers.clear();
	gfs::test::Whole late = gfs::open_client(g.file, {.state = (g.dir.path() / "late").string()}).value();
	CHECK(late.get("a/doc").error().message.find("keepers needed answered") != std::string::npos);
	CHECK_FALSE(late.put(gfs::test::text("x"), "b", "archive").ok());
	CHECK_FALSE(late.ls("").ok());
	CHECK(admin.revoke("alice").error().message.find("revoke alice: ") != std::string::npos);
}

TEST_CASE("local guild: a keeper revoked from a time ahead is emptied while it still serves"){
	// a repair delay no test waits for: only the revocation makes these units due
	LocalGuild g({.peers = 4, .regions = 4, .control = "quorum_store", .repair_delay_s = 3600});
	gfs::test::Whole c = g.client();
	const gfs::Bytes data = gfs::test::pattern(100'000, 8);
	REQUIRE(c.put(data, "vault/key", "critical").ok());
	uint32_t leaving = 0;
	uint32_t spare = 0;
	for (uint32_t n = 1; n <= 4; ++n){
		(g.units_on(n) > 0 ? leaving : spare) = n;  // the last holder found, and the one peer without
	}
	REQUIRE(leaving != 0);
	REQUIRE(spare != 0);
	const std::string name = g.file.peers[leaving - 1].name;
	const gfs::PeerId id = gfs::peer_id(g.file, g.file.peers[leaving - 1]);
	REQUIRE(c.revoke(name, gfs::wall_us() + 3'600'000'000).ok());
	bool moved = false;
	for (int i = 0; i < 150 && !moved; ++i){
		std::this_thread::sleep_for(std::chrono::milliseconds(200));
		moved = !c.ls("vault/").value()[0].holders.contains(id);
	}
	REQUIRE(moved);
	CHECK(g.units_on(spare) > 0);
	CHECK(c.get("vault/key").value() == data);
	// until its time the keeper is a member like any other, and no new unit goes to it
	CHECK(c.status()[leaving - 1].reachable);
	REQUIRE(c.put(data, "vault/next", "critical").ok());
	CHECK_FALSE(c.ls("vault/next").value()[0].holders.contains(id));
}

TEST_CASE("local guild: a Critical file is deleted once two approvers agree"){
	LocalGuild g({.peers = 3, .regions = 3, .control = "quorum_store"});
	g.file.users = {{.name = "alice", .approver = true, .key = {}},
	                {.name = "bob", .approver = true, .key = {}},
	                {.name = "carol", .approver = false, .key = {}}};
	// peers admit users by their certificate chains, so they need not know the list
	const auto as = [&](const std::string &user) -> gfs::test::Whole{
		return gfs::open_client(g.file, {.user = user, .state = (g.dir.path() / user).string()}).value();
	};
	REQUIRE(as("alice").put(gfs::test::text("secret"), "vault/k", "critical").ok());
	CHECK(as("carol").rm("vault/k").error().message.find("only an approver") != std::string::npos);
	const gfs::Deletion first = as("alice").rm("vault/k").value();
	CHECK_FALSE(first.deleted);
	CHECK(first.approvals == 1);
	CHECK(first.required == 2);
	CHECK(as("carol").get("vault/k").value() == gfs::test::text("secret"));
	CHECK(as("bob").rm("vault/k").value().deleted);
	CHECK_FALSE(as("carol").get("vault/k").ok());
	CHECK(gfs::open_client(g.file, {.user = "mallory", .state = (g.dir.path() / "x").string()})
	          .error()
	          .message.find("no user named") != std::string::npos);
}

TEST_CASE("local guild: a keeper that cannot reach a quorum tells what its scans could not do"){
	// with the static book alone, which reads and announces no member records
	LocalGuild g({.peers = 3, .control = "quorum_store", .discovery = "static_address_book"});
	{
		gfs::test::Whole c = g.client();
		REQUIRE(c.put(gfs::test::text("x"), "doc", "archive").ok());
	}
	g.peers[1].reset();
	g.peers[2].reset();
	// scans run every second here; the one keeper left cannot list every path, so it purges nothing
	// and says so, and a get answered by one keeper still reads, so revocations are read
	const std::string said =
		stderr_until(g.dir.path() / "stderr", "no purge this round", std::chrono::seconds(20));
	CAPTURE(said);
	CHECK(said.find(": no purge this round: too few keepers answered to list every path") !=
	      std::string::npos);
}

TEST_CASE("local guild: a retention later, the first keeper frees what a deletion and an overwrite left"){
	LocalGuild g({.peers = 3, .control = "quorum_store"});
	const auto units = [&g] { return g.units_on(1) + g.units_on(2) + g.units_on(3); };
	{
		gfs::test::Whole c = g.client();
		REQUIRE(c.put(gfs::test::text("first"), "log", "archive").ok());
		REQUIRE(c.put(gfs::test::text("second"), "log", "archive").ok());
		REQUIRE(c.put(gfs::test::text("x"), "gone", "archive").ok());
		REQUIRE(c.rm("gone").value().deleted);
	}
	// scans run every second here: the first keeper notes when it first saw each version, and frees
	// nothing while their retention lasts
	std::this_thread::sleep_for(std::chrono::seconds(3));
	CHECK(units() == 9);
	// the same peers a retention later, by their own clocks
	g.peers.clear();
	gfs::GuildFile later = g.file;
	later.config.clock = []{
		return gfs::wall_us() + gfs::to_us(gfs::TOMBSTONE_RETENTION_ARCHIVE + std::chrono::hours(1));
	};
	for (const gfs::PeerConfig &p : later.peers){
		g.peers.push_back(gfs::start_peer(later, g.machine(p.name)).value());
	}
	const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
	while (units() > 3 && std::chrono::steady_clock::now() < until){
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	CHECK(units() == 3);  // what "log" holds now
	CHECK(g.client().get("log").value() == gfs::test::text("second"));
}

TEST_CASE("local guild: a keeper whose member record is refused says so at each scan"){
	LocalGuild g({.peers = 3, .control = "quorum_store"});
	g.peers[1].reset();
	g.peers[2].reset();
	// scans run every second here, and Windows takes about 2 s for each refused connect
	const std::string said = stderr_until(g.dir.path() / "stderr", ": announce: ", std::chrono::seconds(20));
	CHECK(said.find(": announce: ") != std::string::npos);
}

TEST_CASE("local guild: with a root key, members prove keys of their own, and nobody else gets in"){
	LocalGuild g({.peers = 3, .control = "quorum_store", .keyed = true});
	const std::string root = g.identity("root");
	const gfs::PeerId alice_key = gfs::invite_member(root, g.identity("alice"), "user").value();
	g.file.users = {{.name = "alice", .approver = false, .key = alice_key}};
	const auto open_as = [&](const std::string &who, const std::string &user = {}){
		return gfs::open_client(g.file, {.user = user,
		                                 .identity = who.empty() ? "" : g.identity(who),
		                                 .state = (g.dir.path() / ("state-" + who)).string()});
	};
	gfs::test::Whole alice = open_as("alice").value();
	REQUIRE(alice.put(gfs::test::text("mine"), "doc", "archive").ok());
	CHECK(alice.get("doc").value() == gfs::test::text("mine"));
	// no identity, --as, or a key the guild does not list: no client
	CHECK(open_as("").error().message.find("needs --identity FILE") != std::string::npos);
	CHECK(open_as("alice", "alice").error().message.find("not --as") != std::string::npos);
	REQUIRE(gfs::invite_member(root, g.identity("stranger"), "user").ok());
	CHECK(open_as("stranger").error().message.find("no member") != std::string::npos);
	// a renewal keeps the member's key
	CHECK(gfs::invite_member(root, g.identity("alice"), "user").value() == alice_key);
	// only a founder revokes: by name, or by key, a member's that guild.toml no longer lists
	CHECK(alice.revoke("alice").error().message.find("only a founder") != std::string::npos);
	gfs::test::Whole admin = open_as("root").value();
	REQUIRE(admin.revoke("alice").ok());
	const gfs::PeerId stranger = gfs::invite_member(root, g.identity("gone"), "user").value();
	REQUIRE(admin.revoke(gfs::hex_of(stranger)).ok());
	CHECK(admin.revoke("nobody").error().message.find("no key of 64 hex digits") != std::string::npos);
	// the root's own certificate ends every chain: it cannot be revoked
	CHECK(admin.revoke(gfs::hex_of(g.file.config.root.value_or(gfs::PeerId{})))
	          .error()
	          .message.find("cannot be revoked") != std::string::npos);
	// a peer needs its own identity file
	gfs::GuildFile other = g.file;
	other.peers[0].port = 0;
	gfs::Machine other_at = g.machine("p1");
	other_at.data = (g.dir.path() / "other").string();
	other_at.peer_identity = "";
	CHECK(gfs::start_peer(other, other_at).error().message.find("needs --identity") != std::string::npos);
	other_at.peer_identity = g.identity("p2");
	CHECK(gfs::start_peer(other, other_at).error().message.find("not the one") != std::string::npos);
	other_at.peer_identity = g.identity("p1");
	// a member whose certificate its guild would refuse (here expired, by a clock 100 days ahead) is
	// told so at start, peer or client, not at its first call
	gfs::GuildFile later = other;
	later.config.clock = []{
		return gfs::wall_us() +
		       static_cast<uint64_t>(std::chrono::microseconds(std::chrono::hours(100 * 24)).count());
	};
	CHECK(gfs::start_peer(later, other_at).error().message.find("renew it") != std::string::npos);
	CHECK(
		gfs::open_client(later, {.identity = g.identity("alice"), .state = (g.dir.path() / "later").string()})
			.error()
			.message.find("own certificate is refused") != std::string::npos);
	// a root is made once, inviting takes the root's identity and never invites the root
	CHECK(gfs::init_root(root).error().message.find("exists") != std::string::npos);
	const fs::path locked = g.dir.path() / "locked";
	fs::create_directories(locked);
	fs::permissions(locked, fs::perms::none);
	if (gfs::test::permission_bits_apply()){
		CHECK_FALSE(gfs::init_root((locked / "r.id").string()).ok());  // cannot even tell
		// an invitation to a file it cannot even see is refused, not written over with a new key
		CHECK(gfs::invite_member(root, (locked / "m.id").string(), "user")
		          .error()
		          .message.find("cannot open") != std::string::npos);
	}
	fs::permissions(locked, fs::perms::owner_all);
	CHECK(gfs::invite_member(g.identity("alice"), g.identity("z"), "user")
	          .error()
	          .message.find("no right to invite") != std::string::npos);
	CHECK(gfs::invite_member(root, root, "user").error().message.find("their own key") != std::string::npos);
	CHECK(gfs::invite_member(root, g.identity("relay"), "peer").ok());
	// a keeper whose record store cannot be opened does not start
	other_at.data = (g.dir.path() / "broken").string();
	fs::create_directories(g.dir.path() / "broken" / "records");
	CHECK_FALSE(gfs::start_peer(other, other_at).ok());
	// seed guilds take no identity, init and invite report what they cannot do
	gfs::GuildFile seeded = g.file;
	seeded.config.root.reset();
	CHECK(gfs::open_client(seeded, {.identity = g.identity("alice"), .state = (g.dir.path() / "s").string()})
	          .error()
	          .message.find("names a root") != std::string::npos);
	CHECK_FALSE(gfs::init_root((g.dir.path() / "none" / "r.id").string()).ok());
	CHECK_FALSE(gfs::invite_member(g.identity("absent"), g.identity("x"), "user").ok());
	CHECK(gfs::invite_member(root, g.identity("y"), "admin").error().message.find("none of") !=
	      std::string::npos);
	// a missing identity file, or a damaged one to renew, is an error, not a new key
	CHECK_FALSE(open_as("missing").ok());
	fs::copy_file(g.identity("p2"), g.identity("longer"));
	std::ofstream(g.identity("longer"), std::ios::app) << "x";
	CHECK(open_as("longer").error().message.find("not an identity file") != std::string::npos);
	std::ofstream(g.identity("damaged")) << "x";
	CHECK_FALSE(gfs::invite_member(root, g.identity("damaged"), "user").ok());
}
