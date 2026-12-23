// certificates for identity tests: self-signed roots and delegations, all valid at test::NOW
#pragma once

#include <cstdint>
#include <utility>
#include <vector>

#include "identity/api.hpp"
#include "identity/delegation_chain/certificate.hpp"
#include "identity/delegation_chain/delegation_chain.hpp"
#include "support/fixtures.hpp"

namespace gfs::test{

inline constexpr uint64_t NOW = 1'000'000;
inline constexpr uint64_t VALID_UNTIL = 2 * NOW;
inline constexpr uint16_t ALL_CAPABILITIES =
	static_cast<uint16_t>((static_cast<uint16_t>(Capability::relay) << 1U) - 1U);
inline constexpr uint16_t READ = static_cast<uint16_t>(Capability::read);
inline constexpr uint16_t WRITE = static_cast<uint16_t>(Capability::write);
inline constexpr uint16_t ADMIN = static_cast<uint16_t>(Capability::admin);

inline Certificate certificate_for(const PeerId &subject, const PeerId &root, std::vector<Grant> grants,
                                   uint64_t serial){
	Certificate c;
	c.subject = subject;
	c.guild = guild_of(root);
	c.not_before_us = 0;
	c.not_after_us = VALID_UNTIL;
	c.serial = serial;
	c.grants = std::move(grants);
	return c;
}

// `c`, as issued by `issuer`
inline Certificate delegate(const KeyPair &issuer, Certificate c){
	issue(c, issuer);
	return c;
}

// a guild of one founder, named after its key
inline GuildRoots roots(const PeerId &root) { return {guild_of(root), {root}}; }

// the self-signed root: every capability in each layer, at the deepest delegation depth
inline Certificate root_certificate(const KeyPair &root, const std::vector<LayerId> &layers){
	std::vector<Grant> grants;
	grants.reserve(layers.size());
	for (const LayerId layer : layers){
		grants.push_back(Grant{.layer = layer,
		                       .capabilities = ALL_CAPABILITIES,
		                       .max_depth = static_cast<uint8_t>(MAX_DELEGATION_DEPTH)});
	}
	return delegate(root, certificate_for(root.public_key, root.public_key, std::move(grants), 0));
}

inline Credential credential(const PeerId &subject, const std::vector<Certificate> &chain){
	return Credential{.subject = subject, .proof = encode_chain(chain)};
}

}  // namespace gfs::test
