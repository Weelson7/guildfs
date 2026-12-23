// fuzzes session messages, which arrive from any peer that connects (Architecture §12.2): the first
// byte picks the decoder, and whatever decodes re-encodes to exactly the input
#include <cstddef>
#include <cstdint>
#include <span>

#include "common/assert.hpp"
#include "transport/tcp_direct/session.hpp"

namespace{

void same(const gfs::Bytes &out, gfs::ByteView in){
	GFS_ASSERT(out.size() == in.size(), "decode then encode changed the length");
	for (size_t i = 0; i < out.size(); ++i){
		GFS_ASSERT(out[i] == in[i], "decode then encode changed a byte");
	}
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	if (size == 0){
		return 0;
	}
	const gfs::ByteView in = std::as_bytes(std::span(data + 1, size - 1));
	switch (data[0] % 4){
		case 0:
			if (const auto h = gfs::decode_hello(in); h.ok()){
				same(gfs::encode_hello(h.value()), in);
			}
			break;
		case 1:
			if (const auto a = gfs::decode_auth(in); a.ok()){
				same(gfs::encode_auth(a.value()), in);
			}
			break;
		case 2:
			if (const auto q = gfs::decode_request(gfs::Bytes(in.begin(), in.end())); q.ok()){
				same(gfs::encode_request(q.value().type, q.value().payload), in);
			}
			break;
		default:
			if (const auto r = gfs::decode_response(gfs::Bytes(in.begin(), in.end())); r.ok()){
				same(gfs::encode_response(r.value()), in);
			}
			break;
	}
	return 0;
}
