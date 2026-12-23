#include "identity/delegation_chain/delegation_chain.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include "common/assert.hpp"

namespace gfs{

namespace{

// the cache key: the proof's bytes as they are, through void* (see .clang-tidy)
std::string_view as_chars(ByteView bytes){
	return {static_cast<const char *>(static_cast<const void *>(bytes.data())), bytes.size()};
}

std::string describe(const Certificate &c){
	return "certificate " + std::to_string(c.serial) + " from peer " + short_hex(c.issuer) + " to peer " +
	       short_hex(c.subject);
}

bool grants(const Certificate &c, LayerId layer, uint16_t capability){
	return std::ranges::any_of(c.grants, [&](const Grant &g){
		return g.layer == layer && (g.capabilities & capability) == capability;
	});
}

// each grant of `child` lies within a grant of `parent` that may delegate it: same layer, ADMIN
// held, a superset of the bits, and a strictly greater remaining depth
bool attenuates(const Certificate &parent, const Certificate &child){
	const auto admin = static_cast<uint16_t>(Capability::admin);
	return std::ranges::all_of(child.grants, [&](const Grant &g){
		return std::ranges::any_of(parent.grants, [&](const Grant &p){
			return p.layer == g.layer && (p.capabilities & admin) != 0 &&
			       (p.capabilities & g.capabilities) == g.capabilities && p.max_depth > g.max_depth;
		});
	});
}

}  // namespace

// the cache answers only yes, a refusal is explained by a full verification
Result<void> DelegationChain::authorize_at(const Credential &who, LayerId layer, Capability capability,
                                           uint64_t at_us) const{
	const Request request{.layer = layer, .capability = static_cast<uint16_t>(capability), .now_us = at_us};
	const Result<void> verified = cached_grant(who, request) ? Result<void>() : verify_cold(who, request);
	if (!verified.ok()){
		return Error{"delegation_chain: peer " + short_hex(who.subject) + " refused capability bit " +
		             std::to_string(request.capability) + " in layer " + std::to_string(layer.value) + ": " +
		             verified.error().message};
	}
	return {};
}

// the checks verify() repeats per request, on a chain whose signatures, guild and attenuation held
bool DelegationChain::cached_grant(const Credential &who, const Request &request) const{
	const std::scoped_lock lock(mutex_);
	const auto it = cache_.find(as_chars(who.proof));
	if (it == cache_.end()){
		return false;
	}
	Verified &v = it->second;
	if (v.subject != who.subject || request.now_us < v.not_before_us || request.now_us > v.not_after_us ||
	    !std::ranges::all_of(
			v.path, [&](const Certificate &c) { return grants(c, request.layer, request.capability); })){
		return false;
	}
	// read before the entries, so one added meanwhile makes the next request read them again
	const uint64_t generation = revocations_->generation();
	if (v.read_at != generation){
		v.revoked_us = NOT_REVOKED;
		for (const Certificate &c : v.path){
			v.revoked_us = std::min(v.revoked_us, revoked_from(c));
		}
		v.read_at = generation;
	}
	return request.now_us < v.revoked_us;
}

uint64_t DelegationChain::revoked_from(const Certificate &c) const{
	uint64_t from = revocations_->since(c.issuer, c.serial);
	for (const PeerId &f : roots_.founders){
		// a founder's own certificate ends the chains: only a new charter takes a founder out
		from = c.issuer == c.subject ? from : std::min(from, revocations_->since(f, c.serial));
	}
	return from;
}

Result<void> DelegationChain::verify_cold(const Credential &who, const Request &request) const{
	if (who.proof.empty()){
		return Error{"no certificate chain"};
	}
	const Result<std::vector<Certificate>> chain = decode_chain(who.proof);
	GFS_TRY(chain);
	if (chain.value().front().subject != who.subject){
		return Error{"the chain's leaf names peer " + short_hex(chain.value().front().subject)};
	}
	std::vector<Certificate> path;
	Result<void> verified = verify(chain.value(), request, path);
	if (verified.ok()){
		remember(who, std::move(path));
	}
	return verified;
}

// three passes (Architecture §6.2): walks leaf to root with every check but signatures, requires
// the chain to hold only that path, then checks signatures from the root down
Result<void> DelegationChain::verify(const std::vector<Certificate> &chain, const Request &request,
                                     std::vector<Certificate> &path) const{
	GFS_TRY(walk(chain, request, path));
	if (path.size() != chain.size()){
		return Error{"the chain carries " + std::to_string(chain.size() - path.size()) +
		             " certificates its path does not use"};
	}
	const auto forged =
		std::find_if(path.rbegin(), path.rend(), [](const Certificate &c) { return !signed_by_issuer(c); });
	return forged == path.rend() ? Result<void>()
	                             : Result<void>(Error{describe(*forged) + ": invalid signature"});
}

// appends each link from leaf to root to `path`, checking everything but signatures
Result<void> DelegationChain::walk(const std::vector<Certificate> &chain, const Request &request,
                                   std::vector<Certificate> &path) const{
	const Certificate *certificate = &chain.front();
	for (size_t visited = 1;; ++visited){
		GFS_TRY(check_link(*certificate, request));
		path.push_back(*certificate);
		const std::vector<PeerId> &founders = roots_.founders;
		if (certificate->issuer == certificate->subject &&
		    std::ranges::find(founders, certificate->subject) != founders.end()){
			return {};
		}
		const auto parent = std::ranges::find(chain, certificate->issuer, &Certificate::subject);
		if (parent == chain.end()){
			return Error{describe(*certificate) + ": the issuer's certificate is missing"};
		}
		if (!attenuates(*parent, *certificate)){
			return Error{describe(*certificate) + ": grants more than its issuer may delegate"};
		}
		GFS_ASSERT(visited < chain.size(), "a delegation chain walk revisited a certificate");
		certificate = &*parent;
	}
}

// checks one link but its signature, cheapest first
Result<void> DelegationChain::check_link(const Certificate &c, const Request &request) const{
	const char *why = c.guild != roots_.guild ? "belongs to another guild" : nullptr;
	why = why != nullptr || request.now_us >= c.not_before_us ? why : "not valid yet";
	why = why != nullptr || request.now_us <= c.not_after_us ? why : "expired";
	why = why != nullptr || request.now_us < revoked_from(c) ? why : "revoked";
	why = why != nullptr || grants(c, request.layer, request.capability) ? why : "does not grant it";
	return why == nullptr ? Result<void>() : Result<void>(Error{describe(c) + ": " + why});
}

// a full cache starts over empty, which costs each chain one more full verification
void DelegationChain::remember(const Credential &who, std::vector<Certificate> path) const{
	Verified v{.subject = who.subject, .path = std::move(path)};
	for (const Certificate &c : v.path){
		v.not_before_us = std::max(v.not_before_us, c.not_before_us);
		v.not_after_us = std::min(v.not_after_us, c.not_after_us);
	}
	const std::scoped_lock lock(mutex_);
	if (cache_.size() >= capacity_){
		cache_.clear();
	}
	cache_.insert_or_assign(std::string(as_chars(who.proof)), std::move(v));
}

}  // namespace gfs
