// guildfs_mount: a guild's files as a FUSE mount (S14), a client of the backend of a state
// directory over the local interface (docs/LocalInterface.md, app/local.hpp), never of the engine
// a file open for writing is spooled to disk (--spool), since a machine may have less memory than a
// file, and put in --class at each close(2); a file open for reading is read a window at a time
//   guildfs_mount [--state DIR] [--class CLASS] [--spool DIR] <mountpoint> [FUSE options]
#define FUSE_USE_VERSION 31
#include <fuse.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "local.hpp"

namespace{

namespace local = gfs::local;
namespace net = gfs::net;
using gfs::Error;
using gfs::Result;
using Clock = std::chrono::steady_clock;

constexpr auto CONNECT_TIMEOUT = std::chrono::seconds(5);
// how long an answer may keep silent: an engine step it waits for ends well within it
constexpr auto SILENCE_TIMEOUT = std::chrono::seconds(300);
constexpr uint64_t WINDOW = 4 * gfs::MiB;  // read ahead of a reader

// an open file: one written goes to its spool, one read keeps the window it read last
struct Handle{
	std::mutex lock;  // held through the handle's own calls
	std::string path;
	int spool = -1;  // writing: an unlinked temporary file, gone once closed; -1 when reading
	std::atomic<uint64_t> size = 0;
	std::atomic<bool> dirty = false;  // changed since it was put
	uint64_t window_at = 0;
	gfs::Bytes window;
	std::optional<uint64_t> file_size;  // as the last read said
	uint64_t version = 0;               // reading: the version it opened, read whatever the path became since
};

struct Mount{
	std::string state;
	std::string storage_class;
	std::string spool_dir;
	std::mutex pool_lock;  // guards idle alone, taken last
	std::vector<net::Socket> idle;
	// guards what follows
	std::mutex lock;
	std::map<uint64_t, std::shared_ptr<Handle>> open;  // by fuse_file_info::fh
	uint64_t next_handle = 1;
	std::set<std::string> folders;  // made by mkdir, empty until a file is put in one
};

Mount *mount() { return static_cast<Mount *>(fuse_get_context()->private_data); }

// "/a/b" as the guild names it: "a/b"
std::string guild_path(const char *path) { return std::string(path).substr(1); }

void complain(const Error &e) { std::fprintf(stderr, "guildfs_mount: %s\n", e.message.c_str()); }

std::string file_text(const std::string &name){
	std::ifstream in(name);
	std::string text;
	std::getline(in, text);
	return text;
}

// a new connection to the backend, past its hello
Result<net::Socket> connect_backend(const std::string &state){
	const local::Header port{{"port", file_text(state + "/backend.port")}};
	const uint64_t number = local::whole(port, "port");
	if (number == 0 || number > UINT16_MAX){
		return Error{"no backend runs for " + state + ": start one with guildfs start"};
	}
	Result<net::Socket> s =
		net::connect("127.0.0.1", static_cast<uint16_t>(number), Clock::now() + CONNECT_TIMEOUT);
	GFS_TRY(s);
	const std::string token = file_text(state + "/backend.token");
	Result<void> sent = local::write_frame(
		s.value(), local::header("op", "hello", "token", token, "version", local::VERSION));
	Result<local::Frame> got = sent.ok() ? local::read_frame(s.value(), Clock::now() + CONNECT_TIMEOUT)
	                                     : Result<local::Frame>(sent.error());
	if (!got.ok() || local::field(got.value().header, "ok") != "true"){
		net::close(s.value());
		return Error{"the backend of " + state + " refused this mount"};
	}
	return s;
}

using Sink = std::function<Result<void>(gfs::ByteView)>;
using Body = std::function<Result<void>(net::Socket)>;

struct Answer{
	local::Header last;
	std::vector<local::Header> items;
};

// the answer on `s` to `request`, sent with `body` after it; data items go to `sink`. `heard` says
// whether any frame came back, `broken` whether the connection must go
Result<Answer> exchange(net::Socket s, const std::string &request, const Body &body, const Sink &sink,
                        bool &heard, bool &broken){
	broken = true;
	GFS_TRY(local::write_frame(s, request));
	if (body){
		GFS_TRY(body(s));
	}
	Answer out;
	for (;;){
		Result<local::Frame> f = local::read_frame(s, Clock::now() + SILENCE_TIMEOUT);
		GFS_TRY(f);
		heard = true;
		local::Header &h = f.value().header;
		if (!h.contains("item")){
			broken = false;
			if (local::field(h, "ok") != "true"){
				return Error{local::field(h, "error")};
			}
			out.last = std::move(h);
			return out;
		}
		if (local::field(h, "item") == "data"){
			if (!sink){
				return Error{"data the request did not ask for"};
			}
			GFS_TRY(sink(f.value().bytes));
		} else{
			out.items.push_back(std::move(h));
		}
	}
}

// one request on a connection of the pool; an idle connection the backend closed meanwhile is
// replaced once, if nothing came back on it
Result<Answer> call(const std::string &request, const Sink &sink = {}, const Body &body = {}){
	Mount *m = mount();
	for (int attempt = 0;; ++attempt){
		std::optional<net::Socket> s;
		{
			const std::lock_guard held(m->pool_lock);
			if (!m->idle.empty() && attempt == 0){
				s = m->idle.back();
				m->idle.pop_back();
			}
		}
		const bool reused = s.has_value();
		if (!s){
			Result<net::Socket> fresh = connect_backend(m->state);
			GFS_TRY(fresh);
			s = fresh.value();
		}
		bool heard = false;
		bool broken = true;
		Result<Answer> got = exchange(*s, request, body, sink, heard, broken);
		if (broken){
			net::close(*s);
			if (reused && !heard){
				continue;
			}
		} else{
			const std::lock_guard held(m->pool_lock);
			m->idle.push_back(*s);
		}
		return got;
	}
}

struct Entry{
	std::string path;
	uint64_t size = 0;
	uint64_t written_us = 0;
};

// the live files under `prefix`, or nothing if the guild cannot list them
std::optional<std::vector<Entry>> listing(const std::string &prefix){
	const Result<Answer> found = call(local::header("op", "ls", "prefix", prefix));
	if (!found.ok()){
		complain(found.error());
		return std::nullopt;
	}
	std::vector<Entry> out;
	for (const local::Header &h : found.value().items){
		if (local::field(h, "kind") == "file"){
			out.push_back({.path = local::field(h, "path"),
			               .size = local::whole(h, "size"),
			               .written_us = local::whole(h, "written_us")});
		}
	}
	return out;
}

// the handle of `fh`, if it is open
std::shared_ptr<Handle> handle(uint64_t fh){
	const std::lock_guard held(mount()->lock);
	const auto it = mount()->open.find(fh);
	return it == mount()->open.end() ? nullptr : it->second;
}

// the handle writing `path`, if one is open
std::shared_ptr<Handle> writing(const std::string &path){
	const std::lock_guard held(mount()->lock);
	for (const auto &[fh, h] : mount()->open){
		if (h->spool >= 0 && h->path == path){
			return h;
		}
	}
	return nullptr;
}

// a new spool file, unlinked at once so nothing is left behind; -1 if it cannot be made
int new_spool(){
	std::string name = mount()->spool_dir + "/spool.XXXXXX";
	const int fd = ::mkstemp(name.data());
	if (fd >= 0){
		::unlink(name.c_str());
	}
	return fd;
}

// writes all of `bytes` to the spool `fd` at `offset`
bool write_at(int fd, gfs::ByteView bytes, uint64_t offset){
	size_t done = 0;
	while (done < bytes.size()){
		const ssize_t n =
			::pwrite(fd, bytes.data() + done, bytes.size() - done, static_cast<off_t>(offset + done));
		if (n <= 0){
			return false;
		}
		done += static_cast<size_t>(n);
	}
	return true;
}

// copies the current bytes of `path` into the spool `fd`: how many, zero for a path the guild
// does not have, nothing on an error
std::optional<uint64_t> spool_current(const std::string &path, int fd){
	const auto files = listing(path);
	if (!files || fd < 0){
		return std::nullopt;
	}
	if (std::ranges::none_of(*files, [&](const Entry &e) { return e.path == path; })){
		return 0;
	}
	uint64_t size = 0;
	const Result<Answer> got =
		call(local::header("op", "read", "path", path), [&](gfs::ByteView data) -> Result<void>{
			if (!write_at(fd, data, size)){
				return Error{"the spool file cannot be written"};
			}
			size += data.size();
			return {};
		});
	if (!got.ok()){
		complain(got.error());
		return std::nullopt;
	}
	return size;
}

// puts the `size` bytes of the spool `fd` as `path`, streamed a data frame at a time
int put_spool(const std::string &path, int fd, uint64_t size){
	const Body body = [fd, size](net::Socket s) -> Result<void>{
		gfs::Bytes part(std::min(size, local::MAX_CHUNK));
		for (uint64_t at = 0; at < size;){
			const auto n = static_cast<size_t>(std::min<uint64_t>(part.size(), size - at));
			if (::pread(fd, part.data(), n, static_cast<off_t>(at)) != static_cast<ssize_t>(n)){
				return Error{"the spool file cannot be read"};
			}
			GFS_TRY(local::write_frame(s, local::header("item", "data", "bytes", uint64_t{n}),
			                           gfs::ByteView(part).first(n)));
			at += n;
		}
		return {};
	};
	const Result<Answer> put = call(
		local::header("op", "put", "path", path, "class", mount()->storage_class, "size", size), {}, body);
	if (!put.ok()){
		complain(put.error());
		return -EIO;
	}
	return 0;
}

int as_dir(struct stat *st){
	st->st_mode = S_IFDIR | 0755;
	st->st_nlink = 2;
	return 0;
}

int on_getattr(const char *path, struct stat *st, fuse_file_info * /*fi*/){
	*st = {};
	// every file is the mounting user's: a guild keeps no owner, and a copy that keeps modes then
	// may set them
	st->st_uid = ::getuid();
	st->st_gid = ::getgid();
	const std::string p = guild_path(path);
	if (const auto h = writing(p)){
		st->st_mode = S_IFREG | 0644;
		st->st_size = static_cast<off_t>(h->size.load());
		return 0;
	}
	{
		const std::lock_guard held(mount()->lock);
		if (p.empty() || mount()->folders.contains(p)){
			return as_dir(st);
		}
	}
	const auto files = listing(p);
	if (!files){
		return -EIO;
	}
	for (const Entry &e : *files){
		if (e.path == p){
			st->st_mode = S_IFREG | 0644;
			st->st_size = static_cast<off_t>(e.size);
			st->st_nlink = 1;
			// the time its version was written: a guild keeps no other, so a copy's own time is lost
			st->st_mtim.tv_sec = static_cast<time_t>(e.written_us / 1'000'000);
			st->st_mtim.tv_nsec = static_cast<decltype(st->st_mtim.tv_nsec)>(e.written_us % 1'000'000 * 1000);
			st->st_ctim = st->st_mtim;
			st->st_atim = st->st_mtim;
			return 0;
		}
		if (e.path.starts_with(p + "/")){
			return as_dir(st);
		}
	}
	return -ENOENT;
}

// the entries directly under `path`: files, and the first component of deeper paths as folders
int on_readdir(const char *path, void *buf, fuse_fill_dir_t fill, off_t /*offset*/, fuse_file_info * /*fi*/,
               fuse_readdir_flags /*flags*/){
	const std::string dir = guild_path(path);
	const std::string prefix = dir.empty() ? "" : dir + "/";
	const auto files = listing(prefix);
	if (!files){
		return -EIO;
	}
	std::vector<std::string> names{".", ".."};
	const auto under = [&](const std::string &p){
		if (p.starts_with(prefix) && p.size() > prefix.size()){
			const std::string rest = p.substr(prefix.size());
			names.push_back(rest.substr(0, rest.find('/')));
		}
	};
	std::ranges::for_each(*files, [&](const Entry &e) { under(e.path); });
	{
		const std::lock_guard held(mount()->lock);
		std::ranges::for_each(mount()->folders, under);
	}
	std::ranges::sort(names);
	names.erase(std::unique(names.begin(), names.end()), names.end());
	for (const std::string &name : names){
		fill(buf, name.c_str(), nullptr, 0, static_cast<fuse_fill_dir_flags>(0));
	}
	return 0;
}

// a reader's window is refilled from `offset` when the range is not in it
int read_window(Handle &h, char *buf, size_t size, uint64_t offset){
	const auto end = [&] { return h.window_at + h.window.size(); };
	const bool inside = offset >= h.window_at && (offset + size <= end() || end() == h.file_size);
	if (!inside){
		gfs::Bytes got;
		const uint64_t length = std::max<uint64_t>(size, WINDOW);
		const Sink keep = [&](gfs::ByteView data) -> Result<void>{
			got.insert(got.end(), data.begin(), data.end());
			return {};
		};
		const Result<Answer> read = call(local::header("op", "read", "path", h.path, "offset", offset,
		                                               "length", length, "version", h.version),
		                                 keep);
		if (!read.ok()){
			complain(read.error());
			return -EIO;
		}
		h.window_at = offset;
		h.window = std::move(got);
		h.file_size = local::whole(read.value().last, "file_size", end());
	}
	if (offset >= end()){
		return 0;
	}
	const size_t n = std::min<uint64_t>(size, end() - offset);
	std::memcpy(buf, h.window.data() + (offset - h.window_at), n);
	return static_cast<int>(n);
}

int on_read(const char * /*path*/, char *buf, size_t size, off_t offset, fuse_file_info *fi){
	const auto h = handle(fi->fh);
	if (!h){
		return -EBADF;
	}
	const std::lock_guard held(h->lock);
	if (h->spool < 0){
		return read_window(*h, buf, size, static_cast<uint64_t>(offset));
	}
	const uint64_t at = std::min<uint64_t>(static_cast<uint64_t>(offset), h->size);
	const size_t wanted = std::min<uint64_t>(size, h->size - at);
	const ssize_t n = ::pread(h->spool, buf, wanted, static_cast<off_t>(at));
	return n < 0 ? -EIO : static_cast<int>(n);
}

// a new handle of `path`; for writing over the spool `fd`, which holds `size` bytes, -EIO without one
int start(const std::string &path, int fd, std::optional<uint64_t> size, fuse_file_info *fi){
	if (fd != -1 && (fd < 0 || !size)){
		if (fd >= 0){
			::close(fd);
		}
		return -EIO;
	}
	auto h = std::make_shared<Handle>();
	h->path = path;
	h->spool = fd;
	h->size = size.value_or(0);
	// an empty new file is put at its close too, so it starts changed
	h->dirty = fd >= 0 && *size == 0;
	const std::lock_guard held(mount()->lock);
	fi->fh = mount()->next_handle++;
	mount()->open.emplace(fi->fh, std::move(h));
	return 0;
}

// opened for writing, the current bytes, unless truncated, are copied into the handle's spool
int on_open(const char *path, fuse_file_info *fi){
	const std::string p = guild_path(path);
	if ((fi->flags & O_ACCMODE) == O_RDONLY){
		// which version is current now: the handle reads that one, removed or written over or not
		const Result<Answer> now = call(local::header("op", "open", "path", p));
		const int started = start(p, -1, std::nullopt, fi);
		if (started == 0 && now.ok()){
			handle(fi->fh)->version = local::whole(now.value().last, "version");
		}
		return started;
	}
	const int fd = new_spool();
	if (fd < 0){
		return -EIO;
	}
	if ((fi->flags & O_TRUNC) != 0){
		return start(p, fd, 0, fi);
	}
	return start(p, fd, spool_current(p, fd), fi);
}

int on_create(const char *path, mode_t /*mode*/, fuse_file_info *fi){
	const int fd = new_spool();
	return fd < 0 ? -EIO : start(guild_path(path), fd, 0, fi);
}

int on_write(const char * /*path*/, const char *buf, size_t size, off_t offset, fuse_file_info *fi){
	const auto h = handle(fi->fh);
	if (!h || h->spool < 0){
		return -EBADF;
	}
	const std::lock_guard held(h->lock);
	const auto at = static_cast<uint64_t>(offset);
	if (!write_at(h->spool, std::as_bytes(std::span(buf, size)), at)){
		return -EIO;
	}
	h->size = std::max(h->size.load(), at + size);
	h->dirty = true;
	return static_cast<int>(size);
}

// through a handle, its spool is cut; by path alone, the file is spooled, cut and put at once
int on_truncate(const char *path, off_t size, fuse_file_info *fi){
	const auto h = fi != nullptr ? handle(fi->fh) : nullptr;
	const auto wanted = static_cast<uint64_t>(size);
	if (h && h->spool >= 0){
		const std::lock_guard held(h->lock);
		if (::ftruncate(h->spool, size) != 0){
			return -EIO;
		}
		h->size = wanted;
		h->dirty = true;
		return 0;
	}
	const std::string p = guild_path(path);
	const int fd = new_spool();
	const bool cut = spool_current(p, fd).has_value() && ::ftruncate(fd, size) == 0;
	const int done = cut ? put_spool(p, fd, wanted) : -EIO;
	if (fd >= 0){
		::close(fd);
	}
	return done;
}

// each close(2) flushes: a changed spool is put, and a failure is close's error
int on_flush(const char * /*path*/, fuse_file_info *fi){
	const auto h = handle(fi->fh);
	if (!h || h->spool < 0){
		return 0;
	}
	const std::lock_guard held(h->lock);
	if (!h->dirty){
		return 0;
	}
	const int done = put_spool(h->path, h->spool, h->size);
	h->dirty = done != 0;
	return done;
}

int on_release(const char * /*path*/, fuse_file_info *fi){
	std::shared_ptr<Handle> h;
	{
		const std::lock_guard held(mount()->lock);
		const auto it = mount()->open.find(fi->fh);
		if (it == mount()->open.end()){
			return 0;
		}
		h = std::move(it->second);
		mount()->open.erase(it);
	}
	const std::lock_guard held(h->lock);
	if (h->spool >= 0){
		::close(h->spool);
	}
	return 0;
}

// an open handle of `p`, removed or renamed, does not bring the file back when it is closed
void forget_open(const std::string &p){
	const std::lock_guard held(mount()->lock);
	for (auto &[fh, h] : mount()->open){
		if (h->path == p){
			h->dirty = false;
		}
	}
}

int on_unlink(const char *path){
	const std::string p = guild_path(path);
	forget_open(p);
	const Result<Answer> removed = call(local::header("op", "rm", "path", p));
	if (!removed.ok()){
		complain(removed.error());
		return -EIO;
	}
	return 0;
}

// a file is renamed by the backend, with no byte moved; a folder made here is renamed
int on_rename(const char *from, const char *to, unsigned int /*flags*/){
	const std::string source = guild_path(from);
	// a folder with files is a prefix of many paths: mv then moves them one by one, as it does
	// across file systems
	const auto under = listing(source + "/");
	if (!under || !under->empty()){
		return under ? -EXDEV : -EIO;
	}
	{
		const std::lock_guard held(mount()->lock);
		if (mount()->folders.erase(source) != 0){
			mount()->folders.insert(guild_path(to));
			return 0;
		}
	}
	forget_open(source);
	const Result<Answer> moved = call(local::header("op", "rename", "from", source, "to", guild_path(to)));
	if (!moved.ok()){
		complain(moved.error());
		return -EIO;
	}
	return 0;
}

// a guild keeps no mode, owner or time of a file: setting one is taken and forgotten, so a copy
// that keeps them (cp -p) does not fail
int on_chmod(const char * /*path*/, mode_t /*mode*/, fuse_file_info * /*fi*/) { return 0; }
int on_chown(const char * /*path*/, uid_t /*uid*/, gid_t /*gid*/, fuse_file_info * /*fi*/) { return 0; }
int on_utimens(const char * /*path*/, const timespec * /*times*/, fuse_file_info * /*fi*/) { return 0; }

// folders are path prefixes: one exists once a file is under it, until then this mount remembers it
int on_mkdir(const char *path, mode_t /*mode*/){
	const std::lock_guard held(mount()->lock);
	mount()->folders.insert(guild_path(path));
	return 0;
}

int on_rmdir(const char *path){
	const std::string dir = guild_path(path);
	const auto files = listing(dir + "/");
	if (!files){
		return -EIO;
	}
	if (!files->empty()){
		return -ENOTEMPTY;
	}
	const std::lock_guard held(mount()->lock);
	mount()->folders.erase(dir);
	return 0;
}

}  // namespace

