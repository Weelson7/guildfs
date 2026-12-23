#include "control/quorum_store/replica.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include "control/quorum_store/records.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

// refuses a key or merged record over its bound, or a record with no valid context: storing it
// would make the key unreadable for good
Result<void> within_bounds(ByteView key, const Record &record, const Bytes &encoded){
	if (key.size() > MAX_KEY_BYTES || encoded.size() > MAX_RECORD_BYTES){
		return Error{"a record of " + std::to_string(encoded.size()) + " bytes under a key of " +
		             std::to_string(key.size()) + " bytes is over the limit"};
	}
	const Result<VersionVector> context = context_of(record);
	return context.ok() ? Result<void>{} : context.error();
}

// the record a durable value holds, empty if none
Result<Record> held(const Versioned &stored){
	return stored.siblings.empty() ? Result<Record>(Record{}) : decode_record(stored.siblings[0]);
}

}  // namespace

bool RecordReplica::handles(FrameType type){
	return type == FrameType::record_get || type == FrameType::record_put || type == FrameType::record_scan;
}

Result<Bytes> RecordReplica::handle(const Credential &from, FrameType type, ByteView payload){
	const Capability needed = type == FrameType::record_put ? Capability::write : Capability::read;
	Reader r(payload);
	const ByteView key = type == FrameType::record_put ? r.blob(MAX_KEY_BYTES) : ByteView{};
	const Bytes own_key = text_bytes("member/" + to_hex(view(from.subject.bytes)));
	const bool own_record =
		std::ranges::equal(own_key, key) && authorize_(from, layer_, Capability::store_plaintext).ok();
	const bool keeper = type == FrameType::record_put && authorize_(from, layer_, Capability::keeper).ok();
	GFS_TRY(own_record || keeper ? Result<void>{} : authorize_(from, layer_, needed));
	if (type == FrameType::record_put){
		return put(payload);
	}
	return type == FrameType::record_get ? get(payload) : scan(payload);
}

// a key never written reads as an empty record
Result<Bytes> RecordReplica::get(ByteView key){
	const Result<Versioned> stored = durable_->get(key);
	GFS_TRY(stored);
	return stored.value().siblings.empty() ? encode_record({}) : stored.value().siblings[0];
}

Result<Bytes> RecordReplica::put(ByteView payload){
	Reader r(payload);
	const ByteView key = r.blob(MAX_FRAME_BYTES);
	const Result<Record> incoming =
		r.ok()
			? decode_record(payload.subspan(payload.size() - r.remaining()))
			: Result<Record>(Error{"malformed record_put of " + std::to_string(payload.size()) + " bytes"});
	if (incoming.ok() && incoming.value().empty()){
		return Bytes{};  // nothing to merge, and no empty record is ever stored
	}
	const bool signed_all = incoming.ok() && std::ranges::all_of(incoming.value(), [&](const Sibling &s){
								return sibling_signed(key, s);
							});
	const Result<Versioned> stored =
		signed_all ? durable_->get(key)
				   : Result<Versioned>(incoming.ok() ? Error{"a sibling is not signed by its writer"}
	                                                 : incoming.error());
	Result<Record> record = stored.ok() ? held(stored.value()) : Result<Record>(stored.error());
	const bool append_only = append_only_ && append_only_(key);
	for (size_t i = 0; record.ok() && i < incoming.value().size(); ++i){
		const Result<void> applied = apply(record.value(), incoming.value()[i], append_only);
		record = applied.ok() ? std::move(record) : Result<Record>(applied.error());
	}
	const Bytes encoded = record.ok() ? encode_record(record.value()) : Bytes{};
	const Result<void> bounded = record.ok() ? within_bounds(key, record.value(), encoded) : record.error();
	const Result<void> saved =
		bounded.ok() ? durable_->put(key, encoded, stored.value().context) : bounded.error();
	return saved.ok() ? Result<Bytes>(Bytes{}) : Result<Bytes>(saved.error());
}

// a prefix and the key to start after, as blobs: about SCAN_BYTES of the records that follow
Result<Bytes> RecordReplica::scan(ByteView payload){
	Reader r(payload);
	const ByteView prefix = r.blob(MAX_KEY_BYTES);
	const ByteView after = r.blob(MAX_KEY_BYTES);
	const Result<Scan> found =
		r.at_end() ? durable_->scan({.prefix = prefix, .after = after, .budget = SCAN_BYTES})
				   : Error{"malformed record_scan of " + std::to_string(payload.size()) + " bytes"};
	GFS_TRY(found);
	ScanAnswer out{.more = found.value().more, .records = {}};
	for (const Scanned &s : found.value().records){
		if (!s.record.siblings.empty()){
			out.records.emplace_back(s.key, s.record.siblings[0]);
		}
	}
	return encode_scan(out);
}

}  // namespace gfs
