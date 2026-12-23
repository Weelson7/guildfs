// LocalDisk beyond the storage conformance suite: what survives a restart, what corruption looks
// like, and how each failing filesystem operation is reported
// failures come from real filesystem states: a directory where a file should be, unreadable or
// read-only directories
#include <doctest/doctest.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include "file/api.hpp"
#include "storage/local_disk/local_disk.hpp"
#include "support/faults.hpp"
#include "support/fixtures.hpp"
#include "support/os.hpp"
#include "support/scratch_dir.hpp"
#include "wire/unit_ref.hpp"

namespace fs = std::filesystem;

namespace{

// unit n holds 100 bytes of pattern n, unless `size` says otherwise
gfs::Bytes bytes(uint8_t n, size_t size = 100) { return gfs::test::pattern(size, n); }

gfs::UnitRef ref(uint8_t n, size_t size = 100){
	return gfs::UnitRef{.layer = {1}, .id = gfs::unit_id(bytes(n, size))};
}

gfs::Bytes whole(const gfs::LocalDisk &disk, const gfs::UnitRef &r){
	return disk.read(r, 0, UINT64_MAX).value();
}

// where LocalDisk keeps `r`: units/<the id's first two hex digits>/<encoded reference in hex>
fs::path unit_path(const fs::path &root, const gfs::UnitRef &r){
	gfs::Bytes encoded;
	gfs::encode_unit_ref(r, encoded);
	std::string name;
	for (const std::byte b : encoded){
		constexpr std::string_view hex = "0123456789abcdef";
		name += hex[std::to_integer<unsigned>(b) >> 4U];
		name += hex[std::to_integer<unsigned>(b) & 0xFU];
	}
	return root / "units" / name.substr(8, 2) / name;
}

void flip_last_byte(const fs::path &file){
	std::fstream f(file, std::ios::in | std::ios::out | std::ios::binary);
	f.seekg(-1, std::ios::end);
	const auto c = static_cast<char>(f.get());
	f.seekp(-1, std::ios::end);
	f.put(static_cast<char>(c ^ 1));
}

// permission bits keep out neither root nor anyone on Windows, so the cases that rely on them say
// so and stop
bool no_permission_bits() { return !gfs::test::permission_bits_apply(); }

}  // namespace

TEST_CASE("local_disk: units and usage survive a reopen; temporary files do not"){
	const gfs::test::ScratchDir dir;
	{
		auto disk = gfs::LocalDisk::open(dir.path(), gfs::MiB);
		REQUIRE(disk.ok());
		REQUIRE(disk.value()->put(ref(0, 1000), bytes(0, 1000)).ok());
		REQUIRE(disk.value()->put(ref(1, 24), bytes(1, 24)).ok());
	}
	const fs::path leftover = unit_path(dir.path(), ref(0, 1000)).parent_path() / "x.tmp";
	std::ofstream(leftover) << "half a unit";
	std::ofstream(dir.path() / "units" / "README") << "not a unit";
	std::ofstream(unit_path(dir.path(), ref(0, 1000)).parent_path() /
	              std::string(2 * gfs::UNIT_REF_SIZE, 'g'))
		<< "a name of the right length that is not hex";
	std::string half_hex(2 * gfs::UNIT_REF_SIZE, '0');
	half_hex[1] = 'g';
	std::ofstream(unit_path(dir.path(), ref(0, 1000)).parent_path() / half_hex) << "not hex either";
	// a unit file whose header does not decode counts its whole size
	fs::create_directories(unit_path(dir.path(), ref(5)).parent_path());
	std::ofstream(unit_path(dir.path(), ref(5))) << "tiny";
	{
		auto disk = gfs::LocalDisk::open(dir.path(), gfs::MiB);
		REQUIRE(disk.ok());
		CHECK(disk.value()->free_bytes() == gfs::MiB - 1024 - 4);
		CHECK(whole(*disk.value(), ref(0, 1000)) == bytes(0, 1000));
		CHECK_FALSE(fs::exists(leftover));
		CHECK(disk.value()->scrub().value() == std::vector<gfs::UnitRef>{ref(5)});
		// a second peer on the same directory is refused while the first holds it
		CHECK(gfs::LocalDisk::open(dir.path(), gfs::MiB).error().message.find("another process") !=
		      std::string::npos);
	}
	auto small = gfs::LocalDisk::open(dir.path(), 10);
	REQUIRE(small.ok());
	CHECK(small.value()->free_bytes() == 0);
}

