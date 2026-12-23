// a guild's throughput: PEERS loopback peers in this process, each with a local_disk store and
// quorum_store keepers, and CLIENTS threads each writing FILES files of FILE_MIB MiB as Archive, then
// reading all back; one JSON line per phase: bytes, seconds, MB/s, per-file latency median and p99
// scratch data on /dev/shm with a bounded total; `shared` 1 shares one Client, as the backend does
// usage: bench_guild [peers] [clients] [file_mib] [files] [cipher] [redundancy] [shared] [fetch] [tuning]
//                    [codec] [data: random or text]
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "config.hpp"
#include "engine/roles.hpp"
#include "net/api.hpp"

namespace fs = std::filesystem;

namespace{

constexpr uint64_t MAX_STORED_BYTES = 4 * gfs::GiB;  // all copies together, on tmpfs
constexpr uint32_t REPLICAS = 3;
constexpr double MB = 1e6;
constexpr double PERCENTILE_99 = 0.99;

struct Shape{
	uint32_t peers = 6;
	uint32_t clients = 4;
	uint64_t file_mib = 32;
	uint32_t files = 4;
	std::string cipher = "plain";
	std::string redundancy = "replication";
	bool shared = false;  // one Client for every thread
	std::string fetch = "dynamic";
	std::string tuning;  // lines of [tuning], separated by commas, for sweeps
	std::string codec = "raw";
	bool text = false;  // text-like data a codec compresses, else random bytes
};

Shape parse(int argc, char **argv){
	Shape s;
	const std::vector<std::string> a(argv + 1, argv + argc);
	const auto number = [&a](size_t i, auto fallback){
		return i < a.size() ? static_cast<decltype(fallback)>(std::stoull(a[i])) : fallback;
	};
	s.peers = number(0, s.peers);
	s.clients = number(1, s.clients);
	s.file_mib = number(2, s.file_mib);
	s.files = number(3, s.files);
	s.cipher = a.size() > 4 ? a[4] : s.cipher;
	s.redundancy = a.size() > 5 ? a[5] : s.redundancy;
	s.shared = a.size() > 6 && a[6] == "1";
	s.fetch = a.size() > 7 ? a[7] : s.fetch;
	s.tuning = a.size() > 8 ? a[8] : s.tuning;
	std::ranges::replace(s.tuning, ',', '\n');
	s.codec = a.size() > 9 ? a[9] : s.codec;
	s.text = a.size() > 10 && a[10] == "text";
	return s;
}

// the guildfs.ini every peer and client shares
std::string guildfs_ini(const Shape &s){
	return "[identity]\nseed = 5\n[redundancy]\narchive_replicas = " + std::to_string(REPLICAS) +
	       "\n[modules]\ncipher = " + s.cipher + "\nredundancy = " + s.redundancy + "\nfetch = " + s.fetch +
	       "\ncodec = " + s.codec + "\n[tuning]\n" + s.tuning + "\n";
}

std::string guild_toml(const Shape &s){
	const uint64_t capacity = MAX_STORED_BYTES;
	std::string t;
	for (uint32_t i = 0; i < s.peers; ++i){
		const std::string name = "p" + std::to_string(i);
		t += "[[peer]]\nname = \"" + name + "\"\nhost = \"127.0.0.1\"\nport = " + std::to_string(i + 1) +
		     "\nregion = " + std::to_string(i) + "\nowner = " + std::to_string(i) +
		     "\ncapacity = " + std::to_string(capacity) + "\nkeeper = true\n";
	}
	return t;
}

// times of every file of one phase, across clients, and the phase's own wall time
struct Phase{
	std::vector<double> file_s;
	double wall_s = 0.0;
	uint64_t bytes = 0;
	uint64_t stored_bytes = 0;  // what the peers hold after the phase, every copy
	bool ok = true;
};

double percentile(std::vector<double> v, double p){
	if (v.empty()){
		return 0.0;
	}
	const auto at = static_cast<size_t>(p * static_cast<double>(v.size() - 1));
	std::ranges::nth_element(v, v.begin() + static_cast<std::ptrdiff_t>(at));
	return v[at];
}

void print(const std::string &phase, const Shape &s, const Phase &r){
	std::cout << R"({"bench": "guild", "phase": ")" << phase << R"(", "peers": )" << s.peers
			  << R"(, "clients": )" << s.clients << R"(, "file_mib": )" << s.file_mib << R"(, "cipher": ")"
			  << s.cipher << R"(", "redundancy": ")" << s.redundancy << R"(", "shared": )"
			  << (s.shared ? "true" : "false") << R"(, "fetch": ")" << s.fetch << R"(", "codec": ")"
			  << s.codec << R"(", "text": )" << (s.text ? "true" : "false") << R"(, "stored_bytes": )"
			  << r.stored_bytes << R"(, "ok": )" << (r.ok ? "true" : "false") << R"(, "bytes": )" << r.bytes
			  << R"(, "seconds": )" << r.wall_s << R"(, "MBps": )"
			  << static_cast<double>(r.bytes) / r.wall_s / MB << R"(, "file_p50_s": )"
			  << percentile(r.file_s, 0.5) << R"(, "file_p99_s": )" << percentile(r.file_s, PERCENTILE_99)
			  << "}\n";
}

