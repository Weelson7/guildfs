#include "backend.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "common/crypto.hpp"
#include "file/api.hpp"
#include "local.hpp"

namespace gfs{

namespace{

using Clock = std::chrono::steady_clock;
using local::field;
using local::Header;
using local::header;
using local::whole;

constexpr std::string_view PORT_FILE = "backend.port";
constexpr std::string_view TOKEN_FILE = "backend.token";
constexpr size_t TOKEN_BYTES = 32;
constexpr std::chrono::hours IDLE_TIMEOUT{1};
constexpr size_t MAX_EVENTS = 256;
constexpr std::chrono::seconds LOCK_WAIT{2};  // for the lock of a backend that just stopped

// a connection as an operation uses it: broken once its stream is out of step or closed
struct Link{
	net::Socket socket;
	bool broken = false;
	uint64_t moved = 0;  // data bytes a put took or a read sent
};

// sends one item of an answer before its last frame: a file, a peer, a vertex, data
Result<void> send_item(Link &link, const std::string &fields, ByteView bytes = {}){
	link.broken = link.broken || !local::write_frame(link.socket, fields, bytes).ok();
	return link.broken ? Result<void>(Error{"the client left"}) : Result<void>{};
}

// `holders` is the fewest distinct holders of any of its segments, what a class's copies are
// counted against; a history entry names none
std::string fields(const FileEntry &e){
	size_t fewest = e.segments.empty() ? e.holders.size() : SIZE_MAX;
	for (const auto &[bytes, holders] : e.segments){
		fewest = std::min(fewest, std::set<PeerId>(holders.begin(), holders.end()).size());
	}
	return header("item", "entry", "path", e.path, "version", e.version, "kind", e.kind, "storage_class",
	              e.storage_class, "size", e.size, "versions", e.versions, "untrusted", e.untrusted,
	              "complete", e.complete, "health", e.health, "holders", uint64_t{fewest}, "written_us",
	              e.written_us);
}

// what the client measured of a peer: the path a call to it takes and, once the router has a
// sample, the rate and delay of transfers from it
std::string path_fields(const PeerStatus &p){
	std::string out = header("path", p.via.empty() ? "direct" : "relayed");
	out += p.via.empty() ? "" : header("via", p.via);
	out += p.measured.bytes_per_s ? header("bytes_per_s", *p.measured.bytes_per_s) : "";
	return out + (p.measured.delay_us ? header("delay_us", *p.measured.delay_us) : "");
}

std::string fields(const PeerStatus &p){
	return header("item", "peer", "name", p.name, "id", p.id, "address", p.address, "keeper", p.keeper,
	              "reachable", p.reachable, "revoked", p.revoked) +
	       path_fields(p);
}

std::string fields(const Deletion &d){
	return header("version", d.version, "approvals", d.approvals, "required", d.required, "deleted",
	              d.deleted);
}

std::string fields(const Download &d){
	return header("version", d.version, "size", d.size, "file_size", d.file_size, "complete", d.complete,
	              "versions", d.versions);
}

std::string fields(const PeerId &key) { return header("key", hex_of(key)); }

// a snapshot: its name and how many files it names
std::string fields(const std::pair<std::string, size_t> &snapshot){
	return header("item", "snapshot", "name", snapshot.first, "files", uint64_t{snapshot.second});
}

std::string failed(std::string_view message, std::string_view code){
	return header("ok", false, "error", message, "code", code);
}

// the last frame's fields of an operation that succeeded: its result, named `key` when it is a
// number; a list goes item by item before
template <typename T>
Result<std::string> reply(const Result<T> &r){
	return r.ok() ? Result<std::string>(fields(r.value())) : Result<std::string>(r.error());
}

Result<std::string> reply(const Result<void> &r){
	return r.ok() ? Result<std::string>(std::string()) : Result<std::string>(r.error());
}

template <typename T>
Result<std::string> reply(const Result<T> &r, std::string_view key){
	return r.ok() ? Result<std::string>(header(key, uint64_t{r.value()})) : Result<std::string>(r.error());
}

template <typename T>
Result<std::string> reply(const Result<std::vector<T>> &r, Link &link){
	for (const T &item : r.ok() ? r.value() : std::vector<T>{}){
		(void)send_item(link, fields(item));
	}
	return r.ok() ? Result<std::string>(std::string()) : Result<std::string>(r.error());
}

// each segment of the file at `path`: its offset, length and holders' keys, for block locations
Result<std::string> blocks(Client &c, const Header &h, Link &link){
	const std::string path(field(h, "path"));
	const Result<std::vector<FileEntry>> files = c.ls(path);
	const std::vector<FileEntry> none;
	const std::vector<FileEntry> &listed = files.ok() ? files.value() : none;
	const auto e = std::ranges::find(listed, path, &FileEntry::path);
	if (e == listed.end()){
		return files.ok() ? Error{"no such file"} : files.error();
	}
	uint64_t offset = 0;
	for (const auto &[bytes, holders] : e->segments){
		std::string keys;
		for (const PeerId &p : holders){
			keys += (keys.empty() ? "" : ",") + hex_of(p);
		}
		(void)send_item(link, header("item", "block", "offset", offset, "length", bytes, "holders", keys));
		offset += bytes;
	}
	return std::string();
}

// the operations that use the client and move no file data
using Call = Result<std::string> (*)(Client &, const Header &, Link &);
const std::map<std::string, Call, std::less<>> &client_calls(){
	static const std::map<std::string, Call, std::less<>> calls{
		{"ls", [](Client &c, const Header &h, Link &l) { return reply(c.ls(field(h, "prefix")), l); }},
		{"blocks", blocks},
		{"history",
	     [](Client &c, const Header &h, Link &l) { return reply(c.history(field(h, "path")), l); }},
		{"rm", [](Client &c, const Header &h, Link & /*l*/) { return reply(c.rm(field(h, "path"))); }},
		{"restore", [](Client &c, const Header &h,
	                   Link & /*l*/) { return reply(c.restore(field(h, "path")), "version"); }},
		{"rename", [](Client &c, const Header &h,
	                  Link & /*l*/) { return reply(c.rename(field(h, "from"), field(h, "to")), "version"); }},
		{"cache",
	     [](Client &c, const Header &h, Link & /*l*/){
			 return reply(c.cache(field(h, "path"), field(h, "peer")), "segments");
		 }},
		{"snapshot",
	     [](Client &c, const Header &h, Link & /*l*/){
			 return reply(c.snapshot(field(h, "name"), field(h, "prefix")), "files");
		 }},
		{"restore_snapshot",
	     [](Client &c, const Header &h, Link & /*l*/){
			 return reply(c.restore_snapshot(field(h, "name")), "restored");
		 }},
		{"drop_snapshot",
	     [](Client &c, const Header &h, Link & /*l*/) { return reply(c.drop_snapshot(field(h, "name"))); }},
		{"snapshots", [](Client &c, const Header & /*h*/, Link &l) { return reply(c.snapshots(), l); }},
		{"revoke",
	     [](Client &c, const Header &h, Link & /*l*/){
			 const uint64_t at = whole(h, "at_us", UINT64_MAX);
			 return h.contains("at_us") && at == UINT64_MAX
		                ? reply(Result<void>(Error{"revoke: at_us is no time in microseconds"}))
		                : reply(c.revoke(field(h, "name"), at));
		 }},
	};
	return calls;
}

// a put's `size` bytes arrive in data frames, taken in order; what put_from leaves is read and
// dropped so the connection stays in step
Result<std::string> put(Client &c, const Header &h, Link &link){
	uint64_t left = whole(h, "size");
	Bytes pending;  // what the last frame held past the bytes asked for
	// the next frame's bytes into `into`, as many as fit, the rest pending; how many went there
	const auto next = [&](std::span<std::byte> into) -> Result<size_t>{
		Result<local::Frame> frame = local::read_frame(link.socket, Clock::now() + local::IO_TIMEOUT, into);
		const uint64_t n = frame.ok() ? whole(frame.value().header, "bytes") : 0;
		link.broken = !frame.ok() || field(frame.value().header, "item") != "data" || n == 0 || n > left;
		if (link.broken){
			return frame.ok() ? Error{"a put takes data frames of 1 to " + std::to_string(left) + " bytes"}
			                  : frame.error();
		}
		left -= n;
		link.moved += n;
		pending = std::move(frame.value().bytes);
		return pending.empty() ? static_cast<size_t>(n) : size_t{0};
	};
	const auto take = [&](uint64_t /*offset*/, std::span<std::byte> into) -> Result<void>{
		while (!into.empty()){
			const size_t kept = std::min(pending.size(), into.size());
			std::ranges::copy(std::span(pending).first(kept), into.begin());
			pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(kept));
			const Result<size_t> got = kept < into.size() ? next(into.subspan(kept)) : Result<size_t>(size_t{0});
			GFS_TRY(got);
			into = into.subspan(kept + got.value());
		}
		return {};
	};
	const Result<uint64_t> version = c.put_from(field(h, "class"), field(h, "path"), whole(h, "size"), take);
	while (left > 0 && !link.broken){
		(void)next({});
	}
	return reply(version, "version");
}

// `length` bytes from `offset`, in data frames of at most MAX_CHUNK bytes
Result<std::string> read_range(Client &c, const Header &h, Link &link, uint64_t length){
	const auto sink = [&link](ByteView segment){
		link.moved += segment.size();
		for (size_t at = 0; at < segment.size() && !link.broken; at += local::MAX_CHUNK){
			const ByteView chunk =
				segment.subspan(at, std::min<size_t>(local::MAX_CHUNK, segment.size() - at));
			(void)send_item(link, header("item", "data", "bytes", chunk.size()), chunk);
		}
		return link.broken ? Result<void>(Error{"the client left"}) : Result<void>{};
	};
	const std::string path = field(h, "path");
	const FileGet what{.layer = CLIENT_LAYER,
	                   .path = path,
	                   .offset = whole(h, "offset"),
	                   .size = length,
	                   .version = whole(h, "version")};
	return reply(c.read(what, sink));
}

// the files under `prefix` as vertices, with an edge to each peer their manifest names, which
// says the plain bytes of the file it keeps
Result<std::string> graph_files(Client &c, const std::string &prefix, Link &link){
	const Result<std::vector<FileEntry>> files = c.ls(prefix);
	for (const FileEntry &e : files.ok() ? files.value() : std::vector<FileEntry>{}){
		(void)send_item(link,
		                header("item", "vertex", "id", "file:" + e.path, "kind", "file", "version", e.version,
		                       "size", e.size, "storage_class", e.storage_class, "health", e.health));
		for (const auto &[holder, held] : e.held){
			(void)send_item(link, header("item", "edge", "from", "file:" + e.path, "to", hex_of(holder),
			                             "kind", "holds", "held_bytes", held));
		}
	}
	return files.ok() ? Result<std::string>(std::string()) : Result<std::string>(files.error());
}

// this machine's setup as the backend runs it: the implementation of each module in items, then
// the settings and the peer's data directory
Result<std::string> setup(const GuildConfig &c, const Machine &m, Link &link){
	for (const ModuleChoice &module : MODULES){
		(void)send_item(link,
		                header("item", "module", "name", module.name, "implementation", c.*module.field));
	}
	const auto replicas = [&c](StorageClass s) { return c.replicas.at(static_cast<size_t>(s)); };
	const auto seconds = [](std::chrono::seconds s) { return static_cast<uint64_t>(s.count()); };
	return header("swarm_replicas", replicas(StorageClass::swarm), "archive_replicas",
	              replicas(StorageClass::archive), "critical_replicas", replicas(StorageClass::critical),
	              "erasure_data", c.erasure_data, "erasure_parity", c.erasure_parity, "critical_approvals",
	              c.critical_approvals, "repair_scan", seconds(c.repair_scan), "archive_delay",
	              seconds(c.repair_delay_archive), "critical_delay", seconds(c.repair_delay_critical),
	              "scrub", seconds(c.scrub_interval), "data", m.data);
}

// the last MAX_EVENTS events, numbered from 1, and each peer's reachability when last asked;
// every connection's thread adds and reads them
class Events{
public:
	void add(const std::string &fields){
		const auto now = std::chrono::system_clock::now().time_since_epoch();
		const auto ms =
			static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now).count());
		const std::scoped_lock held(mutex_);
		log_.push_back(header("item", "event", "seq", ++last_, "time_ms", ms) + fields);
		if (log_.size() > MAX_EVENTS){
			log_.pop_front();
		}
		added_.notify_all();
	}

	// `live` as it is, after an event for each peer whose reachability changed, or was first seen
	std::vector<PeerStatus> watch(std::vector<PeerStatus> live){
		for (const PeerStatus &p : live){
			std::unique_lock held(mutex_);
			const auto at = reachable_.try_emplace(p.id, !p.reachable).first;  // new: a change
			const bool changed = std::exchange(at->second, p.reachable) != p.reachable;
			held.unlock();
			if (changed){
				add(header("kind", p.reachable ? "reachable" : "unreachable", "peer", p.id, "name", p.name));
			}
		}
		return live;
	}

	// the events after `seq`, with their numbers; waits up to `wait` for one
	std::vector<std::pair<uint64_t, std::string>> after(uint64_t seq, std::chrono::milliseconds wait){
		std::unique_lock held(mutex_);
		added_.wait_for(held, wait, [&] { return last_ > seq; });
		std::vector<std::pair<uint64_t, std::string>> out;
		for (uint64_t n = std::max(seq + 1, last_ + 1 - log_.size()); n <= last_; ++n){
			out.emplace_back(n, log_.at(n - (last_ + 1 - log_.size())));
		}
		return out;
	}

