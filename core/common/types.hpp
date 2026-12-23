// vocabulary shared by every interface (Instructions §1): identifiers, byte buffers, unit
// references, credentials and the topology snapshot, value types only
// identifiers order by their bytes, so every ordering derived from them is the same on every peer
#pragma once

#include <array>
#include <climits>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/config.hpp"

namespace gfs{

using Bytes = std::vector<std::byte>;
using ByteView = std::span<const std::byte>;

// 32-byte id, the tag keeps PeerId and UnitId from being swapped by mistake
template <typename Tag>
struct Id32{
	std::array<uint8_t, ID_SIZE> bytes{};
	auto operator<=>(const Id32 &) const = default;
};

using PeerId = Id32<struct PeerTag>;  // an Ed25519 public key (Architecture §5.1)
using UnitId = Id32<struct UnitTag>;  // a unit's content: its size and piece hashes (§5.3)

// bytes of a uint8_t array, as a key or id holds them
[[nodiscard]] inline ByteView view(std::span<const uint8_t> bytes) { return std::as_bytes(bytes); }

// bytes of a string, for keys and hashes
[[nodiscard]] inline Bytes text_bytes(std::string_view s){
	const ByteView v = std::as_bytes(std::span(s));
	return {v.begin(), v.end()};
}

inline constexpr std::string_view HEX_DIGITS = "0123456789abcdef";
inline constexpr unsigned NIBBLE_BITS = CHAR_BIT / 2;

// lowercase hex of `bytes`, two digits a byte
[[nodiscard]] inline std::string to_hex(ByteView bytes){
	std::string out;
	for (const std::byte b : bytes){
		const auto v = std::to_integer<unsigned>(b);
		out += HEX_DIGITS[v >> NIBBLE_BITS];
		out += HEX_DIGITS[v & ((1U << NIBBLE_BITS) - 1U)];
	}
	return out;
}

// bytes spelled by lowercase `hex`, or nothing if it spells none
[[nodiscard]] inline std::optional<Bytes> from_hex(std::string_view hex){
	if (hex.size() % 2 != 0 || hex.find_first_not_of(HEX_DIGITS) != std::string_view::npos){
		return std::nullopt;
	}
	Bytes out;
	out.reserve(hex.size() / 2);
	for (size_t i = 0; i < hex.size(); i += 2){
		out.push_back(
			static_cast<std::byte>((HEX_DIGITS.find(hex[i]) << NIBBLE_BITS) | HEX_DIGITS.find(hex[i + 1])));
	}
	return out;
}

template <typename Tag>
[[nodiscard]] std::string short_hex(const Id32<Tag> &id){
	return to_hex(std::as_bytes(std::span(id.bytes)).first(SHORT_ID_BYTES));
}

// first 8 bytes, little-endian: well mixed, since ids are keys or hashes
template <typename Tag>
[[nodiscard]] uint64_t prefix64(const Id32<Tag> &id){
	uint64_t v = 0;
	for (size_t i = 0; i < sizeof(uint64_t); ++i){
		v |= uint64_t{id.bytes[i]} << (CHAR_BIT * i);
	}
	return v;
}

struct LayerId{
	uint32_t value = 0;
	auto operator<=>(const LayerId &) const = default;
};

// storage classes (Architecture §8), byte values travel in manifests: append only, never renumber.
// Default is spelled `swarm`, since `default` is a keyword.
enum class StorageClass : uint8_t { swarm = 0, archive = 1, critical = 2 };
static_assert(static_cast<size_t>(StorageClass::critical) + 1 == STORAGE_CLASSES);
// how long a deleted or replaced version of a class stays restorable (Architecture §11.3)
[[nodiscard]] constexpr std::chrono::seconds retention_of(StorageClass c){
	return c == StorageClass::critical ? TOMBSTONE_RETENTION_CRITICAL : TOMBSTONE_RETENTION_ARCHIVE;
}

// a unit, named by its content within its layer (Architecture §5.3), so equal bytes share it
struct UnitRef{
	LayerId layer;
	UnitId id;
	auto operator<=>(const UnitRef &) const = default;
};

// "unit <layer>/<id>", for error messages
[[nodiscard]] inline std::string describe(const UnitRef &ref){
	return "unit " + std::to_string(ref.layer.value) + "/" + short_hex(ref.id);
}

// who is asking, `proof` is opaque outside the identity backend that reads it
struct Credential{
	PeerId subject;
	Bytes proof;
};

struct PeerDescriptor{
	PeerId id;
	std::array<uint32_t, DOMAIN_LEVELS> domains{};  // region, owner, host
	double capacity_weight = 0.0;
	uint64_t free_bytes = 0;
	bool alive = false;
};

// peer ids are unique, epoch grows on every membership or weight change
struct Topology{
	uint64_t epoch = 0;
	std::vector<PeerDescriptor> peers;
};

}  // namespace gfs
