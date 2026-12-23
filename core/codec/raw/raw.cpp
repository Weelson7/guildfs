#include "codec/raw/raw.hpp"

#include <string>

namespace gfs{

CodecId RawCodec::id() const { return CodecId::raw; }

Result<Bytes> RawCodec::encode(ByteView in) { return Bytes(in.begin(), in.end()); }

Result<Bytes> RawCodec::decode(ByteView in, uint64_t max_bytes){
	if (in.size() > max_bytes){
		return Error{"raw: " + std::to_string(in.size()) + " bytes exceed the " + std::to_string(max_bytes) +
		             "-byte limit"};
	}
	return Bytes(in.begin(), in.end());
}

}  // namespace gfs