private:
	// a mutex and condition variable, not a queue: readers keep what they read, and a follower
	// waits for the next event
	std::mutex mutex_;
	std::condition_variable added_;
	std::deque<std::string> log_;
	uint64_t last_ = 0;
	std::map<std::string, bool> reachable_;
};

struct Backend{
	Backend(GuildFile f, Machine m) : file(std::move(f)), machine(std::move(m)) {}
	Backend(const Backend &) = delete;
	Backend &operator=(const Backend &) = delete;
	~Backend();

	Result<void> start();
	Result<void> open_members();
	void accept_loop();
	void serve(net::Socket socket);
	[[nodiscard]] bool answer(net::Socket socket);
	[[nodiscard]] std::string run(const Header &h, Link &link);
	[[nodiscard]] Result<std::string> perform(const std::string &op, const Header &h, Link &link);
	[[nodiscard]] Result<std::string> graph(const Header &h, Link &link);
	[[nodiscard]] Result<std::string> follow(const Header &h, Link &link);

	GuildFile file;
	Machine machine;
	std::optional<FileLock> lock;  // first: released last
	std::unique_ptr<RunningPeer> peer;
	std::unique_ptr<Client> client;
	std::string no_client;  // why there is no client, when there is none; the client is shared
	std::string token;
	Events events;
	net::Socket listener;
	std::atomic<bool> stopping = false;  // set once, by stop or the destructor
	// a mutex and condition variable over the open connections' sockets, shared by the acceptor, each
	// connection's thread and the destructor, which waits for them all to end
	std::mutex mutex;
	std::condition_variable ended;
	std::set<net::Socket> connections;
	std::thread acceptor;  // last: started once everything above exists
};

