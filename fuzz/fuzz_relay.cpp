// fuzzes a relay request, the first bytes a relay reads from a stranger: any input fails to decode
// or re-encodes to exactly its bytes
#include <cstddef>
#include <cstdint>
#include <span>

#include "same.hpp"
#include "transport/tcp_direct/session.hpp"

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	const gfs::Result<gfs::RelayRequest> request = gfs::decode_relay(in);
	if (request.ok()){
		gfs::fuzz::same(gfs::encode_relay(request.value()), in);
	}
	return 0;
}
