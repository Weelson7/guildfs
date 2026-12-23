#include "wire/unit_ref.hpp"

#include <algorithm>
#include <string>

#include "wire/bytes.hpp"

namespace gfs{

void encode_unit_ref(const UnitRef &ref, Bytes &out){
	Writer w(out);
	w.u32(ref.layer.value);
	w.fixed(std::as_bytes(std::span(ref.id.bytes)));
}

Result<UnitRef> decode_unit_ref(ByteView in){
	if (in.size() < UNIT_REF_SIZE){
		return Error{"unit reference truncated: " + std::to_string(in.size()) + " of " +
		             std::to_string(UNIT_REF_SIZE) + " bytes"};
	}
	Reader r(in.first(UNIT_REF_SIZE));
	UnitRef ref;
	ref.layer.value = r.u32();
	r.fill(ref.id.bytes);
	GFS_ASSERT(r.at_end(), "UNIT_REF_SIZE disagrees with the encoding");
	return ref;
}

Bytes encode_pieces(const UnitPieces &pieces){
	Bytes out;
	Writer w(out);
	w.varint(pieces.size);
	std::ranges::for_each(pieces.hashes, [&w](const Hash &h) { w.fixed(view(h.bytes)); });
	return out;
}

Result<UnitPieces> decode_pieces(ByteView in, const UnitId &id){
	Reader r(in);
	UnitPieces out{.size = r.varint(), .hashes = {}};
	const uint64_t count = (out.size + PIECE_SIZE - 1) / PIECE_SIZE;
	if (!r.ok() || out.size > MAX_UNIT_BYTES || r.remaining() != count * ID_SIZE){
		return Error{"the pieces of unit " + short_hex(id) + " do not decode"};
	}
	out.hashes.resize(count);
	std::ranges::for_each(out.hashes, [&r](Hash &h) { r.fill(h.bytes); });
	if (unit_id(out.size, out.hashes) != id){
		return Error{"the pieces of unit " + short_hex(id) + " do not match its id"};
	}
	return out;
}

}  // namespace gfs