// closes every connection, so a transfer in flight fails cleanly, waits for their threads, then
// stops the client and the peer and removes the port and token files while it holds the lock
Backend::~Backend(){
	stopping = true;
	if (acceptor.joinable()){
		acceptor.join();
	}
	{
		std::unique_lock held(mutex);
		for (const net::Socket socket : connections){
			net::shutdown(socket, net::Shutdown::both);
		}
		ended.wait(held, [this] { return connections.empty(); });
	}
	net::close(listener);  // an invalid socket if it never listened, which closes nothing
	client.reset();
	peer.reset();
	if (lock){
		std::error_code ec;
		std::filesystem::remove(std::filesystem::path(machine.state) / PORT_FILE, ec);
		std::filesystem::remove(std::filesystem::path(machine.state) / TOKEN_FILE, ec);
	}
}

// takes the state directory, starts the members, listens, and writes the token, then the port
Result<void> Backend::start(){
	const std::filesystem::path dir(machine.state);
	std::error_code ec;
	std::filesystem::create_directories(dir, ec);  // a failure shows as the lock's
	// a backend just stopped answers no more but holds the lock until it is gone: wait for it a moment
	Result<FileLock> held = Error{"the backend needs a state directory"};
	const Clock::time_point until = Clock::now() + LOCK_WAIT;
	while (!machine.state.empty() && !(held = FileLock::acquire(dir / "backend.lock")).ok() &&
	       Clock::now() < until){
		std::this_thread::sleep_for(ACCEPT_POLL);
	}
	if (!held.ok()){
		return Error{"the state directory '" + machine.state +
		             "' is another backend's, or unusable: " + held.error().message};
	}
	lock.emplace(std::move(held).value());
	const Result<void> members = open_members();
	const Result<net::Socket> listening =
		members.ok() ? net::listen("127.0.0.1", 0) : Result<net::Socket>(members.error());
	GFS_TRY(listening);
	listener = listening.value();
	std::array<uint8_t, TOKEN_BYTES> secret{};
	random_bytes(secret);
	token = to_hex(view(secret));
	const std::string port = std::to_string(net::local_port(listener)) + "\n";
	Result<void> written =
		replace_file(dir / TOKEN_FILE, std::array{ByteView(text_bytes(token))}, SECRET_FILE_MODE);
	written = written.ok() ? replace_file(dir / PORT_FILE, std::array{ByteView(text_bytes(port))}, FILE_MODE)
	                       : written;
	if (written.ok()){
		acceptor = std::thread([this] { accept_loop(); });
	}
	return written;
}

