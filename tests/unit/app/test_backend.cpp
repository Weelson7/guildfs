// the backend and its local interface: a one-peer guild on loopback, whose backends are driven
// through their sockets as the guildfs command, the TUI or the Spark connector would
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "backend.hpp"
#include "file/api.hpp"
#include "local.hpp"
#include "support/faults.hpp"
#include "support/fixtures.hpp"
#include "support/os.hpp"
#include "support/scratch_dir.hpp"

namespace fs = std::filesystem;
namespace local = gfs::local;
namespace net = gfs::net;
using local::header;

namespace{

net::Deadline soon() { return std::chrono::steady_clock::now() + std::chrono::seconds(30); }

std::string text_of(const gfs::Bytes &b){
	return {static_cast<const char *>(static_cast<const void *>(b.data())), b.size()};
}

uint16_t port_in(const fs::path &state){
	const auto text = gfs::read_file(state / "backend.port");
	return text.ok() ? static_cast<uint16_t>(std::stoi("0" + text_of(text.value()))) : 0;
}

uint16_t free_port(){
	const net::Socket l = net::listen("127.0.0.1", 0).value();
	const uint16_t port = net::local_port(l);
	net::close(l);
	return port;
}

// a backend running on a thread of its own until it stops or is destroyed
class Running{
public:
	Running(const gfs::GuildFile &file, const gfs::Machine &machine)
		: thread_([this, file, machine]{
			  result_ = gfs::run_backend(file, machine, [this] { return stop_.load(); });
			  done_ = true;
		  }){
		for (int i = 0; i < 500 && !done_ && !answers(machine.state); ++i){
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
	}
	Running(const Running &) = delete;
	Running &operator=(const Running &) = delete;
	Running(Running &&) = delete;
	Running &operator=(Running &&) = delete;
	~Running() { (void)join(); }

	// waits until it stopped, returns whether it had started
	bool join(){
		stop_ = true;
		if (thread_.joinable()){
			thread_.join();
		}
		return result_.ok();
	}

private:
	// whether something listens on the port the state directory's port file names
	static bool answers(const fs::path &state){
		const auto sock = net::connect("127.0.0.1", port_in(state), soon());
		if (sock.ok()){
			net::close(sock.value());
		}
		return sock.ok();
	}

	std::atomic<bool> stop_ = false;
	std::atomic<bool> done_ = false;
	gfs::Result<void> result_;
	std::thread thread_;  // last
};

std::string guild_toml(const std::string &extra = ""){
	return "[[peer]]\nname = \"p1\"\nhost = \"127.0.0.1\"\nport = " + std::to_string(free_port()) +
	       "\ncapacity = " + std::to_string(4 * gfs::SEGMENT_SIZE) + "\nkeeper = true\n" + extra +
	       "[[user]]\nname = \"alice\"\n";
}

const char *const INI =
	"[modules]\nredundancy = replication\ncontrol = local_store\ndiscovery = "
	"static_address_book\n[redundancy]\n"
	"swarm_replicas = 1\narchive_replicas = 1\ncritical_replicas = 1\n";

// a one-peer guild, whose peer runs in the backend of state "node" with its client
struct Guild{
	explicit Guild(const char *ini = INI, const std::string &extra = "")
		: file(gfs::parse_guild_file(guild_toml(extra), gfs::parse_setup(ini).value().config).value()) {}

	[[nodiscard]] gfs::Machine machine(const std::string &state, const std::string &peer = "") const{
		return {.peer = peer,
		        .data = peer.empty() ? "" : (dir.path() / peer).string(),
		        .state = (dir.path() / state).string()};
	}
	[[nodiscard]] std::unique_ptr<Running> start(const std::string &state,
	                                             const std::string &peer = "") const{
		return std::make_unique<Running>(file, machine(state, peer));
	}
	[[nodiscard]] std::string error(const gfs::Machine &m) const{
		const auto ran = gfs::run_backend(file, m, [] { return true; });
		return ran.ok() ? "" : ran.error().message;
	}

	gfs::test::ScratchDir dir;
	gfs::GuildFile file;
};

// what an answer holds: its last frame, the items before it and the data they carried
struct Answer{
	local::Header last;
	std::vector<local::Header> items;
	gfs::Bytes data;
	size_t largest = 0;  // data in one frame

