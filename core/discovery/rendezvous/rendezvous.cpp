#include "discovery/rendezvous/rendezvous.hpp"

#include <algorithm>
#include <map>
#include <string>
#include <utility>

#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr std::string_view MEMBER_DOMAIN = "guildfs member";
constexpr std::string_view MEMBER_PREFIX = "member/";

// everything an announcement says but its signature
Bytes signed_part(const Announcement &a){
	Bytes out;
	Writer w(out);
	w.fixed(view(a.id.bytes));
	std::ranges::for_each(a.domains, [&](uint32_t d) { w.varint(d); });
	w.varint(a.capacity_bytes);
	w.u8(a.keeper ? 1 : 0);
	w.u64(a.settings);
	w.u8(static_cast<uint8_t>(std::min<size_t>(a.addresses.size(), UINT8_MAX)));
	for (size_t i = 0; i < std::min<size_t>(a.addresses.size(), UINT8_MAX); ++i){
		w.u8(static_cast<uint8_t>(a.addresses[i].kind));
		w.blob(text_bytes(a.addresses[i].host));
		w.u32(a.addresses[i].port);
		w.fixed(view(a.addresses[i].relay.bytes));
	}
	w.u64(a.timestamp_us);
	w.blob(a.proof);
	return out;
}

void read_address(Reader &r, PeerAddress &address){
	const uint8_t kind = r.u8();
	const ByteView host = r.blob(MAX_PATH_BYTES);
	address.host.assign(static_cast<const char *>(static_cast<const void *>(host.data())), host.size());
	const uint32_t port = r.u32();
	address.port = static_cast<uint16_t>(port);
	r.fill(address.relay.bytes);
	address.kind = static_cast<PathKind>(kind);
	r.fail_unless(kind <= static_cast<uint8_t>(PathKind::relayed) && port <= UINT16_MAX);
}

}  // namespace

Bytes encode_announcement(const Announcement &a){
	Bytes out = signed_part(a);
	Writer(out).fixed(view(a.signature));
	return out;
}

Result<Announcement> decode_announcement(ByteView in){
	Reader r(in);
	Announcement a;
	r.fill(a.id.bytes);
	for (uint32_t &d : a.domains){
		d = static_cast<uint32_t>(std::min<uint64_t>(r.varint(), UINT32_MAX));
	}
	a.capacity_bytes = r.varint();
	a.keeper = r.u8() == 1;
	a.settings = r.u64();
	a.addresses.resize(r.u8());
	std::ranges::for_each(a.addresses, [&](PeerAddress &address) { read_address(r, address); });
	a.timestamp_us = r.u64();
	const ByteView proof = r.blob(MAX_PROOF_BYTES);
	a.proof.assign(proof.begin(), proof.end());
	r.fill(a.signature);
	if (!r.at_end()){
		return Error{"rendezvous: a member record of " + std::to_string(in.size()) + " bytes is malformed"};
	}
	return a;
}

Announcement signed_by(Announcement a, const KeyPair &key){
	a.id = key.public_key;
	a.signature = sign(key, MEMBER_DOMAIN, signed_part(a));
	return a;
}

std::vector<PeerAddress> Rendezvous::addresses(const PeerId &peer) const{
	std::vector<PeerAddress> out = inner_->addresses(peer);
	const std::scoped_lock lock(mutex_);
	const auto it = announced_.find(peer);
	for (const PeerAddress &a : it != announced_.end() ? it->second : std::vector<PeerAddress>{}){
		if (std::ranges::find(out, a) == out.end()){
			out.push_back(a);
		}
	}
	std::ranges::stable_sort(out, {}, &PeerAddress::kind);
	return out;
}

Result<void> Rendezvous::announce(const MemberRecords &records, const Announcement &self){
	return records.write(text_bytes(std::string(MEMBER_PREFIX) + to_hex(view(self.id.bytes))),
	                     encode_announcement(self));
}

// concurrent announcements of one key are siblings: the newest that holds counts
Result<std::vector<Announcement>> Rendezvous::refresh(const MemberRecords &records){
	const auto holds = [&](const Announcement &a){
		const Capability needed = a.keeper ? Capability::keeper : Capability::store_plaintext;
		return signature_valid(a.id, MEMBER_DOMAIN, signed_part(a), a.signature) &&
		       records.authorize({.subject = a.id, .proof = a.proof}, layer_, needed).ok();
	};
	const Result<std::vector<Bytes>> values = records.read(text_bytes(MEMBER_PREFIX));
	GFS_TRY(values);
	std::map<PeerId, Announcement> newest;
	for (const Bytes &v : values.value()){
		const Result<Announcement> a = decode_announcement(v);
		const auto it = a.ok() ? newest.find(a.value().id) : newest.end();
		if (a.ok() && holds(a.value()) &&
		    (it == newest.end() || it->second.timestamp_us < a.value().timestamp_us)){
			newest.insert_or_assign(a.value().id, a.value());
		}
	}
	std::vector<Announcement> out;
	std::map<PeerId, std::vector<PeerAddress>> addresses;
	for (auto &entry : newest){
		addresses.emplace(entry.first, entry.second.addresses);
		out.push_back(std::move(entry.second));
	}
	const std::scoped_lock lock(mutex_);
	announced_ = std::move(addresses);
	return out;
}

}  // namespace gfs
