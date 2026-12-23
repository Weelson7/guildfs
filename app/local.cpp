#include "local.hpp"

#include <array>
#include <charconv>
#include <span>

namespace gfs::local{

namespace{

using Clock = std::chrono::steady_clock;
constexpr size_t LENGTH_BYTES = 4;
constexpr unsigned BYTE_BITS = 8;

// sends all of `out`, or fills all of `in` when `out` is empty, before the deadline; a send or
// receive that finds nothing to do after a spurious wake-up waits again
Result<void> move_all(net::Socket socket, ByteView out, std::span<std::byte> in, net::Deadline deadline){
	const bool sending = !out.empty();
	for (size_t done = 0; done < (sending ? out.size() : in.size());){
		Result<size_t> n = Error{sending ? "send timed out" : "receive timed out"};
		if (net::wait(socket, sending ? net::Ready::write : net::Ready::read, deadline)){
			n = sending ? net::send(socket, out.subspan(done)) : net::receive(socket, in.subspan(done));
		}
		GFS_TRY(n);
		done += n.value();
	}
	return {};
}

}  // namespace

Result<Header> parse_header(std::string_view text){
	Header h;
	for (size_t at = 0; at < text.size();){
		const size_t key_end = text.find('\0', at);
		const size_t end = key_end == std::string_view::npos ? key_end : text.find('\0', key_end + 1);
		if (end == std::string_view::npos || key_end == at ||
		    !h.emplace(text.substr(at, key_end - at), text.substr(key_end + 1, end - key_end - 1)).second){
			return Error{"a header is keys and values in turn, each ending in a NUL byte, no key twice"};
		}
		at = end + 1;
	}
	return h;
}

std::string field(const Header &h, std::string_view key){
	const auto it = h.find(key);
	return it == h.end() ? "" : it->second;
}

uint64_t whole(const Header &h, std::string_view key, uint64_t otherwise){
	const std::string v = field(h, key);
	uint64_t n = 0;
	const auto read = std::from_chars(v.data(), v.data() + v.size(), n);
	return read.ec == std::errc{} && read.ptr == v.data() + v.size() ? n : otherwise;
}

Result<Frame> read_frame(net::Socket socket, net::Deadline first, std::span<std::byte> into){
	std::array<std::byte, LENGTH_BYTES> length{};
	Result<void> got = move_all(socket, {}, length, first);
	uint32_t n = 0;
	for (const std::byte b : length){
		n = (n << BYTE_BITS) | std::to_integer<uint32_t>(b);
	}
	if (got.ok() && (n == 0 || n > MAX_HEADER)){
		got = Error{"a header of " + std::to_string(n) + " bytes; at most " + std::to_string(MAX_HEADER)};
	}
	std::string text(got.ok() ? n : 0, '\0');
	const net::Deadline rest = Clock::now() + IO_TIMEOUT;
	got = got.ok() ? move_all(socket, {}, std::as_writable_bytes(std::span(text)), rest) : got;
	Result<Header> parsed = got.ok() ? parse_header(text) : Result<Header>(got.error());
	GFS_TRY(parsed);
	Frame frame{.header = std::move(parsed).value(), .bytes = Bytes()};
	const uint64_t size = whole(frame.header, "bytes");
	if (size > MAX_CHUNK){
		return Error{"a frame of " + std::to_string(size) + " bytes; at most " + std::to_string(MAX_CHUNK)};
	}
	frame.bytes.resize(size > into.size() ? size : 0);
	got = move_all(socket, {}, size > into.size() ? std::span(frame.bytes) : into.first(size), rest);
	return got.ok() ? Result<Frame>(std::move(frame)) : Result<Frame>(got.error());
}

Result<void> write_frame(net::Socket socket, std::string_view header, ByteView bytes,
                         net::Deadline deadline){
	std::array<std::byte, LENGTH_BYTES> length{};
	const auto n = static_cast<uint32_t>(header.size());
	for (size_t i = 0; i < LENGTH_BYTES; ++i){
		length.at(i) = static_cast<std::byte>(n >> (BYTE_BITS * (LENGTH_BYTES - 1 - i)));
	}
	Result<void> sent = move_all(socket, length, {}, deadline);
	sent = sent.ok() ? move_all(socket, std::as_bytes(std::span(header)), {}, deadline) : sent;
	return sent.ok() && !bytes.empty() ? move_all(socket, bytes, {}, deadline) : sent;
}

}  // namespace gfs::local
