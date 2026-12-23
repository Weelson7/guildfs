// fuzzes a member record as rendezvous reads it from the keepers: any input fails to decode or
// re-encodes to exactly its bytes
#include <cstddef>
#include <cstdint>
#include <span>

#include "discovery/rendezvous/rendezvous.hpp"
#include "same.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	const gfs::Result<gfs::Announcement> announcement = gfs::decode_announcement(in);
	if (announcement.ok()){
		gfs::fuzz::same(gfs::encode_announcement(announcement.value()), in);
	}
	return 0;
}
