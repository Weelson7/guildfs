// fuzzes the lz4 codec's decoder: any input fails to decode, or decodes to at most its limit, and
// what it gives encodes again to bytes that decode to the same
#include <cstddef>
#include <cstdint>
#include <span>

#include "codec/lz4/lz4.hpp"
#include "common/assert.hpp"
#include "common/config.hpp"

namespace{

constexpr uint64_t LIMIT = gfs::MiB;  // what a decode may give

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	gfs::Lz4Codec codec;
	const gfs::Result<gfs::Bytes> plain = codec.decode(std::as_bytes(std::span(data, size)), LIMIT);
	if (plain.ok()){
		GFS_ASSERT(plain.value().size() <= LIMIT, "lz4 decoded past its limit");
		const gfs::Result<gfs::Bytes> again = codec.encode(plain.value());
		const gfs::Result<gfs::Bytes> back =
			again.ok() ? codec.decode(again.value(), LIMIT) : gfs::Result<gfs::Bytes>(again.error());
		GFS_ASSERT(back.ok() && back.value() == plain.value(), "lz4 decoded, encoded, decoded otherwise");
	}
	return 0;
}