// the peer [machine] peer names, then the client; a peer's backend whose client cannot open (no
// identity for it under a root key) runs the peer alone
Result<void> Backend::open_members(){
	Result<std::unique_ptr<RunningPeer>> started =
		machine.peer.empty() ? Result<std::unique_ptr<RunningPeer>>(std::unique_ptr<RunningPeer>{})
							 : start_peer(file, machine);
	Result<Client> opened = started.ok() ? open_client(file, machine) : started.error();
	if (!opened.ok() && (!started.ok() || started.value() == nullptr)){
		return opened.error();
	}
	peer = std::move(started).value();
	no_client =
		opened.ok() ? "" : "this backend runs peer " + machine.peer + " alone: " + opened.error().message;
	client = opened.ok() ? std::make_unique<Client>(std::move(opened).value()) : nullptr;
	return {};
}

// a thread for each connection; past MAX_CONNECTIONS a connection is closed at once
void Backend::accept_loop(){
	while (!stopping){
		const bool waiting = net::wait(listener, net::Ready::read, Clock::now() + ACCEPT_POLL);
		const net::Socket socket = waiting ? net::accept(listener) : net::Socket{};
		const std::scoped_lock held(mutex);
		if (socket.valid() && connections.size() < MAX_CONNECTIONS){
			connections.insert(socket);
			std::thread([this, socket] { serve(socket); }).detach();
		} else if (socket.valid()){
			net::close(socket);
		}
	}
}

