// version vectors (Dynamo, DeCandia et al., SOSP 2007; Architecture §13.2): one counter per writer,
// the past of a path record version, which tells what that version covers
// canonical encoding: entries in key order, no zero or maximal counters, at most MAX_VECTOR_ENTRIES
#pragma once

#include <cstdint>
#include <map>

#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

class VersionVector{
public:
	// raises `writer`'s counter to at least `counter`; refused, unchanged, for a new writer in a full
	// vector (other peers can cause it) or for the maximal counter, which no encoding holds
	[[nodiscard]] Result<void> raise(const PeerId &writer, uint64_t counter);
	// refused, unchanged, if the union would exceed MAX_VECTOR_ENTRIES
	[[nodiscard]] Result<void> merge(const VersionVector &other);
	[[nodiscard]] uint64_t counter(const PeerId &writer) const;
	bool operator==(const VersionVector &) const = default;

	[[nodiscard]] Bytes encode() const;
	[[nodiscard]] static Result<VersionVector> decode(ByteView in);

private:
	std::map<PeerId, uint64_t> counters_;
};

}  // namespace gfs
