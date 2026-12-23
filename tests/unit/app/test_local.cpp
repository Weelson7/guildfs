// the frames of the local interface: flat headers of keys and values, and frames over a socket
#include <doctest/doctest.h>

#include <string>
#include <vector>

#include "local.hpp"

namespace local = gfs::local;
namespace net = gfs::net;
using namespace std::string_literals;  // NOLINT(google-build-using-namespace): NUL bytes in text

TEST_CASE("backend frames: a header is keys and values in turn, each ending in a NUL byte"){
	const std::string text = local::header("op", "put", "size", uint64_t{12}, "big", true, "none", false,
	                                       "region", uint32_t{3}, "path", std::string("a b"));
	CHECK(text == "op\0put\0size\00012\0big\0true\0none\0false\0region\0003\0path\0a b\0"s);
	const local::Header h = local::parse_header(text).value();
	CHECK(local::field(h, "op") == "put");
	CHECK(local::whole(h, "size") == 12);
	CHECK(local::field(h, "absent").empty());
	CHECK(local::whole(h, "op", 7) == 7);  // no whole number
	CHECK(local::whole(h, "absent", 9) == 9);
	CHECK(local::whole(local::parse_header("size\0"s + "12x\0"s).value(), "size", 5) == 5);
	CHECK(local::parse_header("").value().empty());
	CHECK(local::header().empty());
	for (const std::string &bad : {"op"s, "op\0put"s, "\0put\0"s, "a\0b\0a\0c\0"s}){
		CAPTURE(bad);
		CHECK(local::parse_header(bad).error().message.find("keys and values in turn") != std::string::npos);
	}
}

TEST_CASE("backend frames: a frame round-trips, and bad lengths, sizes and stalls are errors"){
	const net::Socket listener = net::listen("127.0.0.1", 0).value();
	const auto soon = [] { return std::chrono::steady_clock::now() + std::chrono::seconds(5); };
	const net::Socket out = net::connect("127.0.0.1", net::local_port(listener), soon()).value();
	REQUIRE(net::wait(listener, net::Ready::read, soon()));
	const net::Socket in = net::accept(listener);
	const gfs::Bytes data(3, std::byte{7});
	REQUIRE(local::write_frame(out, local::header("item", "data", "bytes", uint64_t{3}), data).ok());
	REQUIRE(local::write_frame(out, local::header("op", "ls")).ok());
	const local::Frame frame = local::read_frame(in, soon()).value();
	CHECK(local::field(frame.header, "item") == "data");
	CHECK(frame.bytes == data);
	CHECK(local::read_frame(in, soon()).value().bytes.empty());
	// a length of 0 or past MAX_HEADER, a header that is not pairs, a chunk past MAX_CHUNK
	for (const std::string &raw :
	     {"\0\0\0\0"s, "\0\1\0\1"s, "\0\0\0\1x"s, "\0\0\0\x0e"s + "bytes\0"s + "1048577\0"s}){
		REQUIRE(net::send(out, std::as_bytes(std::span(raw))).value() == raw.size());
		const auto bad = local::read_frame(in, soon());
		REQUIRE_FALSE(bad.ok());
		CHECK((bad.error().message.find("at most") != std::string::npos ||
		       bad.error().message.find("in turn") != std::string::npos));
	}
	// nothing to read, or no room to write, by the deadline is a timeout
	CHECK(local::read_frame(in, std::chrono::steady_clock::now()).error().message == "receive timed out");
	const std::vector<std::byte> block(64 * gfs::KiB);
	while (net::send(out, block).value() > 0){
	}
	CHECK(local::write_frame(out, "x", {}, std::chrono::steady_clock::now()).error().message ==
	      "send timed out");
	// the end of the stream is an error
	net::close(out);
	CHECK_FALSE(local::read_frame(in, soon()).ok());
	net::close(in);
	net::close(listener);
}

TEST_CASE("backend frames: a stream that ends inside a frame's bytes is an error"){
	const net::Socket listener = net::listen("127.0.0.1", 0).value();
	const auto soon = [] { return std::chrono::steady_clock::now() + std::chrono::seconds(5); };
	const net::Socket out = net::connect("127.0.0.1", net::local_port(listener), soon()).value();
	REQUIRE(net::wait(listener, net::Ready::read, soon()));
	const net::Socket in = net::accept(listener);
	const gfs::Bytes some(2, std::byte{7});
	REQUIRE(local::write_frame(out, local::header("bytes", uint64_t{5}), some).ok());
	net::close(out);
	CHECK_FALSE(local::read_frame(in, soon()).ok());
	net::close(in);
	net::close(listener);
}
