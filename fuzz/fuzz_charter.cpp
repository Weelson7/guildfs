// fuzzes a charter and a sealed charter as keepers serve them: any input fails to decode as either
// or re-encodes to exactly its bytes
#include <cstddef>
#include <cstdint>
#include <span>

#include "charter/charter.hpp"
#include "same.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	const gfs::Result<gfs::Charter> charter = gfs::decode_charter(in);
	if (charter.ok()){
		gfs::fuzz::same(gfs::encode_charter(charter.value()), in);
	}
	const gfs::Result<gfs::SealedCharter> sealed = gfs::decode_sealed(in);
	if (sealed.ok()){
		gfs::fuzz::same(gfs::encode_sealed(sealed.value()), in);
	}
	return 0;
}
