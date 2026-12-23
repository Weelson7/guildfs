// the guild's charter (Architecture 0.1): its promises and roles, sealed by a quorum of founders
// the cluster map: every member computes placement and quorums from the same one, without agreement
// a charter replaces the one before it when a quorum of that one's founders sealed it
// canonical encoding with every list sorted, so two members hash the same charter the same
#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "common/config.hpp"
#include "common/crypto.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

// a keeper, and the failure domains the founders vouch it belongs to
struct CharterKeeper{
	PeerId key;
	uint32_t owner = 0;
	uint32_t region = 0;
	auto operator<=>(const CharterKeeper &) const = default;
};

struct Charter{
	uint64_t version = 1;
	Hash guild;           // the guild's name: hash of the [guild] root key
	uint32_t quorum = 1;  // founders that must seal the charter after this one
	std::vector<PeerId> founders;
	std::vector<CharterKeeper> keepers;
	std::vector<PeerId> deciders;
	std::array<uint32_t, STORAGE_CLASSES> replicas{};
	uint32_t erasure_data = 0;
	uint32_t erasure_parity = 0;
	uint32_t critical_approvals = 0;
	uint32_t repair_delay_archive_s = 0;
	uint32_t repair_delay_critical_s = 0;
	std::vector<std::string> formats;  // what every member shares, as "module=implementation"
	bool operator==(const Charter &) const = default;
};

// one founder's signature over a charter
struct Seal{
	PeerId founder;
	Signature signature{};
};

// a charter with the seals it was accepted on, as a member keeps it
struct SealedCharter{
	Charter charter;
	std::vector<Seal> seals;
};

// canonical encoding the founders seal: u8 CHARTER_FORMAT, then the fields in declared order, each
// list a u8 count and sorted entries, each format a blob; decoding takes only what encoding writes
inline constexpr uint8_t CHARTER_FORMAT = 1;
[[nodiscard]] Bytes encode_charter(const Charter &charter);
[[nodiscard]] Result<Charter> decode_charter(ByteView in);
[[nodiscard]] Seal seal(const Charter &charter, const KeyPair &founder);

// a sealed charter as a member stores it: the charter's encoding as a blob, then each seal as its
// founder and signature
[[nodiscard]] Bytes encode_sealed(const SealedCharter &sealed);
[[nodiscard]] Result<SealedCharter> decode_sealed(ByteView in);

// whether a guild can keep this charter: a majority of its founders seals the next one, so two
// charters can never both follow it; each class has as many keepers of distinct owners as it
// promises copies; a Critical deletion needs no more approvals than there are deciders
[[nodiscard]] Result<void> sound(const Charter &charter);

// whether a quorum of the founders of `by` sealed `charter`; a first charter is sealed by itself
[[nodiscard]] Result<void> sealed(const Charter &charter, std::span<const Seal> seals, const Charter &by);

// whether `next` may replace `current`: the same guild, the next version, sound, and sealed by a
// quorum of the current founders
[[nodiscard]] Result<void> succeeds(const Charter &current, const Charter &next, std::span<const Seal> seals);

// whether a member that accepted `kept` may take `next` from its guild file: the same charter, or
// the one that succeeds it; an older, different or unrelated one is refused
[[nodiscard]] Result<void> takes(const Charter &kept, const Charter &next, std::span<const Seal> seals);

}  // namespace gfs
