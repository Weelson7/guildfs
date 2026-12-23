#include "control/quorum_store/records.hpp"

#include <algorithm>
#include <string>

#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr std::string_view SIBLING_DOMAIN = "guildfs record";

bool covers(const VersionVector &past, const Dot &dot) { return past.counter(dot.writer) >= dot.counter; }

// what a sibling's signer signs: the key, then its writer, counter, past and value
Bytes signed_part(ByteView key, const Sibling &s){
	Bytes out;
	Writer w(out);
	w.blob(key);
	w.fixed(view(s.dot.writer.bytes));
	w.varint(s.dot.counter);
	w.blob(s.past.encode());
	w.blob(s.value);
	return out;
}

}  // namespace

PeerId writer_id(const PeerId &signer, const Salt &salt){
	Bytes in(view(signer.bytes).begin(), view(signer.bytes).end());
	in.insert(in.end(), view(salt).begin(), view(salt).end());
	return PeerId{.bytes = hash_bytes(in).bytes};
}

void sign_sibling(ByteView key, const KeyPair &signer, Sibling &s){
	s.signer.subject = signer.public_key;
	s.signature = sign(signer, SIBLING_DOMAIN, signed_part(key, s));
}

bool sibling_signed(ByteView key, const Sibling &s){
	return writer_id(s.signer.subject, s.salt) == s.dot.writer &&
	       signature_valid(s.signer.subject, SIBLING_DOMAIN, signed_part(key, s), s.signature);
}

// a record is a varint count, then each sibling as its writer, counter (a varint above 0), past (an
// encoded version vector, as a blob), value (a blob), signer's key and chain (a blob), salt and
// signature
Bytes encode_record(const Record &record){
	Bytes out;
	Writer w(out);
	w.varint(record.size());
	for (const Sibling &s : record){
		w.fixed(std::as_bytes(std::span(s.dot.writer.bytes)));
		w.varint(s.dot.counter);
		w.blob(s.past.encode());
		w.blob(s.value);
		w.fixed(view(s.signer.subject.bytes));
		w.blob(s.signer.proof);
		w.fixed(view(s.salt));
		w.fixed(view(s.signature));
	}
	return out;
}

Result<Record> decode_record(ByteView in){
	Reader r(in);
	const uint64_t count = r.varint();
	if (count > MAX_RECORD_SIBLINGS){
		return Error{"a record of " + std::to_string(count) + " siblings, more than " +
		             std::to_string(MAX_RECORD_SIBLINGS)};
	}
	Record out;
	for (uint64_t i = 0; i < count && r.ok(); ++i){
		Sibling &s = out.emplace_back();
		r.fill(s.dot.writer.bytes);
		s.dot.counter = r.varint();
		Result<VersionVector> past = VersionVector::decode(r.blob(r.remaining()));
		const ByteView value = r.blob(MAX_FRAME_BYTES);
		r.fill(s.signer.subject.bytes);
		const ByteView proof = r.blob(MAX_PROOF_BYTES);
		s.signer.proof.assign(proof.begin(), proof.end());
		r.fill(s.salt);
		r.fill(s.signature);
		if (!past.ok() || s.dot.counter == 0 || (i > 0 && !(out[i - 1].dot < s.dot))){
			r.fail();
		} else{
			s.past = std::move(past).value();
			s.value.assign(value.begin(), value.end());
		}
	}
	return r.at_end() ? Result<Record>(std::move(out))
	                  : Error{"malformed record of " + std::to_string(in.size()) + " bytes"};
}

Result<void> apply(Record &record, const Sibling &sibling, bool append_only){
	if (std::ranges::any_of(record, [&](const Sibling &s){
			return s.dot == sibling.dot || (!append_only && covers(s.past, sibling.dot));
		})){
		return {};
	}
	Record next;
	std::ranges::copy_if(record, std::back_inserter(next),
	                     [&](const Sibling &s) { return append_only || !covers(sibling.past, s.dot); });
	if (next.size() >= MAX_RECORD_SIBLINGS){
		return Error{"a record already holds " + std::to_string(MAX_RECORD_SIBLINGS) +
		             " concurrent siblings"};
	}
	next.insert(std::ranges::upper_bound(next, sibling.dot, {}, &Sibling::dot), sibling);
	record = std::move(next);
	return {};
}

Result<VersionVector> context_of(const Record &record){
	VersionVector out;
	for (const Sibling &s : record){
		Result<void> joined = out.merge(s.past);
		joined = joined.ok() ? out.raise(s.dot.writer, s.dot.counter) : joined;
		GFS_TRY(joined);
	}
	return out;
}

Bytes encode_scan(const ScanAnswer &answer){
	Bytes out;
	Writer w(out);
	w.u8(answer.more ? 1 : 0);
	w.varint(answer.records.size());
	for (const auto &[key, record] : answer.records){
		w.blob(key);
		w.blob(record);
	}
	return out;
}

Result<ScanAnswer> decode_scan(ByteView in){
	Reader r(in);
	ScanAnswer out{.more = r.u8() != 0, .records = {}};
	const uint64_t count = r.varint();
	for (uint64_t i = 0; i < count && r.ok(); ++i){
		const ByteView key = r.blob(MAX_KEY_BYTES);
		const ByteView record = r.blob(MAX_RECORD_BYTES);
		out.records.emplace_back(Bytes(key.begin(), key.end()), Bytes(record.begin(), record.end()));
	}
	return r.at_end() ? Result<ScanAnswer>(std::move(out))
	                  : Error{"malformed scan answer of " + std::to_string(in.size()) + " bytes"};
}

}  // namespace gfs
