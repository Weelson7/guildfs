// little-endian integers, LEB128 varints and length-prefixed blobs, for every format that crosses a
// trust boundary (frames, certificates, manifests); Writer appends to a buffer it does not own
// Reader never reads past its input: an overrun or a non-canonical varint fails it, later reads give
// zeros, and the caller checks ok() once at the end
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#include "common/types.hpp"

namespace gfs{

class Writer{
public:
	explicit Writer(Bytes &out) : out_(&out) {}

	void u8(uint8_t value) { out_->push_back(static_cast<std::byte>(value)); }
	void u32(uint32_t value);
	void u64(uint64_t value);
	void varint(uint64_t value);
	void fixed(ByteView bytes) { out_->insert(out_->end(), bytes.begin(), bytes.end()); }
	void blob(ByteView bytes){  // varint length, then the bytes
		varint(bytes.size());
		fixed(bytes);
	}

private:
	Bytes *out_;
};

class Reader{
public:
	explicit Reader(ByteView in) : in_(in) {}

	[[nodiscard]] uint8_t u8();
	[[nodiscard]] uint32_t u32();
	[[nodiscard]] uint64_t u64();
	[[nodiscard]] uint64_t varint();
	[[nodiscard]] ByteView fixed(size_t size);
	[[nodiscard]] ByteView blob(size_t max_size);
	// copies the next out.size() bytes into `out`, zeros past an overrun
	void fill(std::span<uint8_t> out);
	// marks the reader failed, so a format check reads like a bounds check
	void fail() { ok_ = false; }
	// fails it unless `holds`
	void fail_unless(bool holds) { ok_ = ok_ && holds; }

	[[nodiscard]] bool ok() const { return ok_; }
	[[nodiscard]] bool at_end() const { return ok_ && position_ == in_.size(); }
	[[nodiscard]] size_t remaining() const { return in_.size() - position_; }
	[[nodiscard]] size_t position() const { return position_; }

private:
	ByteView in_;
	size_t position_ = 0;
	bool ok_ = true;
};

}  // namespace gfs
