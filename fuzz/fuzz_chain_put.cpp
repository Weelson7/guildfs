// fuzzes a chained put, as a holder reads it from the writer or the holder before it: any input
// fails to decode or re-encodes to exactly its bytes
#include <cstddef>
#include <cstdint>
#include <span>

#include "engine/standard/segment_io.hpp"
#include "same.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	const gfs::Result<gfs::ChainPut> put = gfs::decode_chain_put(in);
	if (put.ok()){
		gfs::fuzz::same(gfs::encode_chain_put(put.value()), in);
	}
	return 0;
}
