// IStorageBackend persists one peer's units, named by content, owned by its node (Architecture §11.1)
// put refuses bytes whose id is not the ref's, keeps an intact copy (noting it was stored again) and
// replaces a damaged one; remove frees a unit only if last stored before `stored_before_us` (§11.3)
// read gives a range clipped at its end, unchecked: callers check pieces(); free_bytes never underflows
// stored_before names the units last stored before a time, for the purge's sweep (§11.3)
// scrub names damaged or unreadable units; const calls may overlap each other only, scrub may overlap all
#pragma once

#include <cstdint>
#include <vector>

#include "common/crypto.hpp"
#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

class IStorageBackend : public Interface{
public:
	[[nodiscard]] virtual Result<void> put(const UnitRef &ref, ByteView bytes) = 0;
	[[nodiscard]] virtual Result<Bytes> read(const UnitRef &ref, uint64_t offset, uint64_t size) const = 0;
	[[nodiscard]] virtual Result<UnitPieces> pieces(const UnitRef &ref) const = 0;
	[[nodiscard]] virtual Result<void> remove(const UnitRef &ref, uint64_t stored_before_us) = 0;
	[[nodiscard]] virtual uint64_t free_bytes() const = 0;
	[[nodiscard]] virtual Result<std::vector<UnitRef>> stored_before(uint64_t us) const = 0;
	[[nodiscard]] virtual Result<std::vector<UnitRef>> scrub() const = 0;
};

}  // namespace gfs