TEST_CASE("local_disk: a flipped byte or a truncated file is found by a scrub, and repaired"){
	const gfs::test::ScratchDir dir;
	auto disk = gfs::LocalDisk::open(dir.path(), gfs::MiB).value();
	REQUIRE(disk->put(ref(0), bytes(0)).ok());
	REQUIRE(disk->put(ref(1), bytes(1)).ok());
	flip_last_byte(unit_path(dir.path(), ref(0)));
	CHECK(whole(*disk, ref(0)) != bytes(0));  // read() leaves checking to the reader
	CHECK(disk->scrub().value() == std::vector<gfs::UnitRef>{ref(0)});
	// a damaged unit is stored again: that is repair
	REQUIRE(disk->put(ref(0), bytes(0)).ok());
	CHECK(whole(*disk, ref(0)) == bytes(0));
	CHECK(disk->free_bytes() == gfs::MiB - 200);
	fs::resize_file(unit_path(dir.path(), ref(1)), 5);
	const auto truncated = disk->pieces(ref(1));
	REQUIRE_FALSE(truncated.ok());
	CHECK(truncated.error().message.find("corrupt") != std::string::npos);
	CHECK_FALSE(disk->read(ref(1), 0, 1).ok());
	CHECK(disk->scrub().value().size() == 1);
	REQUIRE(disk->remove(ref(1), UINT64_MAX).ok());
	CHECK_FALSE(disk->pieces(ref(1)).ok());
}

TEST_CASE("local_disk: an empty file, a size past any unit and a body cut short are damage"){
	const gfs::test::ScratchDir dir;
	auto disk = gfs::LocalDisk::open(dir.path(), gfs::MiB).value();
	for (const uint8_t n : {uint8_t{0}, uint8_t{1}, uint8_t{2}}){
		REQUIRE(disk->put(ref(n), bytes(n)).ok());
	}
	std::ofstream(unit_path(dir.path(), ref(0)), std::ios::trunc).flush();
	const gfs::Bytes huge = gfs::encode_pieces({.size = gfs::MAX_UNIT_BYTES + 1, .hashes = {}});
	const std::array<gfs::ByteView, 1> parts{huge};
	REQUIRE(gfs::replace_file(unit_path(dir.path(), ref(1)), parts).ok());
	fs::resize_file(unit_path(dir.path(), ref(2)), fs::file_size(unit_path(dir.path(), ref(2))) - 1);
	CHECK(disk->scrub().value().size() == 3);
	CHECK(disk->pieces(ref(0)).error().message.find("truncated") != std::string::npos);
	CHECK(disk->pieces(ref(1)).error().message.find("truncated") != std::string::npos);
	CHECK(disk->pieces(ref(2)).ok());
}

TEST_CASE("local_disk: a failing write is reported, leaves nothing behind and counts nothing"){
	const gfs::test::ScratchDir dir;
	auto disk = gfs::LocalDisk::open(dir.path(), gfs::MiB).value();
	CHECK(disk->put(ref(0, 2 * gfs::MiB), bytes(0, 2 * gfs::MiB)).error().message.find("free") !=
	      std::string::npos);
	if (no_permission_bits()){
		MESSAGE("no permission bits for this process: permission cases skipped");
		return;
	}
	REQUIRE(disk->put(ref(0), bytes(0)).ok());
	const fs::path fanout = unit_path(dir.path(), ref(0)).parent_path();
	fs::permissions(fanout, fs::perms::owner_read | fs::perms::owner_exec);
	const gfs::UnitRef neighbour = gfs::UnitRef{.layer = {2}, .id = ref(0).id};  // same fanout
	const auto blocked = disk->put(neighbour, bytes(0));
	fs::permissions(fanout, fs::perms::owner_all);
	REQUIRE_FALSE(blocked.ok());
	CHECK(blocked.error().message.find("cannot create") != std::string::npos);
	CHECK(std::distance(fs::directory_iterator(fanout), fs::directory_iterator{}) == 1);
	CHECK(disk->free_bytes() == gfs::MiB - 100);
}

