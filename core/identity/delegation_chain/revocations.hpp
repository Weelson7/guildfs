// revocations (Architecture §6.3): signed (issuer, serial, since) entries in a grow-only set, a
// CRDT (Shapiro et al., SSS 2011); of two for one certificate the earlier time stays
// only entries signed by their issuer get in; founders' entries are not bounded by the capacity
// never assigned over, since generation() counts its own changes
// thread-safe: the thread that feeds it from the keepers runs beside those that verify chains
#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <utility>
#include <vector>

#include "common/crypto.hpp"
#include "common/result.hpp"

namespace gfs{

struct Revocation{
	PeerId issuer;
	uint64_t serial = 0;
	uint64_t since_us = 0;  // us since the Unix epoch, 0 is from the start
	Signature signature{};
};

// what since() says of a certificate nobody revoked
inline constexpr uint64_t NOT_REVOKED = UINT64_MAX;

[[nodiscard]] Revocation revoke(const KeyPair &issuer, uint64_t serial, uint64_t since_us = 0);

// fixed size: issuer, serial, time, signature. Decoding checks the layout, not the signature.
[[nodiscard]] Bytes encode_revocation(const Revocation &revocation);
[[nodiscard]] Result<Revocation> decode_revocation(ByteView in);

class RevocationSet{
public:
	// the founders' revocations are always admitted, beyond the capacity
	explicit RevocationSet(std::vector<PeerId> founders = {}, size_t capacity = MAX_REVOCATIONS)
		: founders_(std::move(founders)), capacity_(capacity) {}
	RevocationSet(const RevocationSet &) = delete;
	RevocationSet &operator=(const RevocationSet &) = delete;
	~RevocationSet() = default;

	[[nodiscard]] Result<void> add(const Revocation &revocation);
	// earliest time `issuer` revoked `serial` from, or NOT_REVOKED
	[[nodiscard]] uint64_t since(const PeerId &issuer, uint64_t serial) const;
	// every entry, in (issuer, serial) order
	[[nodiscard]] std::vector<Revocation> entries() const;
	// grows with the set, so a reader can tell nothing changed since it last looked
	[[nodiscard]] uint64_t generation() const;

private:
	mutable std::mutex mutex_;
	std::vector<PeerId> founders_;
	size_t capacity_;
	size_t bounded_entries_ = 0;
	uint64_t generation_ = 0;
	std::map<std::pair<PeerId, uint64_t>, Revocation> entries_;
};

}  // namespace gfs
