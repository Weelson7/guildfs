// wire encoding of a unit reference (Architecture §12.2): layer u32 little-endian, then the unit id
// and of a unit's pieces: its size as a varint, then a hash per PIECE_SIZE piece
// the decoders take hostile input: decode_unit_ref reads only the first UNIT_REF_SIZE bytes,
// decode_pieces refuses a list whose count or id does not match
#pragma once

#include "common/crypto.hpp"
#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

void encode_unit_ref(const UnitRef &ref, Bytes &out);
[[nodiscard]] Result<UnitRef> decode_unit_ref(ByteView in);

[[nodiscard]] Bytes encode_pieces(const UnitPieces &pieces);
[[nodiscard]] Result<UnitPieces> decode_pieces(ByteView in, const UnitId &id);

}  // namespace gfs