// the first frame must be a hello of this version with the token, compared by hash so timing tells
// nothing about it, else the refusal is the only answer; then answers requests until the end
void Backend::serve(net::Socket socket){
	const Result<local::Frame> hello = local::read_frame(socket, Clock::now() + HANDSHAKE_TIMEOUT);
	const Header h = hello.ok() ? hello.value().header : Header{};
	const bool known = hash_bytes(text_bytes(field(h, "token"))) == hash_bytes(text_bytes(token));
	const bool admitted = field(h, "op") == "hello" && whole(h, "version") == local::VERSION && known;
	const std::string refused =
		hello.ok() ? "a connection starts with a hello of this version and token" : hello.error().message;
	const std::string about =
		header("ok", true, "version", local::VERSION, "guild", machine.guild, "state", machine.state, "peer",
	           machine.peer, "user", machine.user, "identity", machine.identity, "client", client != nullptr);
	bool open = local::write_frame(socket, admitted ? about : failed(refused, "refused")).ok();
	if (!admitted && hello.ok()){  // a probe that sends nothing is no request
		events.add(header("kind", "refused", "op", "hello", "error", refused));
	}
	while (open && admitted){
		open = answer(socket);
	}
	const std::scoped_lock held(mutex);
	connections.erase(socket);
	net::close(socket);
	ended.notify_all();
}

