#include "manifest/manifest.hpp"

#include <algorithm>
#include <string>

#include "common/assert.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr std::string_view MANIFEST_DOMAIN = "guildfs manifest";
constexpr std::string_view APPROVAL_DOMAIN = "guildfs approval";

void encode_segment(const SegmentRecord &s, uint64_t index, Writer &w){
	GFS_ASSERT(s.unit_ids.size() <= MAX_UNITS && s.holders.size() == s.unit_ids.size() &&
	               s.key.size() <= MAX_SEALED_KEY_BYTES,
	           "segment needs an id and a holder per unit, at most MAX_UNITS, and a short key");
	w.varint(index);
	w.varint(s.plain_bytes);
	w.varint(s.stored_bytes);
	w.fixed(view(s.plaintext_hash.bytes));
	w.blob(s.key);
	w.u8(static_cast<uint8_t>(s.unit_ids.size()));
	std::ranges::for_each(s.unit_ids, [&w](const UnitId &id) { w.fixed(view(id.bytes)); });
	std::ranges::for_each(s.holders, [&w](const PeerId &p) { w.fixed(view(p.bytes)); });
}

// what the author signs: every field before the signature
void encode_body(const Manifest &m, Writer &w){
	GFS_ASSERT(m.path.size() <= MAX_PATH_BYTES && m.segments.size() <= MAX_SEGMENTS &&
	               m.author_proof.size() <= MAX_CHAIN_BYTES,
	           "manifest field over its limit");
	w.u8(MANIFEST_FORMAT);
	w.u8(static_cast<uint8_t>(m.kind));
	w.u32(m.layer.value);
	w.blob(std::as_bytes(std::span(m.path)));
	w.varint(m.version);
	w.u8(static_cast<uint8_t>(m.storage_class));
	w.u8(static_cast<uint8_t>(m.redundancy.kind));
	w.u8(m.redundancy.data_units);
	w.u8(m.redundancy.parity_units);
	w.u8(m.codec_id);
	w.varint(m.segments.size());
	for (size_t i = 0; i < m.segments.size(); ++i){
		encode_segment(m.segments[i], i, w);
	}
	w.varint(m.retention_s);
	w.fixed(view(m.author.bytes));
	w.blob(m.author_proof);
	w.u64(m.timestamp_us);
}

Bytes body(const Manifest &m){
	Bytes out;
	Writer w(out);
	encode_body(m, w);
	return out;
}

// what an approver signs: the author's body, then the approval's time and chain
Bytes approved_body(const Manifest &m, const Approval &a){
	Bytes out = body(m);
	Writer w(out);
	w.u64(a.timestamp_us);
	w.blob(a.proof);
	return out;
}

bool approval_signed(const Manifest &m, const Approval &a){
	return signature_valid(a.approver, APPROVAL_DOMAIN, approved_body(m, a), a.signature);
}

void decode_head(Reader &r, Manifest &m){
	r.fail_unless(r.u8() == MANIFEST_FORMAT);
	const uint8_t kind = r.u8();
	m.layer.value = r.u32();
	const ByteView path = r.blob(MAX_PATH_BYTES);
	m.path.assign(static_cast<const char *>(static_cast<const void *>(path.data())), path.size());
	m.version = r.varint();
	const uint8_t storage_class = r.u8();
	const uint8_t redundancy = r.u8();
	// the last version is refused, so a next version never wraps to 0
	r.fail_unless(m.version != UINT64_MAX && kind <= static_cast<uint8_t>(ManifestKind::tombstone) &&
	              storage_class <= static_cast<uint8_t>(StorageClass::critical) &&
	              redundancy <= static_cast<uint8_t>(RedundancyKind::erasure));
	// NOLINTBEGIN(clang-analyzer-optin.core.EnumCastOutOfRange): each enum is a uint8_t, and a value
	// out of range has failed the reader, so the manifest is dropped
	m.kind = static_cast<ManifestKind>(kind);
	m.storage_class = static_cast<StorageClass>(storage_class);
	m.redundancy.kind = static_cast<RedundancyKind>(redundancy);
	// NOLINTEND(clang-analyzer-optin.core.EnumCastOutOfRange)
	m.redundancy.data_units = r.u8();
	m.redundancy.parity_units = r.u8();
	m.codec_id = r.u8();
}

