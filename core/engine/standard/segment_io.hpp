// write and read path for one segment (Architecture §10.1). Write: codec, cipher, redundancy,
// placement, transport; sealing first lets a repairer rebuild units without a key (Tahoe-LAFS).
// Read: pieces from every holder at once, each checked against the unit's id (§5.3), then
// redundancy, cipher, codec. A range of an uncompressed replicated segment fetches only its pieces.
// Stateless.
#pragma once

#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "engine/api.hpp"

namespace gfs{

// chained put (Architecture §11.2): the writer signs the unit and holder list, so each holder checks
// the writer's WRITE, not the forwarder's. A unit goes in parts of at most CHAIN_PART_BYTES, in
// order. Wire: unit reference, writer's key, signature, chain (a blob), a u8 holder count, the
// holders, where the part starts and the unit's size (varints), the part's bytes. The answer to
// the last part is each holder's ack in order up to the first that did not store, a signature over
// the reference and its key (as Storm acks); to the others, nothing.
inline constexpr std::string_view CHAIN_DOMAIN = "guildfs chain";
inline constexpr std::string_view ACK_DOMAIN = "guildfs ack";

struct ChainPut{
	UnitRef ref;
	Credential writer;
	Signature signature{};
	std::vector<PeerId> holders;
	uint64_t offset = 0;  // of this part in the unit
	uint64_t size = 0;    // of the unit; unset, this part is all of it
	ByteView bytes;
};

[[nodiscard]] Bytes chain_message(const UnitRef &ref, std::span<const PeerId> holders);
[[nodiscard]] Bytes chain_ack(const KeyPair &holder, const UnitRef &ref);
[[nodiscard]] bool ack_valid(const UnitRef &ref, const PeerId &holder, ByteView ack);
[[nodiscard]] Bytes encode_chain_put(const ChainPut &put);
[[nodiscard]] Result<ChainPut> decode_chain_put(ByteView in);

struct SegmentWrite{
	LayerId layer;
	StorageClass storage_class = StorageClass::swarm;
	ByteView data;
};

// the units a segment's stored bytes split into and their ids; under a scheme that replicates,
// `units` is the one copy all units share
struct Encoded{
	std::vector<Bytes> units;
	std::vector<UnitId> ids;
	uint64_t stored_bytes = 0;
};

// a segment compressed, sealed and split, before any unit is sent, so a writer prepares the next
// segment while it stores this one
struct PreparedSegment{
	LayerId layer;
	StorageClass storage_class = StorageClass::swarm;
	uint64_t plain_bytes = 0;
	SegmentKey key;
	Encoded encoded;
};

[[nodiscard]] Result<PreparedSegment> prepare_segment(const Services &services, const SegmentWrite &write);
[[nodiscard]] Result<SegmentRecord> store_segment(const Services &services, const Topology &eligible,
                                                  const PreparedSegment &prepared);

// prepare_segment, then store_segment; returns the segment's manifest record. A target that
// refuses is replaced by the next of the write_spares spares placement chose.
[[nodiscard]] Result<SegmentRecord> write_segment(const Services &services, const Topology &eligible,
                                                  const SegmentWrite &write);

// `size` bytes at `offset` of the segment's plaintext, fewer at its end
struct SegmentRead{
	LayerId layer;
	const SegmentRecord *record = nullptr;
	uint64_t offset = 0;
	uint64_t size = UINT64_MAX;
};

[[nodiscard]] Result<Bytes> read_segment(const Services &services, const SegmentRead &read);

// a reader's cache: puts the unit of a replicated segment on `peer`, fetched and checked as a read
// is; refused for units that differ, since one of them would not restore the segment
[[nodiscard]] Result<UnitRef> cache_segment(const Services &s, const SegmentRead &read, const PeerId &peer);

// stores the units of `record` again from its stored bytes, needing no key, on the targets
// placement picks that `held` says lack them; returns `record` with the new holders
struct SegmentRepair{
	LayerId layer;
	StorageClass storage_class = StorageClass::swarm;
	const SegmentRecord *record = nullptr;
	std::function<bool(uint32_t unit, const PeerId &target)> held;
	PeerId reader{};  // the repairer: its own copy crosses no uplink
};

[[nodiscard]] Result<SegmentRecord> repair_segment(const Services &services, const Topology &eligible,
                                                   const SegmentRepair &repair);

// whether `holder` says it stores `ref`: its piece list, checked against the id, no piece fetched
[[nodiscard]] bool holds_unit(const Services &services, const UnitRef &ref, const PeerId &holder);

// an audit: whether `holder` serves piece `piece` (modulo the unit's pieces) of `ref` as its id
// commits to, the piece list checked against the id and the piece against its hash
[[nodiscard]] Result<void> audit_unit(const Services &services, const UnitRef &ref, const PeerId &holder,
                                      uint32_t piece);

}  // namespace gfs
