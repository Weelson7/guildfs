// IControlPlaneBackend holds the guild's shared metadata with no leader (Architecture §13): the
// versioned layout, and per-path records kept as multi-value registers (Dynamo, Garage).
// Every implementation never loses an acknowledged put, keeps puts that did not see each other as
// siblings, lets a put whose context covers every sibling replace them, and never lowers the epoch.
#pragma once

#include <cstdint>
#include <vector>

#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

struct Versioned{
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	std::vector<Bytes> siblings{};  // concurrent values, in byte order; empty for an unknown key
	Bytes context;                  // opaque causal context covering every sibling
	// false when fewer replicas than a quorum answered: the read may be stale, and a put with this
	// context keeps what it missed as siblings, so nothing is lost
	bool complete = true;
};

// which records a scan reads: those of the keys starting with `prefix`, from the first key after
// `after`, until they pass `budget` bytes
struct ScanFrom{
	ByteView prefix;
	ByteView after{};  // NOLINT(readability-redundant-member-init): GCC's -Wmissing-field-initializers
	uint64_t budget = UINT64_MAX;
};

struct Scanned{
	Bytes key;
	Versioned record;
};

struct Scan{
	std::vector<Scanned> records;  // in key order
	// false when too few replicas answered to be sure every stored key is listed
	bool complete = true;
	bool more = false;  // it stopped at the budget: keys after the last one were not read
};

class IControlPlaneBackend : public Interface{
public:
	[[nodiscard]] virtual Topology layout() const = 0;
	// accepted only if `next.epoch` is above the current layout's
	[[nodiscard]] virtual Result<void> publish_layout(const Topology &next) = 0;
	[[nodiscard]] virtual Result<Versioned> get(ByteView key) = 0;
	// stores `value` as the successor of what `context` covers; an empty context covers nothing
	[[nodiscard]] virtual Result<void> put(ByteView key, ByteView value, ByteView context) = 0;
	// every key under a prefix that holds a value, with its record, as one get of each would read it
	[[nodiscard]] virtual Result<Scan> scan(const ScanFrom &from) = 0;
};

}  // namespace gfs
