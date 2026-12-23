#include "storage/in_memory/in_memory.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include "common/clock.hpp"

namespace gfs{

InMemoryStorage::InMemoryStorage(uint64_t capacity_bytes) : capacity_bytes_(capacity_bytes) {}

Result<void> InMemoryStorage::put(const UnitRef &ref, ByteView bytes){
	UnitPieces pieces{.size = bytes.size(), .hashes = piece_hashes(bytes)};
	if (unit_id(pieces.size, pieces.hashes) != ref.id){
		return Error{"in_memory: " + describe(ref) + ": the bytes do not match the id"};
	}
	const auto it = units_.find(ref);
	if (it != units_.end()){
		it->second.stored_us = wall_us();  // memory does not decay, the copy is intact
		return {};
	}
	if (bytes.size() > free_bytes()){
		return Error{"in_memory: " + describe(ref) + " needs " + std::to_string(bytes.size()) + " bytes, " +
		             std::to_string(free_bytes()) + " free"};
	}
	units_.emplace(ref, Unit{.bytes = Bytes(bytes.begin(), bytes.end()),
	                         .pieces = std::move(pieces),
	                         .stored_us = wall_us()});
	used_bytes_ += bytes.size();
	return {};
}

Result<const InMemoryStorage::Unit *> InMemoryStorage::find(const UnitRef &ref) const{
	const auto it = units_.find(ref);
	return it == units_.end()
	           ? Result<const Unit *>(Error{"in_memory: " + describe(ref) + " is not stored here"})
	           : Result<const Unit *>(&it->second);
}

Result<Bytes> InMemoryStorage::read(const UnitRef &ref, uint64_t offset, uint64_t size) const{
	const Result<const Unit *> unit = find(ref);
	GFS_TRY(unit);
	const Bytes &bytes = unit.value()->bytes;
	const uint64_t start = std::min<uint64_t>(offset, bytes.size());
	const uint64_t length = std::min<uint64_t>(size, bytes.size() - start);
	return Bytes(bytes.begin() + static_cast<std::ptrdiff_t>(start),
	             bytes.begin() + static_cast<std::ptrdiff_t>(start + length));
}

Result<UnitPieces> InMemoryStorage::pieces(const UnitRef &ref) const{
	const Result<const Unit *> unit = find(ref);
	return unit.ok() ? Result<UnitPieces>(unit.value()->pieces) : Result<UnitPieces>(unit.error());
}

Result<void> InMemoryStorage::remove(const UnitRef &ref, uint64_t stored_before_us){
	const auto it = units_.find(ref);
	if (it == units_.end()){
		return Error{"in_memory: " + describe(ref) + " is not stored here"};
	}
	if (it->second.stored_us >= stored_before_us){
		return Error{"in_memory: " + describe(ref) + " was " + std::string(STORED_AGAIN) + "; kept"};
	}
	used_bytes_ -= it->second.bytes.size();
	units_.erase(it);
	return {};
}

uint64_t InMemoryStorage::free_bytes() const { return capacity_bytes_ - used_bytes_; }

Result<std::vector<UnitRef>> InMemoryStorage::stored_before(uint64_t us) const{
	std::vector<UnitRef> out;
	for (const auto &[ref, unit] : units_){
		if (unit.stored_us < us){
			out.push_back(ref);
		}
	}
	return out;
}

Result<std::vector<UnitRef>> InMemoryStorage::scrub() const { return std::vector<UnitRef>{}; }

}  // namespace gfs
