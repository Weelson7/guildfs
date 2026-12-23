// fuzzes manifests (Roadmap P1): any input fails to decode or re-encodes to exactly its bytes, and
// checking the signature and approvals of what decodes never crashes
#include <cstddef>
#include <cstdint>
#include <span>

#include "common/assert.hpp"
#include "manifest/manifest.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	const gfs::Result<gfs::Manifest> manifest = gfs::decode_manifest(in);
	if (!manifest.ok()){
		return 0;
	}
	const gfs::Bytes out = gfs::encode_manifest(manifest.value());
	GFS_ASSERT(out.size() == size, "decode then encode changed the length");
	for (size_t i = 0; i < size; ++i){
		GFS_ASSERT(out[i] == in[i], "decode then encode changed a byte");
	}
	(void)gfs::signed_by_author(manifest.value());
	(void)gfs::check_approvals(manifest.value(), 1,
	                           [](const gfs::Approval &) { return gfs::Result<void>{}; });
	return 0;
}
