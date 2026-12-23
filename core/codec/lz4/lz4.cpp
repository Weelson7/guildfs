#include "codec/lz4/lz4.hpp"

#include <lz4.h>

#include <algorithm>
#include <cstddef>
#include <string>

#include "common/assert.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr size_t SIZE_BYTES = sizeof(uint32_t);
constexpr uint32_t STORED = 1U << 31U;  // the top bit of the size: the bytes follow as is

const char *chars(ByteView b) { return static_cast<const char *>(static_cast<const void *>(b.data())); }

char *chars(Bytes &b, size_t at) { return static_cast<char *>(static_cast<void *>(b.data() + at)); }

}  // namespace

// the size, then its block, or the bytes as they are when the block would not be smaller
Result<Bytes> Lz4Codec::encode(ByteView in){
	GFS_ASSERT(in.size() <= LZ4_MAX_INPUT_SIZE, "lz4 compresses at most LZ4_MAX_INPUT_SIZE bytes");
	const auto size = static_cast<int>(in.size());
	const int bound = LZ4_compressBound(size);
	Bytes out(SIZE_BYTES + static_cast<size_t>(bound));
	const int written = in.empty() ? 0 : LZ4_compress_default(chars(in), chars(out, SIZE_BYTES), size, bound);
	GFS_ASSERT(written > 0 || in.empty(), "lz4 failed within its own bound");
	const bool stored = written >= size;
	if (stored){
		std::ranges::copy(in, out.begin() + static_cast<std::ptrdiff_t>(SIZE_BYTES));
	}
	out.resize(SIZE_BYTES + static_cast<size_t>(stored ? size : written));
	Bytes field;
	Writer(field).u32(static_cast<uint32_t>(size) | (stored ? STORED : 0));
	std::ranges::copy(field, out.begin());
	return out;
}

// refuses a size past `max_bytes` before allocating, and a block that does not yield it exactly
Result<Bytes> Lz4Codec::decode(ByteView in, uint64_t max_bytes){
	Reader r(in);
	const uint32_t field = r.u32();
	const uint32_t size = field & ~STORED;
	const uint64_t limit = std::min<uint64_t>(max_bytes, LZ4_MAX_INPUT_SIZE);
	if (!r.ok() || size > limit ||
	    in.size() - SIZE_BYTES > static_cast<size_t>(LZ4_compressBound(static_cast<int>(size)))){
		return Error{"lz4: " + std::to_string(in.size()) + " bytes announce " + std::to_string(size) +
		             ", past the " + std::to_string(limit) + "-byte limit or what a block of it takes"};
	}
	const ByteView block = in.subspan(SIZE_BYTES);
	const bool stored = (field & STORED) != 0;
	Bytes out = stored ? Bytes(block.begin(), block.end()) : Bytes(size);
	// an empty segment is always stored as is: a block of none is refused, not given to lz4
	const bool decodable = !stored && size > 0;
	const size_t kept = stored ? block.size() : 1;
	const int got = decodable ? LZ4_decompress_safe(chars(block), chars(out, 0),
	                                                static_cast<int>(block.size()), static_cast<int>(size))
	                          : static_cast<int>(kept);
	if (got != static_cast<int>(size)){
		return Error{"lz4: the block does not decode to the " + std::to_string(size) + " bytes it announces"};
	}
	return out;
}

}  // namespace gfs
