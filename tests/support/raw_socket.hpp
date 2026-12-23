// a test's own end of a TCP connection, over core/net/api.hpp so it runs on every OS
// blocking calls that each give up after RAW_SOCKET_TIMEOUT, so a regression fails its test
// instead of hanging the suite; peers that lie, stall or leave are written with these
#pragma once

#include <doctest/doctest.h>

#include <chrono>
#include <cstdint>
#include <span>

#include "common/types.hpp"
#include "net/api.hpp"

namespace gfs::test{

inline constexpr std::chrono::seconds RAW_SOCKET_TIMEOUT{10};

inline net::Deadline raw_deadline() { return std::chrono::steady_clock::now() + RAW_SOCKET_TIMEOUT; }

// connected to a node on loopback
inline net::Socket connect_raw(uint16_t port){
	const Result<net::Socket> sock = net::connect("127.0.0.1", port, raw_deadline());
	REQUIRE(sock.ok());
	return sock.value();
}

// the next connection on `listener`, or an invalid socket after the timeout
inline net::Socket accept_raw(net::Socket listener){
	return net::wait(listener, net::Ready::read, raw_deadline()) ? net::accept(listener) : net::Socket{};
}

// sends all of `bytes`; false if the peer failed, or read nothing for the whole timeout
inline bool send_raw(net::Socket sock, ByteView bytes){
	const net::Deadline deadline = raw_deadline();
	size_t done = 0;
	while (done < bytes.size() && net::wait(sock, net::Ready::write, deadline)){
		const Result<size_t> n = net::send(sock, bytes.subspan(done));
		if (!n.ok()){
			return false;
		}
		done += n.value();
	}
	return done == bytes.size();
}

// what arrived first, as a blocking recv: its size, 0 once the peer closed, -1 on an error or
// after the timeout
inline int64_t recv_raw(net::Socket sock, std::span<std::byte> out){
	const net::Deadline deadline = raw_deadline();
	while (net::wait(sock, net::Ready::read, deadline)){
		const Result<size_t> n = net::receive(sock, out);
		if (!n.ok()){
			return n.error().message == "the connection closed" ? 0 : -1;
		}
		if (n.value() > 0){
			return static_cast<int64_t>(n.value());
		}
	}
	return -1;
}

// fills `out`, as recv with MSG_WAITALL: the bytes received, fewer if the peer closed or failed
inline size_t recv_all_raw(net::Socket sock, std::span<std::byte> out){
	size_t done = 0;
	for (int64_t n = 1; n > 0 && done < out.size(); done += n > 0 ? static_cast<size_t>(n) : 0){
		n = recv_raw(sock, out.subspan(done));
	}
	return done;
}

// a listening socket on loopback that accepts connections and never answers
struct Silent{
	net::Socket sock;
	uint16_t port = 0;
	Silent(){
		const Result<net::Socket> listening = net::listen("127.0.0.1", 0);
		REQUIRE(listening.ok());
		sock = listening.value();
		port = net::local_port(sock);
	}
	Silent(const Silent &) = delete;
	Silent &operator=(const Silent &) = delete;
	Silent(Silent &&) = delete;
	Silent &operator=(Silent &&) = delete;
	~Silent() { net::close(sock); }
};

}  // namespace gfs::test