constexpr uint64_t ODD = 0x9E3779B97F4A7C15ULL;

// the next value of xorshift64
uint64_t next(uint64_t x){
	constexpr uint32_t A = 13;
	constexpr uint32_t B = 7;
	constexpr uint32_t C = 17;
	x ^= x << A;
	x ^= x >> B;
	return x ^ (x << C);
}

// pseudo-random bytes, different for every seed (xorshift64), so no two files share a unit and
// segments are cut where content says, as with real data
gfs::Bytes random_data(uint64_t size, uint64_t seed){
	gfs::Bytes out(size);
	uint64_t x = (seed + 1) * ODD;
	for (uint64_t i = 0; i < size; i += sizeof(x)){
		x = next(x);
		std::memcpy(out.data() + i, &x, std::min<uint64_t>(sizeof(x), size - i));
	}
	return out;
}

// text-like bytes: words of 2 to 9 letters from a vocabulary of 8192, drawn with a frequency close to
// 1/rank as in natural text (Zipf), each followed by a space
gfs::Bytes text_data(uint64_t size, uint64_t seed){
	constexpr uint64_t WORD_BITS = 14;
	constexpr uint64_t LETTERS = 26;
	constexpr uint32_t TOP = 40;
	constexpr uint32_t HIGH = 32;
	gfs::Bytes out;
	out.reserve(size);
	uint64_t x = (seed + 1) * ODD;
	while (out.size() < size){
		x = next(x);
		const uint64_t word = x % (uint64_t{1} << ((x >> HIGH) % WORD_BITS));
		for (uint64_t i = 0; i < 2 + word % 8 && out.size() < size; ++i){
			out.push_back(static_cast<std::byte>('a' + ((word + 1) * (i + 1) * ODD >> TOP) % LETTERS));
		}
		out.push_back(std::byte{' '});
	}
	out.resize(size);
	return out;
}

// what one client works on: its paths and, for writes, their data, made before the clock starts
struct Files{
	std::vector<std::string> paths;
	std::vector<gfs::Bytes> data;
};

using Work = bool (*)(gfs::Client &, const Shape &, const Files &files, uint32_t file);

bool write_one(gfs::Client &c, const Shape & /*s*/, const Files &files, uint32_t file){
	const gfs::ByteView data = files.data[file];
	const auto source = [data](uint64_t offset, std::span<std::byte> into) -> gfs::Result<void>{
		std::ranges::copy(data.subspan(offset, into.size()), into.begin());
		return {};
	};
	return c.put_from("archive", files.paths[file], data.size(), source).ok();
}

bool read_one(gfs::Client &c, const Shape &s, const Files &files, uint32_t file){
	const gfs::FileGet whole{.layer = gfs::CLIENT_LAYER, .path = files.paths[file]};
	const auto got = c.read(whole, [](gfs::ByteView) { return gfs::Result<void>{}; });
	return got.ok() && got.value().size == s.file_mib * gfs::MiB;
}

