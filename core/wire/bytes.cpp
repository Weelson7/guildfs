#include "wire/bytes.hpp"

#include <algorithm>
#include <climits>

namespace gfs{

namespace{

constexpr unsigned VARINT_PAYLOAD_BITS = CHAR_BIT - 1;
constexpr uint8_t VARINT_PAYLOAD_MASK = (1U << VARINT_PAYLOAD_BITS) - 1U;
constexpr uint8_t VARINT_MORE = 1U << VARINT_PAYLOAD_BITS;
constexpr unsigned UINT64_BITS = sizeof(uint64_t) * CHAR_BIT;

template <typename T>
void put_le(Bytes &out, T value){
	for (size_t i = 0; i < sizeof(T); ++i){
		out.push_back(static_cast<std::byte>(static_cast<uint8_t>(value >> (CHAR_BIT * i))));
	}
}

template <typename T>
T get_le(ByteView b){
	T value = 0;
	for (size_t i = 0; i < b.size(); ++i){
		value |= std::to_integer<T>(b[i]) << (CHAR_BIT * i);
	}
	return value;
}

}  // namespace

void Writer::u32(uint32_t value) { put_le(*out_, value); }

void Writer::u64(uint64_t value) { put_le(*out_, value); }

void Writer::varint(uint64_t value){
	while (value > VARINT_PAYLOAD_MASK){
		u8(static_cast<uint8_t>((value & VARINT_PAYLOAD_MASK) | VARINT_MORE));
		value >>= VARINT_PAYLOAD_BITS;
	}
	u8(static_cast<uint8_t>(value));
}

ByteView Reader::fixed(size_t size){
	if (!ok_ || size > remaining()){
		ok_ = false;
		return {};
	}
	const ByteView out = in_.subspan(position_, size);
	position_ += size;
	return out;
}

uint8_t Reader::u8(){
	const ByteView b = fixed(1);
	return b.empty() ? 0 : std::to_integer<uint8_t>(b[0]);
}

uint32_t Reader::u32() { return get_le<uint32_t>(fixed(sizeof(uint32_t))); }

uint64_t Reader::u64() { return get_le<uint64_t>(fixed(sizeof(uint64_t))); }

// canonical LEB128: at most 64 bits and no trailing zero group, so every value has one encoding
uint64_t Reader::varint(){
	uint64_t value = 0;
	for (unsigned shift = 0; shift < UINT64_BITS; shift += VARINT_PAYLOAD_BITS){
		const uint8_t byte = u8();
		const uint64_t payload = byte & VARINT_PAYLOAD_MASK;
		if (!ok_ || (shift > 0 && byte == 0) || (payload << shift) >> shift != payload){
			fail();
			return 0;
		}
		value |= payload << shift;
		if ((byte & VARINT_MORE) == 0){
			return value;
		}
	}
	fail();
	return 0;
}

ByteView Reader::blob(size_t max_size){
	const uint64_t size = varint();
	// SIZE_MAX fails the read, fixed() then reads nothing
	return fixed(size > max_size ? SIZE_MAX : static_cast<size_t>(size));
}

void Reader::fill(std::span<uint8_t> out){
	std::ranges::fill(out, uint8_t{0});
	std::ranges::transform(fixed(out.size()), out.begin(),
	                       [](std::byte b) { return std::to_integer<uint8_t>(b); });
}

}  // namespace gfs
