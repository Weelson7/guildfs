// fuzzes a unit's piece hashes, as a holder answers them or a disk holds them: any input fails to
// decode, or decodes under the id its own size and hashes give and re-encodes to exactly its bytes;
// under any other id it fails
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "common/config.hpp"
#include "common/crypto.hpp"
#include "same.hpp"
#include "wire/bytes.hpp"
#include "wire/unit_ref.hpp"

namespace{

// the id the input names if it is a list of pieces; zero if it cannot be
gfs::UnitId id_of(gfs::ByteView in){
	gfs::Reader r(in);
	const uint64_t size = r.varint();
	const uint64_t count = (size + gfs::PIECE_SIZE - 1) / gfs::PIECE_SIZE;
	if (!r.ok() || size > gfs::MAX_UNIT_BYTES || r.remaining() != count * gfs::ID_SIZE){
		return {};
	}
	std::vector<gfs::Hash> hashes(count);
	for (gfs::Hash &h : hashes){
		r.fill(h.bytes);
	}
	return gfs::unit_id(size, hashes);
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	const gfs::UnitId id = id_of(in);
	GFS_ASSERT(!gfs::decode_pieces(in, gfs::UnitId{}).ok() || id == gfs::UnitId{},
	           "pieces decoded under an id they do not give");
	const gfs::Result<gfs::UnitPieces> pieces = gfs::decode_pieces(in, id);
	if (pieces.ok()){
		gfs::fuzz::same(gfs::encode_pieces(pieces.value()), in);
	} else{
		GFS_ASSERT(id == gfs::UnitId{}, "pieces that name their id did not decode under it");
	}
	return 0;
}
