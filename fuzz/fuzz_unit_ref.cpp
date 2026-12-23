#include <cstddef>
#include <cstdint>
#include <span>

#include "common/assert.hpp"
#include "wire/unit_ref.hpp"

// any input fails to decode or re-encodes to exactly its bytes
extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	const gfs::Result<gfs::UnitRef> ref = gfs::decode_unit_ref(in);
	if (!ref.ok()){
		GFS_ASSERT(size < gfs::UNIT_REF_SIZE, "a long enough input failed to decode");
		return 0;
	}
	gfs::Bytes out;
	gfs::encode_unit_ref(ref.value(), out);
	GFS_ASSERT(out.size() == gfs::UNIT_REF_SIZE, "encoded reference has the wrong size");
	for (size_t i = 0; i < out.size(); ++i){
		GFS_ASSERT(out[i] == in[i], "decode then encode changed a byte");
	}
	return 0;
}