	[[nodiscard]] std::string operator[](const std::string &key) const { return local::field(last, key); }
	[[nodiscard]] bool ok() const { return local::field(last, "ok") == "true"; }
	[[nodiscard]] bool closed() const { return last.empty(); }
};

// a client of the backend whose state directory is `state`
class Conn{
public:
	explicit Conn(const fs::path &state)
		: socket_(net::connect("127.0.0.1", port_in(state), soon()).value()),
		  token_(text_of(gfs::read_file(state / "backend.token").value())) {}
	Conn(const Conn &) = delete;
	Conn &operator=(const Conn &) = delete;
	Conn(Conn &&) = delete;
	Conn &operator=(Conn &&) = delete;
	~Conn() { net::close(socket_); }

	[[nodiscard]] Answer call(const std::string &request) const{
		(void)local::write_frame(socket_, request);
		return reply();
	}
	[[nodiscard]] Answer reply() const{
		Answer a;
		for (auto frame = local::read_frame(socket_, soon()); frame.ok();
		     frame = local::read_frame(socket_, soon())){
			if (!frame.value().header.contains("item")){
				a.last = frame.value().header;
				return a;
			}
			a.items.push_back(frame.value().header);
			a.data.insert(a.data.end(), frame.value().bytes.begin(), frame.value().bytes.end());
			a.largest = std::max(a.largest, frame.value().bytes.size());
		}
		return a;
	}
	[[nodiscard]] Answer hello(const std::string &token = "", uint64_t version = local::VERSION) const{
		return call(header("op", "hello", "token", token.empty() ? token_ : token, "version", version));
	}
	void send(const gfs::Bytes &bytes, size_t chunk = local::MAX_CHUNK) const{
		for (size_t at = 0; at < bytes.size(); at += chunk){
			const gfs::ByteView part = gfs::ByteView(bytes).subspan(at, std::min(chunk, bytes.size() - at));
			(void)local::write_frame(socket_, header("item", "data", "bytes", part.size()), part);
		}
	}
	void start_put(const std::string &path, uint64_t size, const std::string &storage_class = "swarm") const{
		(void)local::write_frame(socket_,
		                         header("op", "put", "path", path, "class", storage_class, "size", size));
	}
	[[nodiscard]] Answer put(const std::string &path, const gfs::Bytes &bytes,
	                         size_t chunk = local::MAX_CHUNK,
	                         const std::string &storage_class = "swarm") const{
		start_put(path, bytes.size(), storage_class);
		send(bytes, chunk);
		return reply();
	}

