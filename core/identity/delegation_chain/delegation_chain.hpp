// DelegationChain: signed certificates from a founder, each link narrowing what it received
// (SPKI, RFC 2693; UCAN; macaroons, NDSS 2014; Architecture §6.2); the chain rides in the credential
// a verified chain is cached by its bytes, later requests recheck only time, grants and revocation
// state: the injected revocation set and clock, read-only here, and the chain cache
// thread-safe, also while another thread adds revocations
#pragma once

#include <cstddef>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/clock.hpp"
#include "identity/api.hpp"
#include "identity/delegation_chain/certificate.hpp"
#include "identity/delegation_chain/revocations.hpp"

namespace gfs{

// the guild's name and its founders (Architecture 0.1): a chain ends at any founder's own
// certificate, so a guild keeps its members when one founder is lost or replaced
struct GuildRoots{
	Hash guild;
	std::vector<PeerId> founders;
};

class DelegationChain final : public IIdentityBackend{
public:
	DelegationChain(GuildRoots roots, const RevocationSet &revocations, WallClock now_us,
	                size_t cache_capacity = CHAIN_CACHE_ENTRIES)
		: roots_(std::move(roots)),
		  revocations_(&revocations),
		  now_us_(std::move(now_us)),
		  capacity_(cache_capacity){
		GFS_ASSERT(capacity_ > 0, "a chain cache needs room for one chain");
	}

	[[nodiscard]] Result<void> authorize(const Credential &who, LayerId layer,
	                                     Capability capability) const override{
		return authorize_at(who, layer, capability, now_us_());
	}
	[[nodiscard]] Result<void> authorize_at(const Credential &who, LayerId layer, Capability capability,
	                                        uint64_t at_us) const override;

private:
	struct Request{
		LayerId layer;
		uint16_t capability = 0;
		uint64_t now_us = 0;
	};

	// a verified chain: subject, links from leaf to root, their common validity window, and from
	// when one is revoked as of revocation generation `read_at` (none yet: the first request reads it)
	struct Verified{
		PeerId subject;
		std::vector<Certificate> path;
		uint64_t not_before_us = 0;
		uint64_t not_after_us = UINT64_MAX;
		uint64_t revoked_us = NOT_REVOKED;
		uint64_t read_at = UINT64_MAX;
	};

	// hashes only the first CHAIN_KEY_HASHED_BYTES, the leaf's head, equality compares every byte.
	// Only fully verified chains are cached, so filling a bucket takes minting real certificates.
	struct ProofHash{
		using is_transparent = void;
		size_t operator()(std::string_view proof) const{
			return std::hash<std::string_view>{}(proof.substr(0, CHAIN_KEY_HASHED_BYTES));
		}
	};

	[[nodiscard]] bool cached_grant(const Credential &who, const Request &request) const;
	[[nodiscard]] Result<void> verify_cold(const Credential &who, const Request &request) const;
	[[nodiscard]] Result<void> verify(const std::vector<Certificate> &chain, const Request &request,
	                                  std::vector<Certificate> &path) const;
	[[nodiscard]] Result<void> walk(const std::vector<Certificate> &chain, const Request &request,
	                                std::vector<Certificate> &path) const;
	[[nodiscard]] Result<void> check_link(const Certificate &certificate, const Request &request) const;
	// from when `certificate` is revoked: by its issuer or, for a member's, by any founder
	[[nodiscard]] uint64_t revoked_from(const Certificate &certificate) const;
	void remember(const Credential &who, std::vector<Certificate> path) const;

	GuildRoots roots_;
	const RevocationSet *revocations_;
	WallClock now_us_;
	size_t capacity_;
	// a mutex, not a queue: the cache is a lookup table read by every caller's thread, held only for
	// a lookup or an insert
	mutable std::mutex mutex_;
	mutable std::unordered_map<std::string, Verified, ProofHash, std::equal_to<>> cache_;
};

}  // namespace gfs
