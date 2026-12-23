#include "storage/local_disk/local_disk.hpp"

#include <array>
#include <chrono>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "common/crypto.hpp"
#include "file/api.hpp"
#include "wire/bytes.hpp"
#include "wire/unit_ref.hpp"

namespace gfs{

namespace{

namespace fs = std::filesystem;

constexpr std::string_view UNITS_DIR = "units";
constexpr std::string_view LOCK_FILE = "lock";
// units/<the id's first two hex digits>/<name>, the layer comes first in the name
constexpr size_t FANOUT_AT = 2 * sizeof(uint32_t);
constexpr size_t FANOUT_CHARS = 2;

Error prefixed(const Error &error) { return Error{"local_disk: " + error.message}; }

// the reference a unit file's name encodes, or an error for any other file
Result<UnitRef> ref_of(std::string_view name){
	const std::optional<Bytes> encoded = from_hex(name);
	if (!encoded || encoded->size() != UNIT_REF_SIZE){
		return Error{"local_disk: " + std::string(name) + " is not a unit file"};
	}
	return decode_unit_ref(*encoded);
}

constexpr uint64_t MAX_HEADER_BYTES = MAX_VARINT_BYTES + ID_SIZE * MAX_UNIT_PIECES;

// the pieces a unit file starts with, and how many bytes they take
struct Header{
	UnitPieces pieces;
	uint64_t length = 0;
};

Result<Header> header_in(ByteView file, const UnitRef &ref){
	Reader r(file);
	const uint64_t size = r.varint();
	const uint64_t length = r.position() + ID_SIZE * ((size + PIECE_SIZE - 1) / PIECE_SIZE);
	Result<UnitPieces> pieces = r.ok() && size <= MAX_UNIT_BYTES && length <= file.size()
	                                ? decode_pieces(file.first(length), ref.id)
	                                : Result<UnitPieces>(Error{"its header is truncated"});
	return pieces.ok() ? Result<Header>(Header{.pieces = std::move(pieces).value(), .length = length})
	                   : Error{"local_disk: " + describe(ref) + " is corrupt: " + pieces.error().message};
}

Result<Header> header_of(const fs::path &path, const UnitRef &ref){
	const Result<Bytes> head = read_file(path, 0, MAX_HEADER_BYTES);
	return head.ok() ? header_in(head.value(), ref) : Result<Header>(prefixed(head.error()));
}

// unit bytes a file accounts for: its unit's size, or the whole file if its header is damaged
uint64_t unit_bytes(const fs::path &path, const UnitRef &ref){
	const Result<Header> header = header_of(path, ref);
	std::error_code ec;
	const uintmax_t size = header.ok() ? header.value().pieces.size : fs::file_size(path, ec);
	return ec ? 0 : size;
}

// when the unit file at `path` was last stored: its modification time, or never if it cannot be read
uint64_t stored_us(const fs::path &path){
	std::error_code ec;
	const auto stored = std::chrono::file_clock::to_sys(fs::last_write_time(path, ec));
	const auto us = std::chrono::duration_cast<std::chrono::microseconds>(stored.time_since_epoch());
	return ec || us.count() < 0 ? UINT64_MAX : static_cast<uint64_t>(us.count());
}

// whether the unit's file is there
Result<void> present(const fs::path &path, const UnitRef &ref){
	std::error_code ec;
	if (!fs::exists(path, ec)){
		return Error{"local_disk: " + describe(ref) +
		             (ec ? " cannot be looked up: " + ec.message() : " is not stored here")};
	}
	return {};
}

// a new fanout directory is flushed into units/, so the unit's path survives a crash too
Result<void> write_unit(const fs::path &path, ByteView header, ByteView bytes){
	std::error_code ec;
	const fs::path fanout = path.parent_path();
	const bool created = fs::create_directory(fanout, ec);
	const Result<void> synced = created ? sync_directory(fanout.parent_path()) : Result<void>{};
	if (ec || !synced.ok()){
		return Error{"local_disk: cannot create " + fanout.string() + ": " +
		             (ec ? ec.message() : synced.error().message)};
	}
	const Result<void> written = replace_file(path, std::array<ByteView, 2>{header, bytes});
	return written.ok() ? Result<void>{} : prefixed(written.error());
}

}  // namespace

// locks the directory, recounts usage, and removes temporary files a crash left, which no other
// process can be writing while the lock is held
Result<std::unique_ptr<LocalDisk>> LocalDisk::open(fs::path root, uint64_t capacity_bytes){
	std::error_code ec;
	const fs::path units = root / UNITS_DIR;
	fs::create_directories(units, ec);
	if (ec){
		return Error{"local_disk: cannot create " + units.string() + ": " + ec.message()};
	}
	Result<FileLock> lock = FileLock::acquire(root / LOCK_FILE);
	if (!lock.ok()){
		return prefixed(lock.error());
	}
	uint64_t used = 0;
	for (auto it = fs::recursive_directory_iterator(units, ec); !ec && it != fs::end(it); it.increment(ec)){
		if (!it->is_regular_file(ec)){
			continue;
		}
		if (it->path().extension() == TEMP_SUFFIX){
			fs::remove(it->path(), ec);
		} else if (const Result<UnitRef> ref = ref_of(it->path().filename().string()); ref.ok()){
			used += unit_bytes(it->path(), ref.value());
		}
	}
	if (ec){
		return Error{"local_disk: cannot scan " + units.string() + ": " + ec.message()};
	}
	return std::make_unique<LocalDisk>(Private{}, std::move(root),
	                                   Usage{.capacity_bytes = capacity_bytes, .used_bytes = used},
	                                   std::move(lock).value());
}

fs::path LocalDisk::path_of(const UnitRef &ref) const{
	Bytes encoded;
	encode_unit_ref(ref, encoded);
	const std::string name = to_hex(encoded);
	return root_ / UNITS_DIR / name.substr(FANOUT_AT, FANOUT_CHARS) / name;
}

// a header that does not decode is damage, a file that cannot be read may well be intact
Result<bool> LocalDisk::intact(const UnitRef &ref) const{
	const Result<Bytes> file = read_file(path_of(ref));
	if (!file.ok()){
		return prefixed(file.error());
	}
	const Result<Header> header = header_in(file.value(), ref);
	const ByteView body = header.ok() ? ByteView(file.value()).subspan(header.value().length) : ByteView{};
	return header.ok() && body.size() == header.value().pieces.size &&
	       piece_hashes(body) == header.value().pieces.hashes;
}

// a unit already there is kept if intact, kept with an error if unreadable, replaced if damaged;
// usage counts a new unit once renamed into place, the directory flush comes last
Result<void> LocalDisk::put(const UnitRef &ref, ByteView bytes){
	const UnitPieces pieces{.size = bytes.size(), .hashes = piece_hashes(bytes)};
	if (unit_id(pieces.size, pieces.hashes) != ref.id){
		return Error{"local_disk: " + describe(ref) + ": the bytes do not match the id"};
	}
	const fs::path path = path_of(ref);
	std::error_code ec;
	const bool present = fs::exists(fs::symlink_status(path, ec));
	const Result<bool> kept = present ? intact(ref) : Result<bool>(false);
	if (!kept.ok()){
		return Error{"local_disk: " + describe(ref) +
		             " is stored but unreadable, so it is kept: " + kept.error().message};
	}
	if (kept.value()){
		fs::last_write_time(path, fs::file_time_type::clock::now(), ec);  // stored again
		const Error failed{"local_disk: cannot mark " + describe(ref) + " stored again: " + ec.message()};
		return ec ? Result<void>(failed) : Result<void>{};
	}
	const uint64_t replaced = present ? unit_bytes(path, ref) : 0;
	const uint64_t room = free_bytes() + replaced;
	if (bytes.size() > room){
		return Error{"local_disk: " + describe(ref) + " needs " + std::to_string(bytes.size()) + " bytes, " +
		             std::to_string(room) + " free"};
	}
	GFS_TRY(write_unit(path, encode_pieces(pieces), bytes));
	used_bytes_ = used_bytes_ - std::min(used_bytes_, replaced) + bytes.size();
	return sync_directory(path.parent_path());
}

Result<UnitPieces> LocalDisk::pieces(const UnitRef &ref) const{
	const fs::path path = path_of(ref);
	const Result<void> there = present(path, ref);
	Result<Header> header = there.ok() ? header_of(path, ref) : Result<Header>(there.error());
	return header.ok() ? Result<UnitPieces>(std::move(header).value().pieces)
	                   : Result<UnitPieces>(header.error());
}

Result<Bytes> LocalDisk::read(const UnitRef &ref, uint64_t offset, uint64_t size) const{
	const Result<UnitPieces> unit = pieces(ref);
	GFS_TRY(unit);
	const uint64_t start = std::min(offset, unit.value().size);
	const uint64_t header = encode_pieces(unit.value()).size();
	return read_file(path_of(ref), header + start, std::min(size, unit.value().size - start));
}

Result<void> LocalDisk::remove(const UnitRef &ref, uint64_t stored_before_us){
	const fs::path path = path_of(ref);
	GFS_TRY(present(path, ref));
	if (stored_us(path) >= stored_before_us){
		return Error{"local_disk: " + describe(ref) + " was " + std::string(STORED_AGAIN) + "; kept"};
	}
	std::error_code ec;
	const uint64_t size = unit_bytes(path, ref);
	fs::remove(path, ec);
	if (ec){
		return Error{"local_disk: cannot remove " + path.string() + ": " + ec.message()};
	}
	used_bytes_ -= std::min(used_bytes_, size);
	// flushed, so a crash cannot bring back a unit a purge has freed
	return sync_directory(path.parent_path());
}

Result<std::vector<UnitRef>> LocalDisk::units_where(
	const std::function<bool(const UnitRef &, const fs::path &)> &wanted) const{
	std::vector<UnitRef> out;
	std::error_code ec;
	auto it = fs::recursive_directory_iterator(root_ / UNITS_DIR, ec);
	for (; !ec && it != fs::end(it); it.increment(ec)){
		const Result<UnitRef> ref = ref_of(it->path().filename().string());
		if (ref.ok() && wanted(ref.value(), it->path())){
			out.push_back(ref.value());
		}
	}
	return ec ? Error{"local_disk: cannot walk " + (root_ / UNITS_DIR).string() + ": " + ec.message()}
	          : Result<std::vector<UnitRef>>(std::move(out));
}

Result<std::vector<UnitRef>> LocalDisk::stored_before(uint64_t us) const{
	return units_where([us](const UnitRef &, const fs::path &path) { return stored_us(path) < us; });
}

Result<std::vector<UnitRef>> LocalDisk::scrub() const{
	return units_where([this](const UnitRef &ref, const fs::path &path){
		const Result<bool> ok = intact(ref);
		return ok.ok() ? !ok.value() : fs::exists(path);
	});
}

}  // namespace gfs