	net::Socket socket_;
	std::string token_;
};

}  // namespace

TEST_CASE("backend: every operation of the command, with files in chunks both ways"){
	const Guild g;
	const auto node = g.start("node", "p1");
	const Conn c(g.dir.path() / "node");
	const Answer hello = c.hello();
	CHECK(hello.ok());
	CHECK(hello["peer"] == "p1");
	CHECK(hello["client"] == "true");
	const gfs::Bytes data = gfs::test::pattern(3 * gfs::MiB + 5, 1);
	CHECK(c.put("docs/a", data, size_t{1000} * 1000)["version"] == "1");
	const Answer whole = c.call(header("op", "read", "path", "docs/a"));
	CHECK(whole["size"] == "3145733");
	CHECK(whole.data == data);
	CHECK(whole.largest == local::MAX_CHUNK);
	const Answer part =
		c.call(header("op", "read", "path", "docs/a", "offset", gfs::MiB, "length", uint64_t{10}));
	CHECK(part["file_size"] == "3145733");
	CHECK(part["complete"] == "true");
	CHECK(part["versions"] == "1");
	CHECK(part.data == gfs::Bytes(data.begin() + gfs::MiB, data.begin() + gfs::MiB + 10));
	const Answer opened = c.call(header("op", "open", "path", "docs/a"));
	CHECK((opened["size"] == "0" && opened["file_size"] == "3145733" && opened.data.empty()));
	const Answer listed = c.call(header("op", "ls", "prefix", "docs/"));
	REQUIRE(listed.items.size() == 1);
	CHECK(local::field(listed.items[0], "path") == "docs/a");
	CHECK(local::field(listed.items[0], "health") == "swarm");
	CHECK(local::field(c.call(header("op", "history", "path", "docs/a")).items.at(0), "size") == "3145733");
	CHECK(c.call(header("op", "snapshot", "name", "s", "prefix", "docs/"))["files"] == "1");
	const Answer removed = c.call(header("op", "rm", "path", "docs/a"));
	CHECK((removed["version"] == "2" && removed["deleted"] == "true" && removed["required"] == "0"));
	CHECK(c.call(header("op", "restore", "path", "docs/a"))["version"] == "3");
	CHECK(c.call(header("op", "restore_snapshot", "name", "s")).ok());
	const Answer snapshots = c.call(header("op", "snapshots"));
	REQUIRE(snapshots.items.size() == 1);
	CHECK((local::field(snapshots.items[0], "name") == "s" &&
	       local::field(snapshots.items[0], "files") == "1"));
	CHECK(c.call(header("op", "drop_snapshot", "name", "s")).ok());
	// a dropped snapshot is listed no more
	CHECK(c.call(header("op", "snapshots")).items.empty());
	CHECK(c.call(header("op", "cache", "path", "docs/a", "peer", "p1"))["segments"] == "1");
	CHECK(c.call(header("op", "revoke", "name", "p1"))["code"] == "failed");
	// a time that is no number is said so, not taken for now
	CHECK(c.call(header("op", "revoke", "name", "p1", "at_us", "soon"))["error"] ==
	      "revoke: at_us is no time in microseconds");
	const Answer status = c.call(header("op", "status"));
	REQUIRE(status.items.size() == 1);
	CHECK(local::field(status.items[0], "reachable") == "true");
	CHECK(local::field(status.items[0], "revoked") == "false");
	const Answer graph = c.call(header("op", "graph", "prefix", "docs/"));
	std::vector<std::string> kinds;
	kinds.reserve(graph.items.size());
	for (const local::Header &item : graph.items){
		kinds.push_back(local::field(item, "item") + ":" + local::field(item, "kind"));
	}
	CHECK(kinds == std::vector<std::string>{"vertex:root", "vertex:peer", "edge:delegates", "vertex:user",
	                                        "edge:delegates", "vertex:file", "edge:holds"});
	CHECK(local::field(graph.items.back(), "to") == local::field(graph.items[1], "id"));
	CHECK(local::field(graph.items[5], "storage_class") == "swarm");
	// what this machine measured: its own peer's liveness, the path and the router's samples
	CHECK(local::field(graph.items[1], "liveness") == "alive");
	CHECK(local::field(graph.items[1], "path") == "direct");
	CHECK_FALSE(graph.items[1].contains("via"));
	CHECK(graph.items[1].contains("delay_us"));
	CHECK(local::field(graph.items.back(), "held_bytes") == "3145733");
	// a block per segment, end to end, each with the keys of its holders
	const Answer blocks = c.call(header("op", "blocks", "path", "docs/a"));
	REQUIRE_FALSE(blocks.items.empty());
	uint64_t next = 0;
	for (const local::Header &b : blocks.items){
		CHECK(std::stoull(local::field(b, "offset")) == next);
		next += std::stoull(local::field(b, "length"));
		CHECK(local::field(b, "holders") == local::field(graph.items[1], "id"));
	}
	CHECK(next == 3145733);
	CHECK(c.call(header("op", "blocks", "path", "docs"))["error"] == "no such file");
	CHECK(local::field(status.items[0], "path") == "direct");
	CHECK(c.call(header("op", "graph")).items.size() == 5);
	CHECK(local::field(c.call(header("op", "ls", "prefix", "docs/")).items.at(0), "holders") == "1");
	const Answer setup = c.call(header("op", "setup"));
	REQUIRE(setup.items.size() == gfs::MODULES.size());
	CHECK(local::field(setup.items[0], "name") == "placement");
	CHECK(local::field(setup.items[0], "implementation") == "gcrush");
	CHECK((setup["archive_replicas"] == "1" && setup["erasure_data"] == "4"));
	CHECK(setup["data"] == (g.dir.path() / "p1").string());
	// the identity commands, which need no client
	const std::string root = (g.dir.path() / "root.id").string();
	CHECK(c.call(header("op", "init", "file", root))["key"].size() == 64);
	CHECK(c.call(header("op", "invite", "file", (g.dir.path() / "bob.id").string(), "root", root, "role",
	                    "user"))["key"]
	          .size() == 64);
	CHECK(c.call(header("op", "init", "file", root))["error"].find("exists") != std::string::npos);
	// what it does not know
	CHECK(c.call(header("op", "format"))["error"] == "unknown operation 'format'");
	CHECK(c.call(header("path", "x"))["code"] == "unknown");
	CHECK(c.call(header("op", "read", "path", "docs/a", "offset", "x", "length", "2")).data.size() ==
	      2);  // what is no whole number counts as absent
	CHECK(c.call(header("op", "read", "path", "absent"))["error"].find("no such file") != std::string::npos);
	// a file larger than a segment, in chunks that do not divide it
	const gfs::Bytes large = gfs::test::pattern(gfs::SEGMENT_SIZE + 4097, 2);
	CHECK(c.put("large", large, 999'999)["version"] == "1");
	CHECK(c.call(header("op", "read", "path", "large")).data == large);
	// renamed with no byte moved, then read under its new path only
	CHECK(c.call(header("op", "rename", "from", "large", "to", "moved/large"))["version"] == "1");
	CHECK(c.call(header("op", "read", "path", "moved/large")).data == large);
	CHECK(c.call(header("op", "rename", "from", "large", "to", "x"))["error"].find("rename large: ") !=
	      std::string::npos);
}

TEST_CASE("backend: a bad token, version, first frame or framing ends the connection"){
	const Guild g;
	const auto node = g.start("node", "p1");
	const fs::path state = g.dir.path() / "node";
	for (const auto &first : std::vector<std::function<Answer(const Conn &)>>{
			 [](const Conn &c) { return c.hello(std::string(64, '0')); },
			 [](const Conn &c) { return c.hello(c.token_ + "0"); },
			 [](const Conn &c) { return c.hello("", 2); },
			 [](const Conn &c) { return c.call(header("op", "ls")); },
			 [](const Conn &c) { return c.call("not a header"); }}){
		const Conn c(state);
		const Answer refused = first(c);
		CHECK(refused["code"] == "refused");
		CHECK(c.reply().closed());
	}
	const Conn c(state);
	REQUIRE(c.hello().ok());
	const std::string zero(4, '\0');
	REQUIRE(net::send(c.socket_, std::as_bytes(std::span(zero))).ok());
	CHECK(c.reply()["code"] == "frame");
	CHECK(c.reply().closed());
}

TEST_CASE("backend: a put's data frames must add up to its size, else the connection ends"){
	const Guild g;
	const auto node = g.start("node", "p1");
	const fs::path state = g.dir.path() / "node";
	const gfs::Bytes ten = gfs::test::pattern(10);
	{  // an unknown class: the data is read and dropped, and the connection goes on
		const Conn c(state);
		REQUIRE(c.hello().ok());
		CHECK(c.put("x", ten, 3, "gold")["error"] == "unknown storage class 'gold'");
		CHECK(c.call(header("op", "ls")).ok());
	}
	for (const std::string &wrong : {header("op", "ls"), header("item", "data", "bytes", "0")}){
		const Conn c(state);
		REQUIRE(c.hello().ok());
		c.start_put("x", 10);
		REQUIRE(local::write_frame(c.socket_, wrong).ok());
		CHECK(c.reply()["error"].find("a put takes data frames of 1 to 10 bytes") != std::string::npos);
		CHECK(c.reply().closed());
	}
	const Conn c(state);
	REQUIRE(c.hello().ok());
	c.start_put("x", 5);
	c.send(ten);
	CHECK(c.reply()["error"].find("1 to 5 bytes") != std::string::npos);
	const Conn after(state);
	REQUIRE(after.hello().ok());
	CHECK(after.call(header("op", "ls")).items.empty());
}

TEST_CASE("backend: a client that leaves mid transfer fails only its own request"){
	const Guild g;
	const auto node = g.start("node", "p1");
	const fs::path state = g.dir.path() / "node";
	{
		const Conn c(state);
		REQUIRE(c.hello().ok());
		c.start_put("half", 2'000'000);
		c.send(gfs::test::pattern(gfs::MiB));
	}
	const gfs::Bytes large = gfs::test::pattern(8 * gfs::MiB, 3);
	{
		const Conn c(state);
		REQUIRE(c.hello().ok());
		REQUIRE(c.put("large", large).ok());
		(void)local::write_frame(c.socket_, header("op", "read", "path", "large"));
	}  // gone before reading anything
	const Conn c(state);
	REQUIRE(c.hello().ok());
	CHECK(c.call(header("op", "ls")).items.size() == 1);
	CHECK(c.call(header("op", "read", "path", "large")).data == large);
}

TEST_CASE("backend: clients run at once; a silent one blocks nobody, status waits for no transfer"){
	const Guild g;
	const auto node = g.start("node", "p1");
	const fs::path state = g.dir.path() / "node";
	const Conn silent(state);  // connected, says nothing
	const Conn slow(state);
	REQUIRE(slow.hello().ok());
	const gfs::Bytes data = gfs::test::pattern(2 * gfs::MiB, 4);
	slow.start_put("slow", data.size());
	slow.send(gfs::Bytes(data.begin(), data.begin() + gfs::MiB));
	{
		const Conn quick(state);
		REQUIRE(quick.hello().ok());
		CHECK(quick.call(header("op", "status")).ok());  // while the put holds the client
		CHECK(quick.call(header("op", "graph")).ok());   // as long as it lists no file
	}
	std::vector<std::thread> writers;
	std::vector<Answer> answers(2);
	for (size_t i = 0; i < answers.size(); ++i){
		writers.emplace_back([&, i]{
			const Conn c(state);
			(void)c.hello();
			answers[i] =
				c.put("w" + std::to_string(i), gfs::test::pattern(gfs::MiB, static_cast<uint8_t>(i)));
		});
	}
	slow.send(gfs::Bytes(data.begin() + gfs::MiB, data.end()));
	CHECK(slow.reply()["version"] == "1");
	for (std::thread &t : writers){
		t.join();
	}
	CHECK((answers[0].ok() && answers[1].ok()));
	// past MAX_CONNECTIONS, a connection is closed at once
	std::vector<std::unique_ptr<Conn>> many;
	for (size_t i = 0; i + 1 < gfs::MAX_CONNECTIONS; ++i){  // with `slow`, and `silent` if open
		many.push_back(std::make_unique<Conn>(state));
	}
	const Conn one_more(state);
	CHECK(one_more.reply().closed());
}

TEST_CASE("backend: a put waiting for its data holds up no read, listing or put of another"){
	const Guild g;
	const auto node = g.start("node", "p1");
	const fs::path state = g.dir.path() / "node";
	const Conn quick(state);
	REQUIRE(quick.hello().ok());
	const gfs::Bytes done = gfs::test::pattern(gfs::MiB, 5);
	REQUIRE(quick.put("done", done).ok());
	const Conn slow(state);
	REQUIRE(slow.hello().ok());
	const gfs::Bytes data = gfs::test::pattern(2 * gfs::MiB, 6);
	slow.start_put("slow", data.size());
	slow.send(gfs::Bytes(data.begin(), data.begin() + gfs::MiB));
	const auto start = std::chrono::steady_clock::now();
	CHECK(quick.call(header("op", "read", "path", "done")).data == done);
	CHECK(quick.call(header("op", "ls")).items.size() == 1);
	CHECK(quick.put("other", gfs::test::pattern(gfs::MiB, 7))["version"] == "1");
	CHECK(std::chrono::steady_clock::now() - start < local::IO_TIMEOUT);  // never waited for `slow`
	slow.send(gfs::Bytes(data.begin() + gfs::MiB, data.end()));
	CHECK(slow.reply()["version"] == "1");
	CHECK(quick.call(header("op", "read", "path", "slow")).data == data);
}

TEST_CASE("backend: stop ends transfers in flight, removes its files and frees the state"){
	const Guild g;
	const auto node = g.start("node", "p1");
	const fs::path state = g.dir.path() / "client";
	fs::create_directories(state);
	const auto write = [&state](const char *name, const char *text){
		return gfs::replace_file(state / name, std::array{gfs::ByteView(gfs::test::text(text))}).ok();
	};
	REQUIRE((write("backend.port", "1\n") && write("backend.token", "stale")));
	auto backend = g.start("client");  // a client only, over stale files a crash left
	CHECK(port_in(state) != 1);
	CHECK(text_of(gfs::read_file(state / "backend.token").value()).size() == 64);
	CHECK(gfs::test::owner_only(state / "backend.token"));
	CHECK(g.error(g.machine("client")).find("another backend's") != std::string::npos);
	const Conn putting(state);
	REQUIRE(putting.hello()["client"] == "true");
	putting.start_put("big", 4'000'000);
	putting.send(gfs::test::pattern(gfs::MiB));
	{
		const Conn stopper(state);
		REQUIRE(stopper.hello().ok());
		CHECK(stopper.call(header("op", "stop")).last == local::parse_header(header("ok", true)).value());
	}
	CHECK(backend->join());  // it stops by itself
	CHECK(putting.reply().closed());
	CHECK_FALSE(fs::exists(state / "backend.port"));
	CHECK_FALSE(fs::exists(state / "backend.token"));
	const auto again = g.start("client");
	const Conn c(state);
	REQUIRE(c.hello().ok());
	CHECK(c.call(header("op", "ls")).items.empty());
}

TEST_CASE("backend: what keeps it from starting is an error"){
	const Guild g;
	CHECK(g.error({.state = ""}).find("needs a state directory") != std::string::npos);
	CHECK(g.error(g.machine("a", "nobody")).find("no peer named") != std::string::npos);
	gfs::Machine mallory = g.machine("b");
	mallory.user = "mallory";
	CHECK(g.error(mallory).find("no user named") != std::string::npos);
	for (const char *taken : {"backend.token", "backend.port"}){
		CAPTURE(taken);
		fs::create_directories(g.dir.path() / taken / taken / "inside");
		CHECK_FALSE(g.error(g.machine(taken)).empty());
	}
	REQUIRE(gfs::replace_file(g.dir.path() / "file", std::array{gfs::ByteView(gfs::test::text("x"))}).ok());
	CHECK(g.error(g.machine("file/state")).find("or unusable") != std::string::npos);
	CHECK(g.error(g.machine("quick")).empty());  // started, then interrupted at once
	// the client's transport listens first; Windows cannot make a call fail, so it skips this
	if (const gfs::test::Faults faults; faults.fail_next(gfs::test::Syscall::listen, EADDRINUSE, 1)){
		CHECK(g.error(g.machine("c")).find("listen on 127.0.0.1:0") != std::string::npos);
	}
}

TEST_CASE("backend: a peer whose client cannot open runs alone, and says why to clients"){
	const gfs::test::ScratchDir dir;
	const std::string root = (dir.path() / "root.id").string();
	const std::string p1 = (dir.path() / "p1.id").string();
	const gfs::PeerId root_key = gfs::init_root(root).value();
	const gfs::PeerId p1_key = gfs::invite_member(root, p1, "keeper").value();
	const Guild g(INI);
	gfs::GuildFile file = g.file;
	file.config.root = root_key;
	file.peers[0].key = p1_key;
	file.users.clear();
	gfs::Machine m = g.machine("node", "p1");
	m.peer_identity = p1;
	const Running backend(file, m);
	const Conn c(g.dir.path() / "node");
	CHECK(c.hello()["client"] == "false");
	CHECK(c.call(header("op", "status"))["error"].find("runs peer p1 alone") != std::string::npos);
	CHECK(c.call(header("op", "ls"))["code"] == "no_client");
}

TEST_CASE("backend: the graph lists the members a client learnt from their records"){
	const Guild g(
		"[modules]\nredundancy = replication\ncontrol = quorum_store\n[redundancy]\nswarm_replicas = 1\n");
	const auto keeper = g.start("node", "p1");
	// p2 is in its own guild.toml only; the client learns it from its member record
	gfs::GuildFile with_p2 = g.file;
	gfs::PeerConfig p2 = g.file.peers.back();
	p2.name = "p2";
	p2.port = free_port();
	p2.keeper = false;
	with_p2.peers.push_back(p2);
	const auto joined = gfs::start_peer(with_p2, g.machine("p2-state", "p2"));
	REQUIRE(joined.ok());
	std::this_thread::sleep_for(std::chrono::seconds(3));  // every peer scans each second
	const auto client = g.start("client");
	const Conn c(g.dir.path() / "client");
	REQUIRE(c.hello().ok());
	const Answer graph = c.call(header("op", "graph"));
	const auto learnt = std::ranges::find(
		graph.items, "true", [](const local::Header &item) { return local::field(item, "learnt"); });
	REQUIRE(learnt != graph.items.end());
	CHECK(local::field(*learnt, "id") == gfs::short_hex(gfs::peer_id(with_p2, p2)));
	CHECK(local::field(*learnt, "reachable") == "true");
}

TEST_CASE("backend: the graph of a guild whose keepers are down marks them unreachable"){
	const char *const quorum =
		"[modules]\nredundancy = replication\ncontrol = quorum_store\n[redundancy]\nswarm_replicas = 1\n";
	const Guild g(quorum,
	              "relays = true\n[[peer]]\nname = \"p2\"\nhost = \"127.0.0.1\"\nport = 1\n"
	              "capacity = 1000\nrelay = \"p1\"\n");
	const auto client = g.start("client");
	const Conn c(g.dir.path() / "client");
	REQUIRE(c.hello().ok());
	const Answer graph = c.call(header("op", "graph"));
	std::string seen;
	for (const local::Header &item : graph.items){
		seen += local::field(item, "kind") + "," + local::field(item, "reachable") + ";";
	}
	CHECK(seen.find("relayed_by") != std::string::npos);
	CHECK(seen.find("peer,false") != std::string::npos);
	const auto behind = std::ranges::find(
		graph.items, "p2", [](const local::Header &item) { return local::field(item, "name"); });
	REQUIRE(behind != graph.items.end());
	CHECK(local::field(*behind, "path") == "relayed");
	CHECK(local::field(*behind, "via") == gfs::short_hex(gfs::peer_id(g.file, g.file.peers[0])));
	CHECK_FALSE(behind->contains("liveness"));  // no peer runs here to have a view
	CHECK(c.call(header("op", "graph", "prefix", ""))["code"] == "failed");
	const Answer events = c.call(header("op", "events"));
	REQUIRE(events.items.size() == 3);  // p1 and p2 unreachable, then the listing that failed
	CHECK(local::field(events.items[0], "kind") == "unreachable");
	CHECK(local::field(events.items[2], "kind") == "failed");
}

TEST_CASE("backend: events keeps what it served, refused and saw of peers, and follows"){
	const Guild g;
	const auto node = g.start("node", "p1");
	const Conn c(g.dir.path() / "node");
	REQUIRE(c.hello().ok());
	CHECK_FALSE(Conn(g.dir.path() / "node").hello("bad").ok());
	CHECK(c.put("a", gfs::test::pattern(10, 1))["version"] == "1");
	CHECK(c.call(header("op", "read", "path", "a")).data.size() == 10);
	CHECK(c.call(header("op", "format"))["code"] == "unknown");
	CHECK(c.call(header("op", "status")).ok());
	CHECK(c.call(header("op", "status")).ok());  // no change, no event
	const Answer all = c.call(header("op", "events"));
	std::vector<std::string> kinds;
	kinds.reserve(all.items.size());
	for (const local::Header &item : all.items){
		kinds.push_back(local::field(item, "kind") + ":" + local::field(item, "op") +
		                local::field(item, "path"));
	}
	CHECK(kinds ==
	      std::vector<std::string>{"refused:hello", "put:a", "get:a", "refused:format", "reachable:"});
	CHECK(all["last"] == "5");
	CHECK((local::field(all.items[1], "size") == "10" && all.items[1].contains("us")));
	const Answer one = c.call(header("op", "events", "since", uint64_t{3}, "count", uint64_t{1}));
	REQUIRE(one.items.size() == 1);
	CHECK((local::field(one.items[0], "seq") == "4" && one["last"] == "4"));
	// follow waits for the next one, which another connection causes
	std::thread later([&g]{
		std::this_thread::sleep_for(std::chrono::milliseconds(300));
		(void)Conn(g.dir.path() / "node").hello("bad");
	});
	const Answer next =
		c.call(header("op", "events", "since", uint64_t{5}, "follow", true, "count", uint64_t{1}));
	later.join();
	REQUIRE(next.items.size() == 1);
	CHECK(local::field(next.items[0], "kind") == "refused");
	{  // a follower that leaves ends its connection
		const Conn f(g.dir.path() / "node");
		REQUIRE(f.hello().ok());
		(void)local::write_frame(f.socket_, header("op", "events", "follow", true));
	}
	// only the last MAX_EVENTS are kept
	for (int i = 0; i < 300; ++i){
		(void)c.call(header("op", "format"));
	}
	const Answer kept = c.call(header("op", "events"));
	CHECK(kept.items.size() == 256);
	CHECK(local::field(kept.items.back(), "seq") == "306");
}