// reads and answers one request; false once the connection should end
bool Backend::answer(net::Socket socket){
	const Result<local::Frame> request = local::read_frame(socket, Clock::now() + IDLE_TIMEOUT);
	Link link{.socket = socket, .broken = !request.ok()};
	const std::string reply =
		request.ok() ? run(request.value().header, link) : failed(request.error().message, "frame");
	return local::write_frame(socket, reply).ok() && !link.broken && !stopping;
}

// runs one request: init, invite, stop, setup and events need no client, the rest share it; a
// request refused or failed is an event
std::string Backend::run(const Header &h, Link &link){
	const std::string op = field(h, "op");
	const bool free = op == "init" || op == "invite" || op == "stop" || op == "setup" || op == "events";
	const bool known = free || op == "put" || op == "read" || op == "open" || op == "graph" ||
	                   op == "status" || client_calls().contains(op);
	std::string code = !free && !client ? "no_client" : "";
	if (!known){
		code = "unknown";
	}
	const Result<std::string> done =
		code.empty() ? perform(op, h, link)
					 : Result<std::string>(Error{known ? no_client : "unknown operation '" + op + "'"});
	if (!done.ok()){
		events.add(
			header("kind", code.empty() ? "failed" : "refused", "op", op, "error", done.error().message));
	}
	return done.ok() ? header("ok", true) + done.value()
	                 : failed(done.error().message, code.empty() ? "failed" : code);
}

Result<std::string> Backend::perform(const std::string &op, const Header &h, Link &link){
	if (op == "put" || op == "read" || op == "open"){
		const Clock::time_point start = Clock::now();
		const uint64_t length = op == "open" ? 0 : whole(h, "length", UINT64_MAX);
		Result<std::string> done = op == "put" ? put(*client, h, link) : read_range(*client, h, link, length);
		const auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start);
		if (done.ok() && op != "open"){  // an event for each that moved data
			events.add(header("kind", op == "put" ? "put" : "get", "path", field(h, "path"), "size",
			                  link.moved, "us", uint64_t(us.count())));
		}
		return done;
	}
	if (op == "init" || op == "invite"){
		return reply(op == "init" ? init_root(field(h, "file"))
		                          : invite_member(field(h, "root"), field(h, "file"), field(h, "role")));
	}
	if (op == "stop"){
		stopping = true;
		return std::string();
	}
	if (op == "status"){
		for (const PeerStatus &p : events.watch(client->status())){  // status cannot fail
			(void)send_item(link, fields(p));
		}
		return std::string();
	}
	if (op == "setup" || op == "events"){
		return op == "setup" ? setup(file.config, machine, link) : follow(h, link);
	}
	return op == "graph" ? graph(h, link) : client_calls().find(op)->second(*client, h, link);
}

