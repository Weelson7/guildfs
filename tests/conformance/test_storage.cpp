// IStorageBackend conformance (Architecture §3, §11.1): every implementation is listed in
// implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "common/clock.hpp"
#include "common/crypto.hpp"
#include "storage/api.hpp"
#include "storage/in_memory/in_memory.hpp"
#include "storage/local_disk/local_disk.hpp"
#include "support/fixtures.hpp"
#include "support/scratch_dir.hpp"

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::IStorageBackend>(uint64_t capacity_bytes)> make;
};

// a LocalDisk in its own scratch directory, removed with it
class ScratchLocalDisk final : public gfs::IStorageBackend{
public:
	explicit ScratchLocalDisk(uint64_t capacity)
		: disk_(gfs::LocalDisk::open(dir_.path(), capacity).value()) {}
	[[nodiscard]] gfs::Result<void> put(const gfs::UnitRef &ref, gfs::ByteView bytes) override{
		return disk_->put(ref, bytes);
	}
	[[nodiscard]] gfs::Result<gfs::Bytes> read(const gfs::UnitRef &ref, uint64_t offset,
	                                           uint64_t size) const override{
		return disk_->read(ref, offset, size);
	}
	[[nodiscard]] gfs::Result<gfs::UnitPieces> pieces(const gfs::UnitRef &ref) const override{
		return disk_->pieces(ref);
	}
	[[nodiscard]] gfs::Result<void> remove(const gfs::UnitRef &ref, uint64_t before) override{
		return disk_->remove(ref, before);
	}
	[[nodiscard]] uint64_t free_bytes() const override { return disk_->free_bytes(); }
	[[nodiscard]] gfs::Result<std::vector<gfs::UnitRef>> stored_before(uint64_t us) const override{
		return disk_->stored_before(us);
	}
	[[nodiscard]] gfs::Result<std::vector<gfs::UnitRef>> scrub() const override { return disk_->scrub(); }

private:
	gfs::test::ScratchDir dir_;
	std::unique_ptr<gfs::LocalDisk> disk_;
};

std::vector<Implementation> implementations(){
	return {{"in_memory", [](uint64_t capacity) { return std::make_unique<gfs::InMemoryStorage>(capacity); }},
	        {"local_disk", [](uint64_t capacity) { return std::make_unique<ScratchLocalDisk>(capacity); }}};
}

gfs::UnitRef ref_of(const gfs::Bytes &bytes) { return gfs::UnitRef{.layer = {2}, .id = gfs::unit_id(bytes)}; }

gfs::Bytes whole(const gfs::IStorageBackend &storage, const gfs::Bytes &bytes){
	return storage.read(ref_of(bytes), 0, UINT64_MAX).value();
}

}  // namespace

TEST_CASE("storage conformance: read returns exactly what put stored, by range"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto storage = impl.make(4 * gfs::MiB);
		const gfs::Bytes a = gfs::test::pattern(gfs::PIECE_SIZE * 5 / 2, 1);
		const gfs::Bytes b = gfs::test::pattern(0);
		REQUIRE(storage->put(ref_of(a), a).ok());
		REQUIRE(storage->put(ref_of(b), b).ok());
		CHECK(whole(*storage, a) == a);
		CHECK(whole(*storage, b) == b);
		const gfs::Bytes tail = storage->read(ref_of(a), 2 * gfs::PIECE_SIZE, gfs::PIECE_SIZE).value();
		CHECK(tail == gfs::Bytes(a.begin() + 2 * gfs::PIECE_SIZE, a.end()));
		CHECK(storage->read(ref_of(a), a.size() + 1, 1).value().empty());
		const gfs::UnitPieces pieces = storage->pieces(ref_of(a)).value();
		CHECK(pieces.size == a.size());
		CHECK(pieces.hashes == gfs::piece_hashes(a));
		CHECK(storage->free_bytes() == 4 * gfs::MiB - a.size());
	}
}

TEST_CASE("storage conformance: a unit is its content, stored once"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto storage = impl.make(gfs::MiB);
		const gfs::Bytes a = gfs::test::pattern(100, 1);
		REQUIRE(storage->put(ref_of(a), a).ok());
		CHECK(storage->put(ref_of(a), a).ok());
		const auto other = storage->put(ref_of(a), gfs::test::pattern(100, 2));
		REQUIRE_FALSE(other.ok());
		CHECK(other.error().message.find(gfs::describe(ref_of(a))) != std::string::npos);
		CHECK(whole(*storage, a) == a);
		CHECK(storage->free_bytes() == gfs::MiB - 100);
		CHECK_FALSE(storage->pieces(ref_of(gfs::test::pattern(1))).ok());
	}
}

TEST_CASE("storage conformance: a scrub of intact units finds nothing, and changes nothing"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto storage = impl.make(gfs::MiB);
		CHECK(storage->scrub().value().empty());
		const gfs::Bytes a = gfs::test::pattern(100, 1);
		REQUIRE(storage->put(ref_of(a), a).ok());
		REQUIRE(storage->put(ref_of(gfs::test::pattern(0)), gfs::test::pattern(0)).ok());
		CHECK(storage->scrub().value().empty());
		CHECK(whole(*storage, a) == a);
		CHECK(storage->free_bytes() == gfs::MiB - 100);
	}
}

TEST_CASE("storage conformance: capacity is enforced and freed on remove"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto storage = impl.make(1000);
		const gfs::Bytes a = gfs::test::pattern(600);
		const gfs::Bytes b = gfs::test::pattern(401, 1);
		REQUIRE(storage->put(ref_of(a), a).ok());
		CHECK_FALSE(storage->put(ref_of(b), b).ok());
		CHECK(storage->free_bytes() == 400);
		REQUIRE(storage->remove(ref_of(a), gfs::wall_us() + 1).ok());
		CHECK(storage->free_bytes() == 1000);
		CHECK_FALSE(storage->read(ref_of(a), 0, 1).ok());
		CHECK_FALSE(storage->remove(ref_of(a), gfs::wall_us() + 1).ok());
		const gfs::Bytes full = gfs::test::pattern(1000, 2);
		CHECK(storage->put(ref_of(full), full).ok());
		CHECK(storage->free_bytes() == 0);
	}
}

TEST_CASE("storage conformance: a unit stored again since a removal's cutoff is kept"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto storage = impl.make(gfs::MiB);
		const gfs::Bytes a = gfs::test::pattern(100, 3);
		// a second back: file times come from a coarse clock, a few milliseconds behind
		const uint64_t before = gfs::wall_us() - 1'000'000;
		REQUIRE(storage->put(ref_of(a), a).ok());
		const auto kept = storage->remove(ref_of(a), before);
		REQUIRE_FALSE(kept.ok());
		CHECK(kept.error().message.find(gfs::STORED_AGAIN) != std::string::npos);
		CHECK(whole(*storage, a) == a);
		// and it is listed only among the units stored before a later time
		CHECK(storage->stored_before(before).value().empty());
		CHECK(storage->stored_before(gfs::wall_us() + 1'000'000).value() == std::vector{ref_of(a)});
	}
}
