// fuzzes version vectors, which arrive from other peers in path records (Architecture §13.2): any
// input fails to decode or re-encodes to exactly itself, and merges with itself unchanged
#include <cstddef>
#include <cstdint>
#include <span>

#include "common/assert.hpp"
#include "manifest/version_vector.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	const gfs::Result<gfs::VersionVector> decoded = gfs::VersionVector::decode(in);
	if (!decoded.ok()){
		return 0;
	}
	const gfs::VersionVector &v = decoded.value();
	const gfs::Bytes out = v.encode();
	GFS_ASSERT(out.size() == size, "decode then encode changed the length");
	for (size_t i = 0; i < size; ++i){
		GFS_ASSERT(out[i] == in[i], "decode then encode changed a byte");
	}
	gfs::VersionVector merged = v;
	GFS_ASSERT(merged.merge(v).ok() && merged == v, "merging a vector with itself changed it");
	return 0;
}
