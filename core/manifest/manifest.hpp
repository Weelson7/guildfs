// version manifests and tombstones (Architecture §5.2, §5.3, §11.3), immutable once the author signs
// approvals (Critical deletions) sign the same body plus their own time and chain
// author and approvers carry their chains (§6), which the reader checks, not this module
// canonical encoding: decode_manifest takes hostile input, and what it accepts re-encodes the same
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "common/crypto.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

// byte values travel in manifests: append only, never renumber
enum class ManifestKind : uint8_t { file = 0, tombstone = 1 };
enum class RedundancyKind : uint8_t { replication = 0, erasure = 1 };

struct RedundancySpec{
	RedundancyKind kind = RedundancyKind::replication;
	uint8_t data_units = 1;    // replicas, or data fragments under erasure coding
	uint8_t parity_units = 0;  // 0 for replication
	auto operator<=>(const RedundancySpec &) const = default;
};

// units per segment that a spec implies
[[nodiscard]] constexpr uint32_t unit_count(const RedundancySpec &spec){
	return uint32_t{spec.data_units} + uint32_t{spec.parity_units};
}

// a segment: replicas share one unit id, erasure-coded units each have their own. The plaintext hash
// is keyed under the layer's secret when sealed (Architecture §5.4), so it tells nothing without it.
struct SegmentRecord{
	uint64_t plain_bytes = 0;
	uint64_t stored_bytes = 0;
	Hash plaintext_hash;
	Bytes key;  // segment key wrapped under the layer's secret, empty when not sealed
	std::vector<UnitId> unit_ids;
	std::vector<PeerId> holders;  // holders[i] stored unit i when the version was written
};

struct Approval{
	PeerId approver;
	uint64_t timestamp_us = 0;  // signing time, the approver's chain is judged at it
	Bytes proof;                // the approver's chain, at most MAX_CHAIN_BYTES, signed too
	Signature signature{};
};

// who signs, and the chain proving what it holds (Architecture §6), at most MAX_CHAIN_BYTES
struct Signer{
	const KeyPair *key = nullptr;
	Bytes proof;
};

struct Manifest{
	ManifestKind kind = ManifestKind::file;
	LayerId layer;  // signed, so a manifest of one layer cannot be replayed in another
	std::string path;
	uint64_t version = 0;
	StorageClass storage_class = StorageClass::swarm;
	RedundancySpec redundancy;
	uint8_t codec_id = 0;
	std::vector<SegmentRecord> segments;  // empty for a tombstone
	uint64_t retention_s = 0;             // a tombstone's recovery period, 0 for a file
	PeerId author;
	Bytes author_proof;  // the author's chain
	uint64_t timestamp_us = 0;
	Signature signature{};
	std::vector<Approval> approvals;
};

// sets the author's key and chain and signs everything but the approvals
void sign_manifest(Manifest &manifest, const Signer &author);
[[nodiscard]] bool signed_by_author(const Manifest &manifest);

// adds an approval made at `timestamp_us`, one per approver in key order, refused past MAX_APPROVALS
[[nodiscard]] Result<void> approve(Manifest &manifest, const Signer &approver, uint64_t timestamp_us);
// the caller's check that an approver held APPROVE_CRITICAL_DELETE at its time (Architecture §11.3)
using ApproverCheck = std::function<Result<void>(const Approval &)>;

// latest time an approver signed validly and passed `entitled`, or 0
[[nodiscard]] uint64_t last_approval_us(const Manifest &manifest, const ApproverCheck &entitled);
// distinct approvers that signed validly and pass `entitled`
[[nodiscard]] size_t count_approvals(const Manifest &manifest, const ApproverCheck &entitled);
// at least `required` of them, the error names the first refusal
[[nodiscard]] Result<void> check_approvals(const Manifest &manifest, uint32_t required,
                                           const ApproverCheck &entitled);

[[nodiscard]] Bytes encode_manifest(const Manifest &manifest);
[[nodiscard]] Result<Manifest> decode_manifest(ByteView in);

}  // namespace gfs