int main(int argc, char **argv){
	std::map<std::string, std::string> options{
		{"--state", ".guildfs"}, {"--class", "swarm"}, {"--spool", ""}};
	std::vector<char *> fuse_args{argv[0], const_cast<char *>("-f")};
	for (int i = 1; i < argc; ++i){
		if (options.contains(argv[i]) && i + 1 < argc){
			options[argv[i]] = argv[i + 1];
			++i;
		} else{
			fuse_args.push_back(argv[i]);
		}
	}
	if (argc < 2 || std::string_view(argv[1]) == "--help"){
		std::puts(
			"guildfs_mount [--state DIR] [--class swarm|archive|critical] [--spool DIR]\n"
			"              <mountpoint> [FUSE options]\n"
			"mounts a guild's files through the backend of DIR (.guildfs by default); stays in the\n"
			"foreground, unmount with fusermount3 -u");
		return argc < 2 ? 2 : 0;
	}
	const std::string &cls = options["--class"];
	if (cls != "swarm" && cls != "archive" && cls != "critical"){
		std::fprintf(stderr, "guildfs_mount: --class is swarm, archive or critical\n");
		return 2;
	}
	const std::string state = std::filesystem::absolute(options["--state"]).string();
	Result<net::Socket> first = connect_backend(state);
	if (!first.ok()){
		complain(first.error());
		return 1;
	}
	const std::string spool = options["--spool"].empty() ? state + "/spool" : options["--spool"];
	std::error_code ec;
	std::filesystem::create_directories(spool, ec);
	if (ec){
		std::fprintf(stderr, "guildfs_mount: --spool %s: %s\n", spool.c_str(), ec.message().c_str());
		return 1;
	}
	Mount m;
	m.state = state;
	m.storage_class = cls;
	m.spool_dir = spool;
	m.idle.push_back(first.value());
	fuse_operations ops{};
	ops.getattr = on_getattr;
	ops.readdir = on_readdir;
	ops.open = on_open;
	ops.create = on_create;
	ops.read = on_read;
	ops.write = on_write;
	ops.truncate = on_truncate;
	ops.flush = on_flush;
	ops.release = on_release;
	ops.unlink = on_unlink;
	ops.rename = on_rename;
	ops.chmod = on_chmod;
	ops.chown = on_chown;
	ops.utimens = on_utimens;
	ops.mkdir = on_mkdir;
	ops.rmdir = on_rmdir;
	const int done = fuse_main(static_cast<int>(fuse_args.size()), fuse_args.data(), &ops, &m);
	for (const net::Socket s : m.idle){
		net::close(s);
	}
	return done;
}
