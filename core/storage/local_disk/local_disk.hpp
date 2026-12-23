// LocalDisk: a file per unit (Architecture §11.1), named by its reference in hex, holding its
// encoded pieces (wire/unit_ref.hpp) then its bytes; durable writes leave the whole unit or none
// an intact unit is immutable, a damaged one is replaced by a new put, an unreadable one kept
// usage is recounted from the files at open; the directory is locked while open (`lock`)
// owned by the peer's node, one thread
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

#include "file/api.hpp"
#include "storage/api.hpp"

namespace gfs{

class LocalDisk final : public IStorageBackend{
	struct Private{
		explicit Private() = default;
	};

public:
	struct Usage{
		uint64_t capacity_bytes = 0;
		uint64_t used_bytes = 0;
	};

	[[nodiscard]] static Result<std::unique_ptr<LocalDisk>> open(std::filesystem::path root,
	                                                             uint64_t capacity_bytes);
	LocalDisk(Private /*passkey*/, std::filesystem::path root, Usage usage, FileLock lock)
		: root_(std::move(root)),
		  capacity_bytes_(usage.capacity_bytes),
		  used_bytes_(usage.used_bytes),
		  lock_(std::move(lock)) {}

	[[nodiscard]] Result<void> put(const UnitRef &ref, ByteView bytes) override;
	[[nodiscard]] Result<Bytes> read(const UnitRef &ref, uint64_t offset, uint64_t size) const override;
	[[nodiscard]] Result<UnitPieces> pieces(const UnitRef &ref) const override;
	[[nodiscard]] Result<void> remove(const UnitRef &ref, uint64_t stored_before_us) override;
	[[nodiscard]] uint64_t free_bytes() const override{
		return capacity_bytes_ > used_bytes_ ? capacity_bytes_ - used_bytes_ : 0;
	}
	[[nodiscard]] Result<std::vector<UnitRef>> stored_before(uint64_t us) const override;

	// units whose bytes no longer match their id or cannot be read, or an error if the directory
	// cannot be walked
	[[nodiscard]] Result<std::vector<UnitRef>> scrub() const override;

private:
	[[nodiscard]] std::filesystem::path path_of(const UnitRef &ref) const;
	// whether the stored unit matches its id, an error if it cannot be read
	[[nodiscard]] Result<bool> intact(const UnitRef &ref) const;
	// the unit files `wanted` picks, or an error if the directory cannot be walked
	[[nodiscard]] Result<std::vector<UnitRef>> units_where(
		const std::function<bool(const UnitRef &, const std::filesystem::path &)> &wanted) const;

	std::filesystem::path root_;
	uint64_t capacity_bytes_;
	uint64_t used_bytes_;
	FileLock lock_;  // held while open, so no other process writes these units
};

}  // namespace gfs
