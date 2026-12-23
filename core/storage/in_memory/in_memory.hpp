// InMemoryStorage: units in a map with a fixed capacity, for the smallest guild, tests and the
// simulator (Architecture §11.1); a scrub finds nothing, memory returns what was stored
// const calls may run on several threads at once
#pragma once

#include <cstdint>
#include <map>

#include "storage/api.hpp"

namespace gfs{

class InMemoryStorage final : public IStorageBackend{
public:
	explicit InMemoryStorage(uint64_t capacity_bytes);

	[[nodiscard]] Result<void> put(const UnitRef &ref, ByteView bytes) override;
	[[nodiscard]] Result<Bytes> read(const UnitRef &ref, uint64_t offset, uint64_t size) const override;
	[[nodiscard]] Result<UnitPieces> pieces(const UnitRef &ref) const override;
	[[nodiscard]] Result<void> remove(const UnitRef &ref, uint64_t stored_before_us) override;
	[[nodiscard]] uint64_t free_bytes() const override;
	[[nodiscard]] Result<std::vector<UnitRef>> stored_before(uint64_t us) const override;
	[[nodiscard]] Result<std::vector<UnitRef>> scrub() const override;

private:
	struct Unit{
		Bytes bytes;
		UnitPieces pieces;
		uint64_t stored_us = 0;  // last stored at
	};

	[[nodiscard]] Result<const Unit *> find(const UnitRef &ref) const;

	uint64_t capacity_bytes_;
	uint64_t used_bytes_ = 0;
	std::map<UnitRef, Unit> units_;
};

}  // namespace gfs