SegmentRecord decode_segment(Reader &r, uint64_t index, uint32_t units){
	SegmentRecord s;
	r.fail_unless(r.varint() == index);
	s.plain_bytes = r.varint();
	s.stored_bytes = r.varint();
	r.fail_unless(s.plain_bytes <= SEGMENT_SIZE && s.stored_bytes <= MAX_UNIT_BYTES);
	r.fill(s.plaintext_hash.bytes);
	const ByteView key = r.blob(MAX_SEALED_KEY_BYTES);
	s.key.assign(key.begin(), key.end());
	r.fail_unless(r.u8() == units);
	s.unit_ids.resize(units);
	s.holders.resize(units);
	std::ranges::for_each(s.unit_ids, [&r](UnitId &id) { r.fill(id.bytes); });
	std::ranges::for_each(s.holders, [&r](PeerId &p) { r.fill(p.bytes); });
	return s;
}

void decode_segments(Reader &r, Manifest &m){
	const uint64_t count = r.varint();
	const uint32_t units = unit_count(m.redundancy);
	// a segment takes at least a hash, so a count the input cannot hold is refused before reserving
	r.fail_unless(count <= MAX_SEGMENTS && count <= r.remaining() / ID_SIZE);
	for (uint64_t i = 0; i < count && r.ok(); ++i){
		m.segments.push_back(decode_segment(r, i, units));
	}
}

void decode_tail(Reader &r, Manifest &m){
	m.retention_s = r.varint();
	r.fill(m.author.bytes);
	const ByteView proof = r.blob(MAX_CHAIN_BYTES);
	m.author_proof.assign(proof.begin(), proof.end());
	m.timestamp_us = r.u64();
	r.fill(m.signature);
	const uint8_t approvals = r.u8();
	r.fail_unless(approvals <= MAX_APPROVALS);
	for (uint8_t i = 0; i < approvals && r.ok(); ++i){
		Approval &a = m.approvals.emplace_back();
		r.fill(a.approver.bytes);
		a.timestamp_us = r.u64();
		const ByteView chain = r.blob(MAX_CHAIN_BYTES);
		a.proof.assign(chain.begin(), chain.end());
		r.fill(a.signature);
		// canonical: one approval per approver, in key order
		r.fail_unless(i == 0 || m.approvals[i - 1].approver < a.approver);
	}
}

// what a well-formed manifest must satisfy beyond its byte layout
bool consistent(const Manifest &m){
	const RedundancySpec &spec = m.redundancy;
	// a segment's units fit in memory together: a replica is the whole segment, an erasure-coded
	// unit a 1 / data_units share
	const bool erasure = spec.kind == RedundancyKind::erasure;
	const bool units_ok =
		spec.data_units >= 1 && unit_count(spec) <= MAX_UNITS &&
		uint64_t{unit_count(spec)} * (SEGMENT_SIZE / (erasure ? spec.data_units : 1)) <= MEM_LIMIT &&
		(erasure || spec.parity_units == 0);
	const bool kind_ok =
		m.kind == ManifestKind::file ? m.retention_s == 0 : m.retention_s > 0 && m.segments.empty();
	return units_ok && kind_ok;
}

}  // namespace

void sign_manifest(Manifest &manifest, const Signer &author){
	manifest.author = author.key->public_key;
	manifest.author_proof = author.proof;
	manifest.signature = sign(*author.key, MANIFEST_DOMAIN, body(manifest));
}