TEST_CASE("local_disk: an unreadable unit, an unremovable unit and an unscannable root"){
	const gfs::test::ScratchDir dir;
	auto disk = gfs::LocalDisk::open(dir.path(), gfs::MiB).value();
	fs::create_directories(unit_path(dir.path(), ref(0)));
	const auto unreadable = disk->pieces(ref(0));
	REQUIRE_FALSE(unreadable.ok());
	// Linux opens a directory and fails to read it, Windows fails to open it
	const std::string &why = unreadable.error().message;
	CHECK((why.find("cannot read") != std::string::npos || why.find("cannot open") != std::string::npos));
	CHECK_FALSE(disk->put(ref(0), bytes(0)).ok());
	if (no_permission_bits()){
		MESSAGE("no permission bits for this process: permission cases skipped");
		return;
	}
	REQUIRE(disk->put(ref(1), bytes(1)).ok());
	fs::permissions(unit_path(dir.path(), ref(1)), fs::perms::none);
	CHECK(disk->read(ref(1), 0, 1).error().message.find("cannot open") != std::string::npos);
	// it may well be intact, so a put must not replace it
	CHECK(disk->put(ref(1), bytes(1)).error().message.find("so it is kept") != std::string::npos);
	// a scrub cannot vouch for it either, nor for the directory standing where ref(0) belongs
	CHECK(disk->scrub().value().size() == 2);
	CHECK(fs::exists(unit_path(dir.path(), ref(1))));
	const fs::path fanout = unit_path(dir.path(), ref(1)).parent_path();
	fs::permissions(fanout, fs::perms::owner_read | fs::perms::owner_exec);
	CHECK(disk->remove(ref(1), UINT64_MAX).error().message.find("cannot remove") != std::string::npos);
	CHECK(disk->free_bytes() == gfs::MiB - 100);
	fs::permissions(fanout, fs::perms::none);
	const auto scrubbed = disk->scrub();
	REQUIRE_FALSE(scrubbed.ok());
	CHECK(scrubbed.error().message.find("cannot walk") != std::string::npos);
	disk.reset();
	const auto scan = gfs::LocalDisk::open(dir.path(), gfs::MiB);
	REQUIRE_FALSE(scan.ok());
	CHECK(scan.error().message.find("cannot scan") != std::string::npos);
	fs::permissions(fanout, fs::perms::owner_all);
}

TEST_CASE("local_disk: a fanout that cannot be made or flushed, and a date before 1970"){
	const gfs::test::ScratchDir dir;
	auto disk = gfs::LocalDisk::open(dir.path(), gfs::MiB).value();
	// flushing a new fanout into units/ is the first fsync of a put
	if (const gfs::test::Faults faults; faults.fail_next(gfs::test::Syscall::fsync, EIO)){
		CHECK(disk->put(ref(1), bytes(1)).error().message.find("cannot create") != std::string::npos);
	}
	// a unit dated before the epoch cannot be shown to be older than anything: it is kept
	REQUIRE(disk->put(ref(2), bytes(2)).ok());
	const auto long_ago = std::chrono::sys_seconds(std::chrono::seconds(-100));
	std::error_code dated;
	fs::last_write_time(unit_path(dir.path(), ref(2)), std::chrono::file_clock::from_sys(long_ago), dated);
	if (dated){
		MESSAGE("no file dates before 1970 here (MinGW's std::filesystem): check skipped");
	} else{
		CHECK(disk->remove(ref(2), UINT64_MAX).error().message.find("kept") != std::string::npos);
	}
	if (no_permission_bits()){
		MESSAGE("no permission bits for this process: permission case skipped");
		return;
	}
	const fs::path units = dir.path() / "units";
	fs::permissions(units, fs::perms::owner_read | fs::perms::owner_exec);
	CHECK(disk->put(ref(3), bytes(3)).error().message.find("cannot create") != std::string::npos);
	fs::permissions(units, fs::perms::owner_all);
}

TEST_CASE("local_disk: opening under a regular file fails, naming the path"){
	const gfs::test::ScratchDir dir;
	std::ofstream(dir.path() / "file") << "x";
	const auto r = gfs::LocalDisk::open(dir.path() / "file", gfs::MiB);
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("cannot create") != std::string::npos);
	CHECK(r.error().message.find("file") != std::string::npos);
}

TEST_CASE("local_disk: a file where a fanout directory belongs is an error, not a crash"){
	const gfs::test::ScratchDir dir;
	auto disk = gfs::LocalDisk::open(dir.path(), gfs::MiB).value();
	std::ofstream(unit_path(dir.path(), ref(0)).parent_path()) << "not a directory";
	const auto r = disk->put(ref(0), bytes(0));
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("cannot create") != std::string::npos);
	CHECK(disk->free_bytes() == gfs::MiB);
}
