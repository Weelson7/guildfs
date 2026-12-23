// delegation certificates and chains (Architecture §6.1), after SPKI (RFC 2693) and UCAN
// a certificate binds a subject key to grants, signed by its issuer
// canonical encoding: decoding takes hostile input, and what it accepts re-encodes the same
#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "common/crypto.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

struct Grant{
	LayerId layer;
	uint16_t capabilities = 0;
	uint8_t max_depth = 0;  // further delegations this grant may pass through
};

struct Certificate{
	PeerId subject;
	PeerId issuer{};  // NOLINT(readability-redundant-member-init): GCC's -Wmissing-field-initializers
	Hash guild;       // hash of the guild root key
	uint64_t not_before_us = 0;
	uint64_t not_after_us = 0;
	uint64_t serial = 0;
	std::vector<Grant> grants;
	Signature signature{};
};

// the guild a root key names: the hash of that key
[[nodiscard]] Hash guild_of(const PeerId &root);

// sets the issuer to `issuer`'s key and signs
void issue(Certificate &certificate, const KeyPair &issuer);
[[nodiscard]] bool signed_by_issuer(const Certificate &certificate);

// a chain is the leaf first, then the certificates its verification needs
[[nodiscard]] Bytes encode_chain(std::span<const Certificate> chain);
[[nodiscard]] Result<std::vector<Certificate>> decode_chain(ByteView in);

}  // namespace gfs
