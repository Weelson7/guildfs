// TcpDirect endpoints for keys(n) on loopback, all in one address book, and the calls the
// tcp_direct tests make between them
#pragma once

#include <doctest/doctest.h>

#include <chrono>
#include <cstring>
#include <memory>
#include <utility>

#include "discovery/static_address_book/static_address_book.hpp"
#include "support/fixtures.hpp"
#include "transport/tcp_direct/tcp_direct.hpp"

namespace gfs::test{

// what a transport is handed to find peers: the addresses `book` knows
inline TcpDirect::Addresses asking(const IPeerDiscovery &book){
	return [&book](const PeerId &peer) { return book.addresses(peer); };
}

inline PeerAddress loopback(uint16_t port){
	return PeerAddress{.kind = PathKind::direct, .host = "127.0.0.1", .port = port, .relay = {}};
}

struct Loopback{
	StaticAddressBook book;

	std::unique_ptr<TcpDirect> open(uint8_t n, uint16_t port = 0){
		TcpEndpoint e = endpoint(n);
		e.port = port;
		return open_with(n, std::move(e));
	}

	static TcpEndpoint endpoint(uint8_t n){
		const KeyPair self = keys(n);
		TcpEndpoint e;
		e.self = self;
		e.credential = {.subject = self.public_key, .proof = text("chain")};
		return e;
	}

	std::unique_ptr<TcpDirect> open_with(uint8_t n, TcpEndpoint e){
		auto t = TcpDirect::open(std::move(e), asking(book));
		REQUIRE(t.ok());
		book.learn(keys(n).public_key, loopback(t.value()->port()));
		return std::move(t).value();
	}
};

inline Call to(uint8_t n, ByteView payload,
               std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)){
	return Call{
		.to = keys(n).public_key, .type = FrameType::shard_get, .payload = payload, .timeout = timeout};
}

// answers with the caller's key, then the payload
inline Handler echo(){
	return [](const Credential &from, FrameType, ByteView payload){
		Bytes out(from.subject.bytes.size());
		std::memcpy(out.data(), from.subject.bytes.data(), out.size());
		out.insert(out.end(), payload.begin(), payload.end());
		return Result<Bytes>(out);
	};
}

}  // namespace gfs::test