// the members guild.toml names, as this machine sees them (with its peer's liveness view), then
// those learnt from records, and with a prefix the files under it; edges: delegates, relayed_by,
// holds
Result<std::string> Backend::graph(const Header &h, Link &link){
	const auto send = [&link](const std::string &item) { (void)send_item(link, item); };
	const auto edge = [&send](const std::string &from, const std::string &to, const char *kind){
		send(header("item", "edge", "from", from, "to", to, "kind", kind));
	};
	const std::string root = hex_of(root_of(file.config));
	send(header("item", "vertex", "id", root, "kind", "root"));
	const std::vector<PeerStatus> live = events.watch(client->status());
	for (size_t i = 0; i < file.peers.size(); ++i){
		const PeerConfig &p = file.peers[i];
		const PeerId key = peer_id(file, p);
		send(header("item", "vertex", "id", hex_of(key), "kind", "peer", "name", p.name, "address",
		            live.at(i).address, "keeper", p.keeper, "relays", p.relays, "region", p.region, "owner",
		            p.owner, "capacity", p.capacity_bytes, "reachable", live.at(i).reachable, "revoked",
		            live.at(i).revoked) +
		     path_fields(live.at(i)) + (peer ? header("liveness", peer->liveness(key)) : ""));
		edge(root, hex_of(key), "delegates");
		const auto relay = std::ranges::find(file.peers, p.relay, &PeerConfig::name);
		if (relay != file.peers.end()){
			edge(hex_of(key), hex_of(peer_id(file, *relay)), "relayed_by");
		}
	}
	for (const PeerStatus &p : std::span(live).subspan(file.peers.size())){
		send(header("item", "vertex", "id", p.id, "kind", "peer", "name", p.name, "address", p.address,
		            "keeper", p.keeper, "reachable", p.reachable, "revoked", p.revoked, "learnt", true) +
		     path_fields(p));
		edge(root, p.id, "delegates");
	}
	for (const UserConfig &u : file.users){
		const PeerId key = user_member(file, u).id;
		const std::string id = hex_of(key);
		send(header("item", "vertex", "id", id, "kind", "user", "name", u.name, "approver", u.approver,
		            "revoked", client->revoked(key)));
		edge(root, id, "delegates");
	}
	return h.contains("prefix") ? graph_files(*client, field(h, "prefix"), link)
	                            : Result<std::string>(std::string());
}

// the events after `since`, at most `count`; with follow, waits for more until the count is
// reached, the client leaves or speaks, or the backend stops; the last frame names the last sent
Result<std::string> Backend::follow(const Header &h, Link &link){
	uint64_t seq = whole(h, "since");
	uint64_t left = whole(h, "count", UINT64_MAX);
	const bool waits = field(h, "follow") == "true";
	for (bool more = true; more && left > 0 && !link.broken; more = waits && !stopping){
		for (const auto &[n, item] : events.after(seq, waits ? ACCEPT_POLL : std::chrono::milliseconds{})){
			if (left > 0 && send_item(link, item).ok()){
				seq = n;
				--left;
			}
		}
		link.broken = link.broken || (waits && net::wait(link.socket, net::Ready::read, Clock::now()));
	}
	return header("last", seq);
}

}  // namespace

Result<void> run_backend(const GuildFile &file, const Machine &machine,
                         const std::function<bool()> &interrupted){
	Backend backend(file, machine);
	const Result<void> started = backend.start();
	while (started.ok() && !backend.stopping && !interrupted()){
		std::this_thread::sleep_for(ACCEPT_POLL);
	}
	return started;
}

}  // namespace gfs
