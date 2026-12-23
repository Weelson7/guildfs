#include "identity/delegation_chain/revocations.hpp"

#include <algorithm>
#include <string>

#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr std::string_view DOMAIN = "guildfs revocation";

Bytes message(const Revocation &r){
	Bytes out;
	Writer w(out);
	w.fixed(std::as_bytes(std::span(r.issuer.bytes)));
	w.u64(r.serial);
	w.u64(r.since_us);
	return out;
}

}  // namespace

Revocation revoke(const KeyPair &issuer, uint64_t serial, uint64_t since_us){
	Revocation out{.issuer = issuer.public_key, .serial = serial, .since_us = since_us};
	out.signature = sign(issuer, DOMAIN, message(out));
	return out;
}

Bytes encode_revocation(const Revocation &revocation){
	Bytes out = message(revocation);
	Writer(out).fixed(std::as_bytes(std::span(revocation.signature)));
	return out;
}

Result<Revocation> decode_revocation(ByteView in){
	Reader r(in);
	Revocation out;
	r.fill(out.issuer.bytes);
	out.serial = r.u64();
	out.since_us = r.u64();
	r.fill(out.signature);
	return r.at_end() ? Result<Revocation>(out)
	                  : Result<Revocation>(
							Error{"revocation of " + std::to_string(in.size()) + " bytes is malformed"});
}

// one already held from no later time is admitted without checking its signature again, since
// every member re-reads the stored ones at each scan
Result<void> RevocationSet::add(const Revocation &revocation){
	if (since(revocation.issuer, revocation.serial) <= revocation.since_us){
		return {};
	}
	const std::string what = "revocation of serial " + std::to_string(revocation.serial) + " by peer " +
	                         short_hex(revocation.issuer);
	if (!signature_valid(revocation.issuer, DOMAIN, message(revocation), revocation.signature)){
		return Error{what + " has an invalid signature"};
	}
	// checked again under the lock, another thread may have added it since
	const std::scoped_lock lock(mutex_);
	const auto held = entries_.find(std::pair{revocation.issuer, revocation.serial});
	const bool fresh = held == entries_.end();
	// a founder's entries do not count towards the capacity
	const bool counts = fresh && std::ranges::find(founders_, revocation.issuer) == founders_.end();
	if (counts && bounded_entries_ >= capacity_){
		return Error{what + " exceeds the limit of " + std::to_string(capacity_) + " entries"};
	}
	if (fresh || revocation.since_us < held->second.since_us){
		entries_.insert_or_assign(std::pair{revocation.issuer, revocation.serial}, revocation);
		bounded_entries_ += counts ? 1 : 0;
		++generation_;
	}
	return {};
}

uint64_t RevocationSet::since(const PeerId &issuer, uint64_t serial) const{
	const std::scoped_lock lock(mutex_);
	const auto held = entries_.find(std::pair{issuer, serial});
	return held == entries_.end() ? NOT_REVOKED : held->second.since_us;
}

std::vector<Revocation> RevocationSet::entries() const{
	const std::scoped_lock lock(mutex_);
	std::vector<Revocation> out;
	out.reserve(entries_.size());
	std::ranges::for_each(entries_, [&out](const auto &entry) { out.push_back(entry.second); });
	return out;
}

uint64_t RevocationSet::generation() const{
	const std::scoped_lock lock(mutex_);
	return generation_;
}

}  // namespace gfs
