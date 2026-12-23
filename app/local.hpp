// the frames of the local interface the backend serves to its machine's clients (backend.hpp,
// docs/LocalInterface.md), both ways: a 4 byte big-endian length, a header of that length, then as
// many raw bytes as its "bytes" field announces; stateless
// a header is flat: keys and values in turn, each a UTF-8 string ending in a NUL byte, no key twice,
// numbers in decimal, booleans as true or false, so it needs no escapes and no parser
#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "common/config.hpp"
#include "common/result.hpp"
#include "common/types.hpp"
#include "net/api.hpp"

namespace gfs::local{

inline constexpr uint64_t VERSION = 1;
inline constexpr uint32_t MAX_HEADER = 64 * KiB;
inline constexpr uint64_t MAX_CHUNK = MiB;  // raw bytes in one frame
// how long the rest of a frame may take once its length arrived, and a frame sent
inline constexpr std::chrono::seconds IO_TIMEOUT{30};

using Header = std::map<std::string, std::string, std::less<>>;

[[nodiscard]] Result<Header> parse_header(std::string_view text);
// the value of `key`, "" if there is none; and as a whole number, `otherwise` if it is none
[[nodiscard]] std::string field(const Header &h, std::string_view key);
[[nodiscard]] uint64_t whole(const Header &h, std::string_view key, uint64_t otherwise = 0);

// the text of one value
inline std::string text_of(std::string_view s) { return std::string(s); }
inline std::string text_of(const char *s) { return s; }
inline std::string text_of(bool b) { return b ? "true" : "false"; }
inline std::string text_of(uint32_t n) { return std::to_string(n); }
inline std::string text_of(uint64_t n) { return std::to_string(n); }

// NOLINTBEGIN(cppcoreguidelines-pro-bounds-array-to-pointer-decay): string literals are keys
inline void add_fields(std::string & /*out*/) {}
template <typename V, typename... T>
void add_fields(std::string &out, std::string_view key, const V &value, const T &...rest){
	out.append(key).append(1, '\0').append(text_of(value)).append(1, '\0');
	add_fields(out, rest...);
}

// a header of keys and values in turn: header("op", "read", "path", path, "offset", 0)
template <typename... T>
[[nodiscard]] std::string header(const T &...pairs){
	std::string out;
	add_fields(out, pairs...);
	return out;
}
// NOLINTEND(cppcoreguidelines-pro-bounds-array-to-pointer-decay)

struct Frame{
	Header header;
	Bytes bytes;
};

// reads one frame: its length must arrive before `first`, the rest within IO_TIMEOUT after it;
// its bytes go to `into` when they fit there, and `bytes` then stays empty
[[nodiscard]] Result<Frame> read_frame(net::Socket socket, net::Deadline first, std::span<std::byte> into = {});
// writes `header` then `bytes`, which the header must announce
[[nodiscard]] Result<void> write_frame(net::Socket socket, std::string_view header, ByteView bytes = {},
                                       net::Deadline deadline = std::chrono::steady_clock::now() +
                                                                IO_TIMEOUT);

}  // namespace gfs::local
