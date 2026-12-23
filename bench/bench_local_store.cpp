// LocalStore::put on a real disk: 1 KiB puts into a store already holding a given number of records,
// built by writing its saved form directly so filling it costs nothing; bytes written per put are
// what the process handed to write() (wchar of /proc/self/io); prints one JSON line
// usage: bench_local_store <directory> <records> <puts>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <string>

#include "common/clock.hpp"
#include "common/crypto.hpp"
#include "control/local_store/local_store.hpp"
#include "file/api.hpp"
#include "wire/bytes.hpp"

namespace{

constexpr size_t VALUE_SIZE = 1024;
constexpr double NS_PER_S = 1e9;

gfs::Bytes key_of(const std::string &prefix, uint64_t i){
	const std::string s = prefix + std::to_string(i);
	const auto bytes = std::as_bytes(std::span(s));
	return {bytes.begin(), bytes.end()};
}

// the saved form of a store with `records` keys of one 1 KiB value each and an empty layout
void write_store(const std::filesystem::path &file, uint64_t records){
	const gfs::Bytes value(VALUE_SIZE, std::byte{7});
	gfs::Bytes out;
	gfs::Writer w(out);
	w.u8(gfs::LOCAL_STORE_FORMAT);
	w.varint(records + 1);
	w.varint(records);
	for (uint64_t i = 1; i <= records; ++i){
		w.blob(key_of("old-", i));
		w.varint(1);
		w.varint(i);
		w.blob(value);
	}
	w.u64(0);
	w.varint(0);
	const gfs::Hash h = gfs::hash_bytes(out);
	w.fixed(std::as_bytes(std::span(h.bytes)));
	const std::array<gfs::ByteView, 1> parts{out};
	if (!gfs::replace_file(file, parts).ok() || !gfs::sync_directory(file.parent_path()).ok()){
		std::cerr << "cannot write " << file << "\n";
		std::exit(EXIT_FAILURE);  // NOLINT(concurrency-mt-unsafe): one thread, before the runs
	}
}

uint64_t written_bytes(){
	std::ifstream io("/proc/self/io");
	std::string name;
	uint64_t value = 0;
	while (io >> name >> value){
		if (name == "wchar:"){
			return value;
		}
	}
	return 0;
}

}  // namespace

int main(int argc, char **argv){
	if (argc != 4){
		std::cerr << "usage: bench_local_store <directory> <records> <puts>\n";
		return 2;
	}
	const std::filesystem::path dir = argv[1];
	const uint64_t records = std::stoull(argv[2]);
	const uint64_t puts = std::stoull(argv[3]);
	std::filesystem::remove_all(dir);
	std::filesystem::create_directories(dir);
	write_store(dir / "records", records);
	auto store = gfs::LocalStore::open(dir / "records").value();
	const gfs::Bytes value(VALUE_SIZE, std::byte{9});
	const uint64_t bytes_before = written_bytes();
	const uint64_t start = gfs::mono_ns();
	for (uint64_t i = 0; i < puts; ++i){
		if (!store->put(key_of("new-", i), value, {}).ok()){
			std::cerr << "put failed\n";
			return 1;
		}
	}
	const double seconds = static_cast<double>(gfs::mono_ns() - start) / NS_PER_S;
	const uint64_t bytes = written_bytes() - bytes_before;
	std::cout << R"({"records":)" << records << R"(,"puts":)" << puts << R"(,"puts_per_s":)"
			  << static_cast<double>(puts) / seconds << R"(,"bytes_per_put":)" << bytes / puts << "}\n";
	store.reset();
	std::filesystem::remove_all(dir);
	return 0;
}