// every client's files, with their data if `with_data`
std::vector<Files> files_of(const Shape &s, bool with_data){
	std::vector<Files> out(s.clients);
	for (uint32_t c = 0; c < s.clients; ++c){
		for (uint32_t f = 0; f < s.files; ++f){
			out[c].paths.push_back("bench/" + std::to_string(c) + "/" + std::to_string(f));
			if (with_data){
				const uint64_t seed = uint64_t{c} * s.files + f;
				out[c].data.push_back(s.text ? text_data(s.file_mib * gfs::MiB, seed)
				                             : random_data(s.file_mib * gfs::MiB, seed));
			}
		}
	}
	return out;
}

// runs every client on its own thread, doing `work` on its files in turn; with shared, all threads
// call one Client
Phase run(std::vector<gfs::Client> &clients, const Shape &s, Work work){
	Phase out;
	const std::vector<Files> files = files_of(s, work == write_one);
	std::vector<std::vector<double>> times(s.clients);
	std::vector<char> oks(s.clients, 1);
	const auto start = std::chrono::steady_clock::now();
	std::vector<std::thread> threads;
	for (uint32_t c = 0; c < s.clients; ++c){
		threads.emplace_back([&, c]{
			bool ok = true;
			for (uint32_t f = 0; f < s.files; ++f){
				const auto t0 = std::chrono::steady_clock::now();
				ok = work(clients[s.shared ? 0 : c], s, files[c], f) && ok;
				times[c].push_back(
					std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
			}
			oks[c] = ok ? 1 : 0;
		});
	}
	for (std::thread &t : threads){
		t.join();
	}
	out.wall_s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	out.bytes = uint64_t{s.clients} * s.files * s.file_mib * gfs::MiB;
	out.ok = std::ranges::all_of(oks, [](char k) { return k == 1; });
	std::ranges::for_each(times,
	                      [&out](const auto &t) { out.file_s.insert(out.file_s.end(), t.begin(), t.end()); });
	return out;
}

// the value of a step that must work, or its error on stderr and the end of the run
template <typename T>
T must(gfs::Result<T> r, const char *step){
	if (!r.ok()){
		std::cerr << "bench_guild: " << step << ": " << r.error().message << "\n";
		std::exit(EXIT_FAILURE);  // NOLINT(concurrency-mt-unsafe): only main calls it, before threads
	}
	return std::move(r).value();
}

}  // namespace

int main(int argc, char **argv){
	const Shape s = parse(argc, argv);
	if (uint64_t{s.clients} * s.files * s.file_mib * gfs::MiB * REPLICAS > MAX_STORED_BYTES){
		std::cerr << "bench_guild: more than " << MAX_STORED_BYTES / gfs::GiB << " GiB stored\n";
		return EXIT_FAILURE;
	}
	const fs::path root = fs::path("/dev/shm") / ("gfs-bench-" + std::to_string(::getpid()));
	const gfs::Setup setup = must(gfs::parse_setup(guildfs_ini(s)), "guildfs.ini");
	gfs::GuildFile file = must(gfs::parse_guild_file(guild_toml(s), setup.config), "guild file");
	std::vector<std::unique_ptr<gfs::RunningPeer>> peers;
	// every port is in the file before a peer starts: one nothing listens on now
	for (gfs::PeerConfig &p : file.peers){
		const gfs::net::Socket probe = must(gfs::net::listen("127.0.0.1", 0), "port");
		p.port = gfs::net::local_port(probe);
		gfs::net::close(probe);
	}
	for (const gfs::PeerConfig &p : file.peers){
		const gfs::Machine machine{.peer = p.name, .data = (root / p.name).string()};
		peers.push_back(must(gfs::start_peer(file, machine), "peer"));
	}
	std::vector<gfs::Client> clients;
	for (uint32_t c = 0; c < (s.shared ? 1 : s.clients); ++c){
		clients.push_back(
			must(gfs::open_client(file, {.state = (root / ("c" + std::to_string(c))).string()}), "client"));
	}
	Phase written = run(clients, s, write_one);
	for (const auto &f : fs::recursive_directory_iterator(root)){
		written.stored_bytes += f.is_regular_file() ? f.file_size() : 0;
	}
	print("write", s, written);
	print("read", s, run(clients, s, read_one));
	clients.clear();
	peers.clear();
	std::error_code ec;
	fs::remove_all(root, ec);
	return EXIT_SUCCESS;
}