bool signed_by_author(const Manifest &manifest){
	return signature_valid(manifest.author, MANIFEST_DOMAIN, body(manifest), manifest.signature);
}

// keeps approvals in approver order, one each, a second by the same peer replaces its first.
// Anyone relaying the manifest may add one, so a full list is an error, not a bug.
Result<void> approve(Manifest &manifest, const Signer &approver, uint64_t timestamp_us){
	Approval approval{
		.approver = approver.key->public_key, .timestamp_us = timestamp_us, .proof = approver.proof};
	approval.signature = sign(*approver.key, APPROVAL_DOMAIN, approved_body(manifest, approval));
	auto &all = manifest.approvals;
	const auto at = std::ranges::lower_bound(all, approval.approver, {}, &Approval::approver);
	if (at != all.end() && at->approver == approval.approver){
		*at = approval;
		return {};
	}
	if (all.size() >= MAX_APPROVALS){
		return Error{"manifest " + manifest.path + " already carries " + std::to_string(MAX_APPROVALS) +
		             " approvals"};
	}
	all.insert(at, approval);
	return {};
}

// approvals are outside the author's signature, so anyone relaying can add one: an invalid one is
// ignored rather than allowed to block a valid deletion
size_t count_approvals(const Manifest &manifest, const ApproverCheck &entitled){
	return static_cast<size_t>(std::ranges::count_if(manifest.approvals, [&](const Approval &a){
		return approval_signed(manifest, a) && entitled(a).ok();
	}));
}

uint64_t last_approval_us(const Manifest &manifest, const ApproverCheck &entitled){
	uint64_t last = 0;
	for (const Approval &a : manifest.approvals){
		last = approval_signed(manifest, a) && entitled(a).ok() ? std::max(last, a.timestamp_us) : last;
	}
	return last;
}

Result<void> check_approvals(const Manifest &manifest, uint32_t required, const ApproverCheck &entitled){
	const size_t counted = count_approvals(manifest, entitled);
	if (counted >= required){
		return {};
	}
	std::string why;
	for (size_t i = 0; why.empty() && i < manifest.approvals.size(); ++i){
		const Approval &a = manifest.approvals[i];
		const Result<void> e = approval_signed(manifest, a) ? entitled(a) : Error{"invalid signature"};
		why = e.ok() ? why : "; approval by peer " + short_hex(a.approver) + ": " + e.error().message;
	}
	return Error{"manifest " + manifest.path + " v" + std::to_string(manifest.version) + ": " +
	             std::to_string(counted) + " distinct valid approvers, " + std::to_string(required) +
	             " required" + why};
}

Bytes encode_manifest(const Manifest &manifest){
	GFS_ASSERT(manifest.approvals.size() <= MAX_APPROVALS, "too many approvals");
	Bytes out = body(manifest);
	Writer w(out);
	w.fixed(view(manifest.signature));
	w.u8(static_cast<uint8_t>(manifest.approvals.size()));
	for (const Approval &a : manifest.approvals){
		GFS_ASSERT(a.proof.size() <= MAX_CHAIN_BYTES, "approval chain over its limit");
		w.fixed(view(a.approver.bytes));
		w.u64(a.timestamp_us);
		w.blob(a.proof);
		w.fixed(view(a.signature));
	}
	return out;
}

Result<Manifest> decode_manifest(ByteView in){
	Reader r(in);
	Manifest m;
	decode_head(r, m);
	decode_segments(r, m);
	decode_tail(r, m);
	if (r.at_end() && !consistent(m)){
		return Error{"manifest of " + std::to_string(in.size()) +
		             " bytes breaks a rule of its kind or its redundancy spec"};
	}
	return r.at_end() ? Result<Manifest>(std::move(m))
	                  : Result<Manifest>(Error{"manifest malformed at byte " + std::to_string(r.position()) +
	                                           " of " + std::to_string(in.size())});
}

}  // namespace gfs
