// TcpDirect over loopback, beyond the transport conformance suite: the wrong peer answering, no
// peer at all, silent and lying peers, restarts, oversized frames, large payloads and concurrent
// callers (run under TSan)
// raw peers use core/net, so every case runs on every OS; test_tcp_direct_posix.cpp has the few
// that need Linux
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "common/clock.hpp"
#include "discovery/static_address_book/static_address_book.hpp"
#include "net/api.hpp"
#include "support/fixtures.hpp"
#include "support/raw_socket.hpp"
#include "support/tcp_loopback.hpp"
#include "transport/tcp_direct/session.hpp"
#include "transport/tcp_direct/tcp_direct.hpp"
#include "wire/bytes.hpp"

using namespace std::chrono_literals;
using gfs::net::Socket;
using gfs::test::accept_raw;
using gfs::test::connect_raw;
using gfs::test::echo;
using gfs::test::loopback;
using gfs::test::Loopback;
using gfs::test::recv_all_raw;
using gfs::test::recv_raw;
using gfs::test::send_raw;
using gfs::test::Silent;
using gfs::test::to;

TEST_CASE("tcp_direct: the handler sees the caller's key and chain; the caller gets the answer"){
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	gfs::Credential seen;
	b->serve([&seen](const gfs::Credential &from, gfs::FrameType, gfs::ByteView payload){
		seen = from;
		return gfs::Result<gfs::Bytes>(gfs::Bytes(payload.begin(), payload.end()));
	});
	const gfs::Bytes ping = gfs::test::text("ping");
	const auto r = a->call(to(2, ping));
	REQUIRE(r.ok());
	CHECK(r.value() == ping);
	CHECK(seen.subject == gfs::test::keys(1).public_key);
	CHECK(seen.proof == gfs::test::text("chain"));
	CHECK(a->call(to(2, ping)).ok());  // the session is reused
}

TEST_CASE("tcp_direct: a peer at someone else's address, or at none, is an error"){
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve(echo());
	net.book.learn(gfs::test::keys(3).public_key, loopback(b->port()));
	const auto impostor = a->call(to(3, {}));
	REQUIRE_FALSE(impostor.ok());
	CHECK(impostor.error().message.find(gfs::short_hex(gfs::test::keys(2).public_key) +
	                                    " answered instead") != std::string::npos);
	const auto unknown = a->call(to(4, {}));
	REQUIRE_FALSE(unknown.ok());
	CHECK(unknown.error().message.find("no address known") != std::string::npos);
	net.book.learn(gfs::test::keys(5).public_key,
	               {.kind = gfs::PathKind::relayed, .host = "relay", .port = 1, .relay = {}});
	CHECK(a->call(to(5, {})).error().message.find("no direct address for relay") != std::string::npos);
	net.book.learn(gfs::test::keys(6).public_key,
	               {.kind = gfs::PathKind::direct, .host = "no.such.host.invalid", .port = 1, .relay = {}});
	CHECK(a->call(to(6, {})).error().message.find("cannot resolve") != std::string::npos);
}

TEST_CASE("tcp_direct: a closed port, a silent peer and a peer serving nothing"){
	Loopback net;
	auto a = net.open(1);
	uint16_t closed = 0;
	{
		auto gone = net.open(7);
		closed = gone->port();
	}
	const auto refused = a->call(to(7, {}));
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("connect to 127.0.0.1:" + std::to_string(closed)) !=
	      std::string::npos);
	const Silent silent;
	net.book.learn(gfs::test::keys(8).public_key, loopback(silent.port));
	const auto start = std::chrono::steady_clock::now();
	const auto timed_out = a->call(to(8, {}, 200ms));
	REQUIRE_FALSE(timed_out.ok());
	CHECK(timed_out.error().message.find("timed out") != std::string::npos);
	CHECK(std::chrono::steady_clock::now() - start < 2s);
	// while one caller's connect to the silent peer is still out, another's gives up at its own
	// deadline instead of waiting for the first
	std::thread first([&] { (void)a->call(to(8, {}, 1s)); });
	std::this_thread::sleep_for(100ms);
	const auto waited = a->call(to(8, {}, 100ms));
	first.join();
	REQUIRE_FALSE(waited.ok());
	CHECK(waited.error().message.find("another connect to this peer did not end in time") !=
	      std::string::npos);
	auto idle = net.open(9);
	CHECK(a->call(to(9, {})).error().message.find("serves no calls") != std::string::npos);
}

TEST_CASE("tcp_direct: a stranger that trickles its hello is cut at the handshake's deadline"){
	Loopback net;
	auto b = net.open(2);
	b->serve(echo());
	const Socket fd = connect_raw(b->port());
	gfs::Bytes length;
	gfs::Writer(length).u32(64);  // a hello of 64 bytes is announced, then one byte at a time
	REQUIRE(send_raw(fd, length));
	const auto until = std::chrono::steady_clock::now() + gfs::HANDSHAKE_TIMEOUT + 1s;
	while (std::chrono::steady_clock::now() < until){
		(void)send_raw(fd, gfs::Bytes{std::byte{1}});
		std::this_thread::sleep_for(250ms);
	}
	// bytes that move push a deadline back only as far as the frame's size at a floor rate allows,
	// which for a handshake is nothing: the peer closed, where one extension per byte kept it open
	// (an end of stream on Linux, a reset on Windows: nothing was answered either way)
	gfs::Bytes answer(1);
	CHECK(recv_raw(fd, answer) <= 0);
	gfs::net::close(fd);
}

TEST_CASE("tcp_direct: handler refusals pass through and keep the session"){
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve([](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		return gfs::Result<gfs::Bytes>(gfs::Error{"refused by handler"});
	});
	for (int i = 0; i < 3; ++i){
		const auto r = a->call(to(2, {}));
		REQUIRE_FALSE(r.ok());
		CHECK(r.error().message.find("refused by handler") != std::string::npos);
	}
}

TEST_CASE("tcp_direct: a call survives the peer restarting on the same port"){
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve(echo());
	REQUIRE(a->call(to(2, gfs::test::text("before"))).ok());
	const uint16_t port = b->port();
	b.reset();
	b = net.open(2, port);
	b->serve(echo());
	const auto after = a->call(to(2, gfs::test::text("after")));
	REQUIRE(after.ok());
}

TEST_CASE("tcp_direct: an 8 MiB payload goes both ways intact"){
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve(echo());
	const gfs::Bytes big = gfs::test::pattern(8 * gfs::MiB);
	const auto r = a->call(to(2, big, 10'000ms));
	REQUIRE(r.ok());
	CHECK(r.value().size() == gfs::ID_SIZE + big.size());
	CHECK(std::equal(big.begin(), big.end(), r.value().begin() + gfs::ID_SIZE));
}

TEST_CASE("tcp_direct: concurrent callers to several peers each get their own answers"){
	Loopback net;
	std::vector<std::unique_ptr<gfs::TcpDirect>> servers;
	for (uint8_t n = 2; n <= 4; ++n){
		servers.push_back(net.open(n));
		servers.back()->serve(echo());
	}
	auto a = net.open(1);
	std::atomic<int> good{0};
	std::vector<std::thread> callers;
	callers.reserve(6);
	for (int t = 0; t < 6; ++t){
		callers.emplace_back([&, t]{
			for (int i = 0; i < 40; ++i){
				const auto n = static_cast<uint8_t>(2 + (t + i) % 3);
				const gfs::Bytes payload = gfs::test::pattern(100, static_cast<uint8_t>(t * 40 + i));
				const auto r = a->call(to(n, payload));
				const bool ok =
					r.ok() && std::equal(payload.begin(), payload.end(), r.value().begin() + gfs::ID_SIZE);
				good += ok ? 1 : 0;
			}
		});
	}
	for (std::thread &t : callers){
		t.join();
	}
	CHECK(good == 240);
}

TEST_CASE("tcp_direct: a peer that cannot prove its key, or sends garbage, is refused"){
	// a raw server that sends a hello for keys(2) but signs with keys(3)
	Loopback net;
	auto a = net.open(1);
	const Silent raw;
	net.book.learn(gfs::test::keys(2).public_key, loopback(raw.port));
	std::thread liar([&]{
		const Socket fd = accept_raw(raw.sock);
		const gfs::Hello mine{.key = gfs::test::keys(2).public_key, .nonce = {}, .exchange = {}};
		auto frame = [&](const gfs::Bytes &body){
			gfs::Bytes out;
			gfs::Writer w(out);
			w.u32(static_cast<uint32_t>(body.size()));
			w.fixed(body);
			(void)send_raw(fd, out);
		};
		frame(gfs::encode_hello(mine));
		gfs::Bytes buffer(4096);
		(void)recv_raw(fd, buffer);
		frame(gfs::encode_auth(
			{.signature = gfs::sign(gfs::test::keys(3), "guildfs session", {}), .proof = {}}));
		// until the caller closes: closing first, with its auth unread, would reset the connection
		// and could drop this auth before the caller reads it
		while (recv_raw(fd, buffer) > 0){
		}
		gfs::net::close(fd);
	});
	const auto r = a->call(to(2, {}));
	liar.join();
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("did not prove its key") != std::string::npos);

	// a raw client that sends an oversized frame header: the server drops the session
	auto b = net.open(4);
	b->serve(echo());
	const Socket fd = connect_raw(b->port());
	const gfs::Bytes huge(4, std::byte{0xFF});
	(void)send_raw(fd, huge);
	gfs::Bytes buffer(4096);
	int64_t n = 1;
	while (n > 0){
		n = recv_raw(fd, buffer);  // the server's hello, then the close
	}
	CHECK(n == 0);
	gfs::net::close(fd);
	CHECK(a->call(to(4, gfs::test::text("still fine"))).ok());
}

namespace{

void raw_send(Socket fd, const gfs::Bytes &body){
	gfs::Bytes out;
	gfs::Writer w(out);
	w.u32(static_cast<uint32_t>(body.size()));
	w.fixed(body);
	(void)send_raw(fd, out);
}

gfs::Bytes raw_recv(Socket fd){
	gfs::Bytes header(4);
	if (recv_all_raw(fd, header) != 4){
		return {};
	}
	gfs::Bytes body(gfs::Reader(header).u32());
	(void)recv_all_raw(fd, body);
	return body;
}

// the handshake of `self` over a blocking socket, done by hand so the test can misbehave after;
// returns the channel it agreed on
gfs::Channel raw_handshake(Socket fd, const gfs::KeyPair &self, gfs::Side side){
	const gfs::KxPair exchange = gfs::kx_pair();
	const gfs::Hello mine{.key = self.public_key, .nonce = {}, .exchange = exchange.public_key};
	raw_send(fd, gfs::encode_hello(mine));
	const gfs::Hello theirs = gfs::decode_hello(raw_recv(fd)).value();
	const gfs::Signature signature = gfs::sign(self, "guildfs session", gfs::transcript(side, mine, theirs));
	raw_send(fd, gfs::encode_auth({.signature = signature, .proof = {}}));
	(void)raw_recv(fd);
	const auto keys = gfs::session_keys(exchange, theirs.exchange, side == gfs::Side::initiator);
	return {.keys = keys.value_or(gfs::SessionKeys{}), .sent = 0, .received = 0};
}

// a raw peer for keys(2): accepts once, completes the handshake, then runs `misbehave`
template <typename F>
std::thread raw_peer(const Silent &listener, F misbehave){
	return std::thread([&listener, misbehave]{
		const Socket fd = accept_raw(listener.sock);
		(void)raw_handshake(fd, gfs::test::keys(2), gfs::Side::responder);
		misbehave(fd);
		gfs::net::close(fd);
	});
}

}  // namespace

TEST_CASE("tcp_direct: a peer that stops reading makes a large send time out"){
	Loopback net;
	auto a = net.open(1);
	const Silent raw;
	net.book.learn(gfs::test::keys(2).public_key, loopback(raw.port));
	std::atomic<bool> done{false};
	std::thread peer = raw_peer(raw, [&done](Socket){
		while (!done){
			std::this_thread::sleep_for(10ms);
		}
	});
	const gfs::Bytes big = gfs::test::pattern(32 * gfs::MiB);
	const auto r = a->call(to(2, big, 300ms));
	done = true;
	peer.join();
	CHECK_FALSE(r.ok());
}

TEST_CASE("tcp_direct: a response cut short, or a garbage auth, is an error"){
	Loopback net;
	auto a = net.open(1);
	{
		const Silent raw;
		net.book.learn(gfs::test::keys(2).public_key, loopback(raw.port));
		std::thread peer = raw_peer(raw, [](Socket fd){
			(void)raw_recv(fd);  // the request
			gfs::Bytes partial;
			gfs::Writer w(partial);
			w.u32(100);
			w.fixed(gfs::Bytes(10));
			(void)send_raw(fd, partial);
		});
		CHECK_FALSE(a->call(to(2, gfs::test::text("q"), 500ms)).ok());
		peer.join();
	}
	const Silent liar;
	net.book.learn(gfs::test::keys(3).public_key, loopback(liar.port));
	std::thread peer([&liar]{
		const Socket fd = accept_raw(liar.sock);
		raw_send(fd, gfs::encode_hello({.key = gfs::test::keys(3).public_key, .nonce = {}, .exchange = {}}));
		(void)raw_recv(fd);
		raw_send(fd, gfs::test::text("not an auth"));
		(void)raw_recv(fd);
		gfs::net::close(fd);
	});
	const auto r = a->call(to(3, {}, 500ms));
	peer.join();
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("malformed auth") != std::string::npos);
}

TEST_CASE("tcp_direct: an unknown request type closes the caller's session"){
	Loopback net;
	auto b = net.open(4);
	b->serve(echo());
	const Socket fd = connect_raw(b->port());
	gfs::Channel channel = raw_handshake(fd, gfs::test::keys(5), gfs::Side::initiator);
	raw_send(fd, channel.seal(gfs::Bytes{std::byte{99}}));
	gfs::Bytes buffer(16);
	CHECK(recv_raw(fd, buffer) == 0);
	gfs::net::close(fd);
}

TEST_CASE("tcp_direct: an unresolvable listening host is an error"){
	const gfs::StaticAddressBook book;
	const auto r = gfs::TcpDirect::open(
		{.self = gfs::test::keys(1), .credential = {}, .host = "no.such.host.invalid", .port = 0},
		gfs::test::asking(book));
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("cannot resolve") != std::string::npos);
}

TEST_CASE("tcp_direct: an accept with no connection waiting gives no socket, at once"){
	const Socket listener = gfs::net::listen("127.0.0.1", 0).value();
	CHECK_FALSE(gfs::net::accept(listener).valid());
	gfs::net::close(listener);
}

TEST_CASE("tcp_direct: a connect that cannot complete at all is an error"){
	Loopback net;
	auto a = net.open(1);
	// a broadcast address refuses TCP outright
	net.book.learn(gfs::test::keys(3).public_key,
	               {.kind = gfs::PathKind::direct, .host = "255.255.255.255", .port = 9, .relay = {}});
	CHECK_FALSE(a->call(to(3, {}, 300ms)).ok());
}

TEST_CASE("tcp_direct: a caller gone before its large answer leaves the server serving"){
	Loopback net;
	auto b = net.open(4);
	b->serve([](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		std::this_thread::sleep_for(100ms);
		return gfs::Result<gfs::Bytes>(gfs::test::pattern(32 * gfs::MiB));
	});
	const Socket fd = connect_raw(b->port());
	gfs::Channel channel = raw_handshake(fd, gfs::test::keys(5), gfs::Side::initiator);
	raw_send(fd, channel.seal(gfs::encode_request(gfs::FrameType::shard_get, {})));
	gfs::net::close(fd);
	std::this_thread::sleep_for(300ms);
	auto a = net.open(1);
	b->serve(echo());
	CHECK(a->call(to(4, gfs::test::text("next"))).ok());
}

TEST_CASE("tcp_direct: a peer reflecting the node's own handshake is refused and counted"){
	Loopback net;
	auto a = net.open(1);
	a->serve(echo());
	const Socket fd = connect_raw(a->port());
	// a hello under the node's own key, as if its own were sent back
	raw_send(fd, gfs::encode_hello({.key = gfs::test::keys(1).public_key, .nonce = {1}, .exchange = {}}));
	gfs::Bytes buffer(4096);
	while (recv_raw(fd, buffer) > 0){
	}  // the node's own hello, then the close
	gfs::net::close(fd);
	for (int i = 0; i < 100 && a->refused() == 0; ++i){
		std::this_thread::sleep_for(10ms);
	}
	CHECK(a->refused() >= 1);
}

TEST_CASE("tcp_direct: an oversized handshake frame is refused before it is read"){
	Loopback net;
	auto a = net.open(1);
	const Socket fd = connect_raw(a->port());
	gfs::Bytes header;
	gfs::Writer(header).u32(static_cast<uint32_t>(gfs::MAX_HANDSHAKE_FRAME_BYTES + 1));
	(void)send_raw(fd, header);
	gfs::Bytes buffer(4096);
	int64_t n = 1;
	while (n > 0){
		n = recv_raw(fd, buffer);  // the node's hello, then the close
	}
	gfs::net::close(fd);
	for (int i = 0; i < 100 && a->refused() == 0; ++i){
		std::this_thread::sleep_for(10ms);
	}
	CHECK(a->refused() == 1);
}

TEST_CASE("tcp_direct: sessions over the inbound limit are closed and counted"){
	Loopback net;
	auto a = net.open(1);
	std::vector<Socket> fds;
	for (size_t i = 0; i < gfs::MAX_INBOUND_SESSIONS + 4; ++i){
		const Socket fd = connect_raw(a->port());
		fds.push_back(fd);
	}
	for (int i = 0; i < 300 && a->refused() < 4; ++i){
		std::this_thread::sleep_for(10ms);
	}
	CHECK(a->refused() >= 4);
	std::ranges::for_each(fds, gfs::net::close);
}

TEST_CASE("tcp_direct: members beyond the inbound limit are refused and counted"){
	Loopback net;
	auto server = net.open(200);
	server->serve(echo());
	std::vector<std::unique_ptr<gfs::TcpDirect>> callers;
	callers.reserve(gfs::MAX_INBOUND_SESSIONS + 1);
	size_t refused = 0;
	for (size_t i = 1; i <= gfs::MAX_INBOUND_SESSIONS + 1; ++i){
		callers.push_back(net.open(static_cast<uint8_t>(i)));
		refused += callers.back()->call(to(200, gfs::test::text("hi"))).ok() ? 0 : 1;
	}
	CHECK(refused == 1);  // each caller keeps its session open: the last one finds no place
	CHECK(server->refused() >= 1);
}

TEST_CASE("tcp_direct: connections that never finish a handshake cannot keep a member out"){
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve(echo());
	std::vector<Socket> fds;
	for (size_t i = 0; i < gfs::MAX_PENDING_HANDSHAKES + 2; ++i){
		const Socket fd = connect_raw(b->port());
		fds.push_back(fd);
	}
	// the member's connection takes the place of the oldest silent one
	CHECK(a->call(to(2, gfs::test::text("in"))).ok());
	std::ranges::for_each(fds, gfs::net::close);
}

TEST_CASE("tcp_direct: a caller waiting on a session that fails never reads its late reply"){
	const gfs::Bytes slow = gfs::test::text("slow");  // first, so it outlives b's handler
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve([&slow](const gfs::Credential &, gfs::FrameType, gfs::ByteView payload){
		if (std::ranges::equal(payload, slow)){
			std::this_thread::sleep_for(400ms);
		}
		return gfs::Result<gfs::Bytes>(gfs::Bytes(payload.begin(), payload.end()));
	});
	REQUIRE(a->call(to(2, gfs::test::text("warm"))).ok());  // one session, shared below
	gfs::Result<gfs::Bytes> waited = gfs::Error{"not called"};
	std::thread first([&] { CHECK_FALSE(a->call(to(2, slow, 100ms)).ok()); });
	std::this_thread::sleep_for(30ms);  // the second caller now waits for the busy session
	std::thread second([&] { waited = a->call(to(2, gfs::test::text("mine"))); });
	first.join();
	second.join();
	REQUIRE(waited.ok());
	CHECK(waited.value() == gfs::test::text("mine"));
}

TEST_CASE("tcp_direct: a late reply is never read by the next call, and a busy session times out"){
	const gfs::Bytes slow = gfs::test::text("slow");  // first, so it outlives b's handler
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve([&slow](const gfs::Credential &, gfs::FrameType, gfs::ByteView payload){
		if (std::ranges::equal(payload, slow)){
			std::this_thread::sleep_for(400ms);
		}
		return gfs::Result<gfs::Bytes>(gfs::Bytes(payload.begin(), payload.end()));
	});
	CHECK_FALSE(a->call(to(2, gfs::test::text("slow"), 100ms)).ok());
	const auto fast = a->call(to(2, gfs::test::text("fast")));
	REQUIRE(fast.ok());
	CHECK(fast.value() == gfs::test::text("fast"));

	// every session the caller may keep to the peer is busy: the next call waits for one
	std::vector<std::thread> holders;
	for (size_t i = 0; i < gfs::SESSIONS_PER_PEER; ++i){
		holders.emplace_back([&] { CHECK(a->call(to(2, gfs::test::text("slow"))).ok()); });
	}
	std::this_thread::sleep_for(100ms);
	const auto busy = a->call(to(2, gfs::test::text("fast"), 50ms));
	std::ranges::for_each(holders, [](std::thread &t) { t.join(); });
	REQUIRE_FALSE(busy.ok());
}

// a chained put, as an echo of `payload` after it went on to each peer it names, in turn
gfs::Handler forwarding(gfs::TcpDirect *&self){
	return [&self](const gfs::Credential &from, gfs::FrameType type, gfs::ByteView payload){
		std::this_thread::sleep_for(100ms);  // as if the unit were stored
		if (payload.empty()){
			return echo()(from, type, payload);
		}
		gfs::Call next = to(std::to_integer<uint8_t>(payload[0]), payload.subspan(1), 5s);
		next.type = gfs::FrameType::shard_put_chain;
		return self->call(next);
	};
}

TEST_CASE("tcp_direct: chained puts that cross each other on a ring of peers never wait on each other"){
	Loopback net;
	std::array<gfs::TcpDirect *, 3> self{};  // first, so it outlives the handlers
	std::array<std::unique_ptr<gfs::TcpDirect>, 3> ring;
	for (size_t i = 0; i < ring.size(); ++i){
		ring.at(i) = net.open(static_cast<uint8_t>(2 + i));
		self.at(i) = ring.at(i).get();
		ring.at(i)->serve(forwarding(self.at(i)));
	}
	std::vector<std::unique_ptr<gfs::TcpDirect>> writers;
	std::vector<std::thread> chains;
	std::atomic<int> stored{0};
	const auto start = std::chrono::steady_clock::now();
	// two chains start at each peer and go round: each holds a session the next one forwards on
	for (size_t i = 0; i < 2 * ring.size(); ++i){
		writers.push_back(net.open(static_cast<uint8_t>(10 + i)));
		chains.emplace_back([&, i, w = writers.back().get()]{
			const auto at = [](size_t n) { return static_cast<std::byte>(2 + n % 3); };
			const gfs::Bytes rest{at(i + 1U), at(i + 2U)};
			gfs::Call first = to(static_cast<uint8_t>(2 + i % 3), rest, 5s);
			first.type = gfs::FrameType::shard_put_chain;
			stored += w->call(first).ok() ? 1 : 0;
		});
	}
	std::ranges::for_each(chains, [](std::thread &t) { t.join(); });
	CHECK(stored == static_cast<int>(chains.size()));
	CHECK(std::chrono::steady_clock::now() - start < 2s);
}

TEST_CASE("tcp_direct: a busy peer gets another session, or, when it cannot, the busy one"){
	Loopback net;
	auto b = net.open(2);
	std::atomic<int> running{0};
	std::atomic<int> most{0};
	b->serve([&](const gfs::Credential &from, gfs::FrameType type, gfs::ByteView payload){
		const int now = ++running;
		int seen = most.load();
		while (now > seen && !most.compare_exchange_weak(seen, now)){
		}
		std::this_thread::sleep_for(200ms);
		--running;
		return echo()(from, type, payload);
	});
	uint16_t closed = 0;
	{
		const auto gone = net.open(7);
		closed = gone->port();
	}
	std::atomic<bool> moved{false};
	const uint16_t port = b->port();
	auto a = gfs::TcpDirect::open(Loopback::endpoint(1), [&](const gfs::PeerId &){
				 return std::vector{loopback(moved ? closed : port)};
			 }).value();
	// a peer that no new session reaches is still called on the session it has
	std::thread holder([&] { CHECK(a->call(to(2, gfs::test::text("held"), 5s)).ok()); });
	std::this_thread::sleep_for(50ms);
	moved = true;
	CHECK(a->call(to(2, gfs::test::text("after"), 5s)).ok());
	holder.join();
	moved = false;
	most = 0;
	std::vector<std::thread> callers;
	std::atomic<int> answered{0};
	for (size_t i = 0; i < gfs::SESSIONS_PER_PEER; ++i){
		callers.emplace_back([&]{
			const gfs::Bytes x = gfs::test::text("x");
			gfs::Call c = to(2, x, 5s);
			c.type = gfs::FrameType::shard_put_chain;  // run by each session's reader, not a dispatcher
			answered += a->call(c).ok() ? 1 : 0;
		});
	}
	std::ranges::for_each(callers, [](std::thread &t) { t.join(); });
	CHECK(answered == static_cast<int>(gfs::SESSIONS_PER_PEER));
	CHECK(most == static_cast<int>(gfs::SESSIONS_PER_PEER));
}

TEST_CASE("tcp_direct: with sessions_per_peer 1, calls to a busy peer take turns on one session"){
	Loopback net;
	auto b = net.open(2);
	std::atomic<int> running{0};
	std::atomic<int> most{0};
	b->serve([&](const gfs::Credential &from, gfs::FrameType type, gfs::ByteView payload){
		most = std::max(most.load(), ++running);
		std::this_thread::sleep_for(50ms);
		--running;
		return echo()(from, type, payload);
	});
	gfs::TcpEndpoint e = Loopback::endpoint(1);
	e.sessions_per_peer = 1;
	e.piece_threads = 1;
	auto a = net.open_with(1, std::move(e));
	// several records each, sealed and opened on one thread
	const gfs::Bytes big(3 * gfs::SESSION_RECORD_BYTES + 5, std::byte{7});
	std::vector<std::thread> callers;
	callers.reserve(3);
	std::atomic<int> answered{0};
	for (int i = 0; i < 3; ++i){
		callers.emplace_back([&]{
			gfs::Call c = to(2, big, 5s);
			c.type = gfs::FrameType::shard_put_chain;  // run by the session's reader
			const gfs::Result<gfs::Bytes> back = a->call(c);
			answered += back.ok() && back.value().size() == gfs::ID_SIZE + big.size() ? 1 : 0;
		});
	}
	std::ranges::for_each(callers, [](std::thread &t) { t.join(); });
	CHECK(answered == 3);
	CHECK(most == 1);
}

TEST_CASE("tcp_direct: a call that fails on every fresh session reports the last failure"){
	Loopback net;
	auto a = net.open(1);
	const Silent raw;
	net.book.learn(gfs::test::keys(2).public_key, loopback(raw.port));
	std::thread peer([&raw]{
		for (int i = 0; i < gfs::CALL_ATTEMPTS; ++i){
			const Socket fd = accept_raw(raw.sock);
			(void)raw_handshake(fd, gfs::test::keys(2), gfs::Side::responder);
			(void)raw_recv(fd);  // the request, never answered
			gfs::net::close(fd);
		}
	});
	const auto r = a->call(to(2, gfs::test::text("q")));
	peer.join();
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find(gfs::short_hex(gfs::test::keys(2).public_key)) != std::string::npos);
}

TEST_CASE("tcp_direct: calls from several sessions run on several dispatchers at once"){
	Loopback net;
	auto b = net.open(2);
	std::atomic<int> running{0};
	std::atomic<int> most{0};
	b->serve([&](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		const int now = ++running;
		int seen = most.load();
		while (now > seen && !most.compare_exchange_weak(seen, now)){
		}
		std::this_thread::sleep_for(500ms);
		--running;
		return gfs::Result<gfs::Bytes>(gfs::Bytes{});
	});
	std::vector<std::unique_ptr<gfs::TcpDirect>> callers;
	std::vector<std::thread> threads;
	for (size_t i = 0; i < gfs::DISPATCH_THREADS; ++i){
		callers.push_back(net.open(static_cast<uint8_t>(3 + i)));
		threads.emplace_back([c = callers.back().get()] { CHECK(c->call(to(2, {}, 5s)).ok()); });
	}
	for (std::thread &t : threads){
		t.join();
	}
	CHECK(most == static_cast<int>(gfs::DISPATCH_THREADS));
}

TEST_CASE("tcp_direct: a handler slower than RPC_TIMEOUT gets its caller an error, not a hang"){
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve([](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		std::this_thread::sleep_for(gfs::RPC_TIMEOUT + 300ms);
		return gfs::Result<gfs::Bytes>(gfs::Bytes{});
	});
	const auto timeout = std::chrono::duration_cast<std::chrono::milliseconds>(gfs::RPC_TIMEOUT + 2s);
	// callers from other sessions take the other dispatchers; the last queues behind them and gives
	// up first, so its job is never run
	std::vector<std::unique_ptr<gfs::TcpDirect>> others;
	std::vector<std::thread> queued;
	for (size_t i = 0; i < gfs::DISPATCH_THREADS; ++i){
		others.push_back(net.open(static_cast<uint8_t>(3 + i)));
		queued.emplace_back([&, c = others.back().get()]{
			std::this_thread::sleep_for(100ms);
			CHECK_FALSE(c->call(to(2, {}, timeout)).ok());
		});
	}
	const auto r = a->call(to(2, {}, timeout));
	for (std::thread &t : queued){
		t.join();
	}
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("did not answer in time") != std::string::npos);
}

TEST_CASE("tcp_direct: only admitted keys may call, after the handshake"){
	Loopback net;
	auto a = net.open(1);
	auto stranger = net.open(3);
	gfs::TcpEndpoint e = Loopback::endpoint(2);
	e.admit = [](const gfs::Credential &who){
		return who.subject == gfs::test::keys(1).public_key ? gfs::Result<void>{}
		                                                    : gfs::Result<void>(gfs::Error{"not a member"});
	};
	auto b = net.open_with(2, std::move(e));
	b->serve(echo());
	CHECK(a->call(to(2, gfs::test::text("hi"))).ok());
	// the stranger learns why; a first call larger than a handshake frame is not read, and only finds
	// the session closed
	const auto refused = stranger->call(to(2, gfs::test::text("hi"), 500ms));
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("refused: not a member") != std::string::npos);
	const auto large = stranger->call(to(2, gfs::test::pattern(2 * gfs::MAX_HANDSHAKE_FRAME_BYTES)));
	REQUIRE_FALSE(large.ok());
	CHECK(large.error().message.find("refused") == std::string::npos);
	CHECK(b->refused() >= 2);
}

TEST_CASE("tcp_direct: requests and answers stay within the endpoint's memory budget"){
	Loopback net;
	auto a = net.open(1);
	gfs::TcpEndpoint e = Loopback::endpoint(2);
	e.memory_bytes = gfs::MiB;
	auto b = net.open_with(2, std::move(e));
	b->serve([](const gfs::Credential &, gfs::FrameType, gfs::ByteView payload){
		return gfs::Result<gfs::Bytes>(payload.empty() ? gfs::test::pattern(600 * gfs::KiB)
		                                               : gfs::Bytes(payload.begin(), payload.end()));
	});
	CHECK(a->call(to(2, gfs::test::text("small"))).value() == gfs::test::text("small"));
	// 600 KiB held twice is over 1 MiB: the request is refused and its session closed
	const uint64_t before = b->refused();
	CHECK_FALSE(a->call(to(2, gfs::test::pattern(600 * gfs::KiB))).ok());
	CHECK(b->refused() > before);
	// a small request whose answer would not fit gets an error instead of the answer
	const auto big_answer = a->call(to(2, {}));
	REQUIRE_FALSE(big_answer.ok());
	CHECK(big_answer.error().message.find("no memory left") != std::string::npos);
	CHECK(a->call(to(2, gfs::test::text("again"))).ok());  // everything was released
}

namespace{

// whether `t` refuses something more than `before` within a second
bool refuses_more(const gfs::TcpDirect &t, uint64_t before){
	for (int i = 0; i < 100 && t.refused() <= before; ++i){
		std::this_thread::sleep_for(10ms);
	}
	return t.refused() > before;
}

}  // namespace

TEST_CASE("tcp_direct: a hello echoing the caller's nonce under another key is refused"){
	Loopback net;
	auto a = net.open(1);
	const Silent raw;
	net.book.learn(gfs::test::keys(2).public_key, loopback(raw.port));
	std::thread echoer([&raw]{
		const Socket fd = accept_raw(raw.sock);
		const auto mine = gfs::decode_hello(raw_recv(fd));
		gfs::Hello theirs = mine.ok() ? mine.value() : gfs::Hello{};
		theirs.key = gfs::test::keys(2).public_key;
		raw_send(fd, gfs::encode_hello(theirs));
		(void)raw_recv(fd);
		gfs::net::close(fd);
	});
	const auto r = a->call(to(2, {}, 500ms));
	echoer.join();
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("reflected") != std::string::npos);
}

TEST_CASE("tcp_direct: a peer leaving after its hello, an oversized or cut request, are handled"){
	Loopback net;
	auto a = net.open(1);
	a->serve(echo());
	{
		const Socket fd = connect_raw(a->port());
		raw_send(fd, gfs::encode_hello({.key = gfs::test::keys(9).public_key, .nonce = {}, .exchange = {}}));
		(void)raw_recv(fd);
		gfs::net::close(fd);  // before its auth
		CHECK(refuses_more(*a, 0));
	}
	{
		const Socket fd = connect_raw(a->port());
		(void)raw_handshake(fd, gfs::test::keys(9), gfs::Side::initiator);
		gfs::Bytes header;
		gfs::Writer(header).u32(static_cast<uint32_t>(gfs::MAX_FRAME_BYTES + 1));
		const uint64_t before = a->refused();
		(void)send_raw(fd, header);
		CHECK(refuses_more(*a, before));
		gfs::net::close(fd);
	}
	{
		const Socket fd = connect_raw(a->port());
		(void)raw_handshake(fd, gfs::test::keys(9), gfs::Side::initiator);
		gfs::Bytes partial;
		gfs::Writer w(partial);
		w.u32(100);
		w.fixed(gfs::Bytes(10));
		(void)send_raw(fd, partial);
		gfs::net::close(fd);  // 90 bytes short
	}
	// a call without a timeout of its own gets RPC_TIMEOUT, and the node still serves
	auto b = net.open(2);
	CHECK(b->call(to(1, gfs::test::text("fine"), 0ms)).ok());
}

TEST_CASE("tcp_direct: a node listens on IPv6 loopback where the host has it"){
	const gfs::StaticAddressBook book;
	gfs::TcpEndpoint e = Loopback::endpoint(1);
	e.host = "::1";
	auto t = gfs::TcpDirect::open(std::move(e), gfs::test::asking(book));
	if (!t.ok()){
		MESSAGE("no IPv6 loopback here: " << t.error().message);
		return;
	}
	CHECK(t.value()->port() != 0);
}

TEST_CASE("tcp_direct: a peer behind a relay is reached through it, end to end, then directly"){
	const gfs::StaticAddressBook relay_book;
	gfs::StaticAddressBook target_book;
	gfs::StaticAddressBook caller_book;
	gfs::TcpEndpoint r = Loopback::endpoint(2);
	r.relays = true;
	auto relay = gfs::TcpDirect::open(std::move(r), gfs::test::asking(relay_book)).value();
	const gfs::PeerId relay_id = gfs::test::keys(2).public_key;
	target_book.learn(relay_id, loopback(relay->port()));
	caller_book.learn(relay_id, loopback(relay->port()));
	gfs::TcpEndpoint t = Loopback::endpoint(3);
	t.relay_via = relay_id;
	auto target = gfs::TcpDirect::open(std::move(t), gfs::test::asking(target_book)).value();
	target->serve(echo());
	const auto via = [&](uint8_t n){
		caller_book.learn(
			gfs::test::keys(n).public_key,
			{.kind = gfs::PathKind::relayed, .host = "127.0.0.1", .port = relay->port(), .relay = relay_id});
	};
	via(3);
	via(9);
	// a standby in a peer's name that it did not sign is not parked: the relay closes it
	const Socket forged = connect_raw(relay->port());
	raw_send(forged, gfs::encode_relay({.op = gfs::RelayOp::standby,
	                                    .peer = gfs::test::keys(9).public_key,
	                                    .relay = relay_id,
	                                    .until_us = gfs::wall_us() + 1'000'000,
	                                    .signature = {}}));
	gfs::Bytes buffer(16);
	CHECK(recv_raw(forged, buffer) <= 0);
	gfs::net::close(forged);
	gfs::TcpEndpoint c = Loopback::endpoint(1);
	c.upgrade_every = 0ms;
	auto caller = gfs::TcpDirect::open(std::move(c), gfs::test::asking(caller_book)).value();
	gfs::Result<gfs::Bytes> relayed = gfs::Error{"not called"};
	for (int i = 0; i < 100 && !relayed.ok(); ++i){  // the target parks its standby first
		relayed = caller->call(to(3, gfs::test::text("via relay")));
		std::this_thread::sleep_for(relayed.ok() ? 0ms : 20ms);
	}
	REQUIRE(relayed.ok());
	const gfs::PeerId caller_id = gfs::test::keys(1).public_key;
	CHECK(std::memcmp(relayed.value().data(), caller_id.bytes.data(), gfs::ID_SIZE) == 0);
	// a peer with nothing parked at the relay is not reached through it
	CHECK(caller->call(to(9, {}, 500ms)).error().message.find("no session") != std::string::npos);
	// once a direct address is known, the next call moves to it, and the relay may go
	caller_book.learn(gfs::test::keys(3).public_key, loopback(target->port()));
	CHECK(caller->call(to(3, gfs::test::text("direct"))).ok());
	relay.reset();
	CHECK(caller->call(to(3, gfs::test::text("still direct"))).ok());
}

TEST_CASE("tcp_direct: a relay answering in its own name, or in the peer's, is refused"){
	const Silent raw;  // a relay, keys(2), that answers instead of splicing
	gfs::StaticAddressBook book;
	const gfs::PeerId relay_id = gfs::test::keys(2).public_key;
	book.learn(relay_id, loopback(raw.port));
	book.learn(gfs::test::keys(3).public_key,
	           {.kind = gfs::PathKind::relayed, .host = "127.0.0.1", .port = raw.port, .relay = relay_id});
	auto caller = gfs::TcpDirect::open(Loopback::endpoint(1), gfs::test::asking(book)).value();
	std::thread relay([&raw]{
		gfs::KeyPair claims = gfs::test::keys(2);
		for (int i = 0; i < 2; ++i){
			const Socket fd = accept_raw(raw.sock);
			(void)raw_recv(fd);  // the connect request
			raw_send(fd, {});    // as if a session of keys(3) were parked
			(void)raw_handshake(fd, claims, gfs::Side::responder);
			gfs::net::close(fd);
			claims.public_key = gfs::test::keys(3).public_key;  // then signed with its own key
		}
	});
	const auto own = caller->call(to(3, {}, 1000ms));
	const auto claimed = caller->call(to(3, {}, 1000ms));
	relay.join();
	REQUIRE_FALSE(own.ok());
	CHECK(own.error().message.find("answered instead") != std::string::npos);
	CHECK_FALSE(claimed.ok());
}

TEST_CASE("tcp_direct: a call in flight on a relayed session finishes as the next moves direct"){
	const gfs::StaticAddressBook relay_book;
	gfs::StaticAddressBook target_book;
	gfs::StaticAddressBook caller_book;
	gfs::TcpEndpoint r = Loopback::endpoint(2);
	r.relays = true;
	auto relay = gfs::TcpDirect::open(std::move(r), gfs::test::asking(relay_book)).value();
	const gfs::PeerId relay_id = gfs::test::keys(2).public_key;
	target_book.learn(relay_id, loopback(relay->port()));
	caller_book.learn(relay_id, loopback(relay->port()));
	gfs::TcpEndpoint t = Loopback::endpoint(3);
	t.relay_via = relay_id;
	auto target = gfs::TcpDirect::open(std::move(t), gfs::test::asking(target_book)).value();
	target->serve([](const gfs::Credential &from, gfs::FrameType type, gfs::ByteView payload){
		if (std::ranges::equal(payload, gfs::test::text("slow"))){
			std::this_thread::sleep_for(400ms);
		}
		return echo()(from, type, payload);
	});
	caller_book.learn(
		gfs::test::keys(3).public_key,
		{.kind = gfs::PathKind::relayed, .host = "127.0.0.1", .port = relay->port(), .relay = relay_id});
	gfs::TcpEndpoint c = Loopback::endpoint(1);
	c.upgrade_every = 0ms;
	auto caller = gfs::TcpDirect::open(std::move(c), gfs::test::asking(caller_book)).value();
	// before any session, a peer with a relayed path is routed through its relay
	CHECK(caller->relay_of(gfs::test::keys(3).public_key) == relay_id);
	CHECK_FALSE(caller->relay_of(relay_id).has_value());
	CHECK_FALSE(caller->relay_of(gfs::test::keys(9).public_key).has_value());
	gfs::Result<gfs::Bytes> first = gfs::Error{"not called"};
	for (int i = 0; i < 100 && !first.ok(); ++i){  // the target parks its standby first
		first = caller->call(to(3, gfs::test::text("via relay")));
		std::this_thread::sleep_for(first.ok() ? 0ms : 20ms);
	}
	REQUIRE(first.ok());
	// another caller keeps its relayed session until its upgrade is due
	auto patient = gfs::TcpDirect::open(Loopback::endpoint(4), gfs::test::asking(caller_book)).value();
	// the caller's session took the target's standby: this connect waits at the relay for the next
	// one the target parks, and does not fail for coming in between
	const gfs::Result<gfs::Bytes> relayed = patient->call(to(3, gfs::test::text("via relay")));
	REQUIRE(relayed.ok());
	CHECK(patient->call(to(3, gfs::test::text("same session"))).ok());
	// a slow call starts on the relayed session, and a direct path appears while it runs
	gfs::Result<gfs::Bytes> in_flight = gfs::Error{"not called"};
	std::thread slow([&] { in_flight = caller->call(to(3, gfs::test::text("slow"))); });
	std::this_thread::sleep_for(100ms);
	caller_book.learn(gfs::test::keys(3).public_key, loopback(target->port()));
	CHECK(patient->relay_of(gfs::test::keys(3).public_key) == relay_id);  // its session still is
	CHECK(caller->call(to(3, gfs::test::text("direct"))).ok());
	CHECK_FALSE(caller->relay_of(gfs::test::keys(3).public_key).has_value());
	slow.join();
	CHECK(in_flight.ok());
	relay.reset();
	CHECK(caller->call(to(3, gfs::test::text("still direct"))).ok());
}

TEST_CASE("tcp_direct: a relay parks at most MAX_STANDBY per peer, each signed and short-lived"){
	const gfs::StaticAddressBook book;
	gfs::TcpEndpoint r = Loopback::endpoint(2);
	r.relays = true;
	auto relay = gfs::TcpDirect::open(std::move(r), gfs::test::asking(book)).value();
	const gfs::KeyPair peer = gfs::test::keys(3);
	const auto standby = [&](uint64_t until_us, const gfs::PeerId &at){
		gfs::RelayRequest request{.op = gfs::RelayOp::standby,
		                          .peer = peer.public_key,
		                          .relay = at,
		                          .until_us = until_us,
		                          .signature = {}};
		request.signature = gfs::sign(peer, "guildfs standby", gfs::relay_message(request));
		const Socket fd = connect_raw(relay->port());
		raw_send(fd, gfs::encode_relay(request));
		return fd;
	};
	const auto closed = [](Socket fd){  // by the relay within two seconds, not timed out here
		gfs::Bytes buffer(1);
		return gfs::net::wait(fd, gfs::net::Ready::read, std::chrono::steady_clock::now() + 2s) &&
		       recv_raw(fd, buffer) == 0;
	};
	const gfs::PeerId relay_id = gfs::test::keys(2).public_key;
	// valid for longer than two refreshes, or naming another relay: closed
	const Socket greedy = standby(gfs::wall_us() + 3'600'000'000, relay_id);
	CHECK(closed(greedy));
	const Socket elsewhere = standby(gfs::wall_us() + 1'000'000, gfs::test::keys(4).public_key);
	CHECK(closed(elsewhere));
	const Socket expired = standby(gfs::wall_us() - 1, relay_id);
	CHECK(closed(expired));
	gfs::net::close(expired);
	// a third valid standby pushes out the first
	std::array<Socket, gfs::MAX_STANDBY + 1> parked{};
	for (Socket &fd : parked){
		fd = standby(gfs::wall_us() + 1'000'000, relay_id);
		std::this_thread::sleep_for(50ms);  // parked in order
	}
	CHECK(closed(parked[0]));
	CHECK_FALSE(closed(parked[2]));
	// a standby seen before, sent again, is closed: it would push the peer's own out
	const uint64_t once = gfs::wall_us() + 2'000'000;
	const Socket own = standby(once, relay_id);
	std::this_thread::sleep_for(50ms);
	const Socket replayed = standby(once, relay_id);
	CHECK(closed(replayed));
	CHECK_FALSE(closed(own));
	gfs::net::close(replayed);
	// a caller takes one of the two parked, the other stays for the next
	const Socket caller = connect_raw(relay->port());
	raw_send(caller, gfs::encode_relay({.op = gfs::RelayOp::connect,
	                                    .peer = peer.public_key,
	                                    .relay = relay_id,
	                                    .until_us = 0,
	                                    .signature = {}}));
	gfs::Bytes woken(sizeof(uint32_t));
	CHECK(recv_all_raw(caller, woken) == woken.size());
	gfs::net::close(caller);
	// the relay parks at most MAX_INBOUND_SESSIONS connections in all
	std::vector<Socket> crowd;
	const auto park_as = [&](const gfs::KeyPair &who){
		gfs::RelayRequest request{.op = gfs::RelayOp::standby,
		                          .peer = who.public_key,
		                          .relay = relay_id,
		                          .until_us = gfs::wall_us() + 1'000'000,
		                          .signature = {}};
		request.signature = gfs::sign(who, "guildfs standby", gfs::relay_message(request));
		const Socket fd = connect_raw(relay->port());
		raw_send(fd, gfs::encode_relay(request));
		return fd;
	};
	for (uint8_t n = 100; crowd.size() < gfs::MAX_INBOUND_SESSIONS; ++n){
		crowd.push_back(park_as(gfs::test::keys(n)));
		std::this_thread::sleep_for(5ms);  // parked before the next arrives
	}
	const Socket one_too_many = park_as(gfs::test::keys(99));
	CHECK(closed(one_too_many));
	gfs::net::close(one_too_many);
	std::ranges::for_each(crowd, gfs::net::close);
	for (const Socket fd : {greedy, elsewhere, parked[0], parked[1], parked[2], own}){
		gfs::net::close(fd);
	}
}

TEST_CASE("tcp_direct: a peer behind a relay stops waiting at its relay when it is closed"){
	gfs::StaticAddressBook book;
	gfs::TcpEndpoint r = Loopback::endpoint(2);
	r.relays = true;
	auto relay = gfs::TcpDirect::open(std::move(r), gfs::test::asking(book)).value();
	const gfs::PeerId relay_id = gfs::test::keys(2).public_key;
	book.learn(relay_id, loopback(relay->port()));
	gfs::TcpEndpoint t = Loopback::endpoint(3);
	t.relay_via = relay_id;
	auto target = gfs::TcpDirect::open(std::move(t), gfs::test::asking(book)).value();
	std::this_thread::sleep_for(200ms);  // its standby is parked
	// it ends the wait itself, with the relay still up: well before the standby's refresh
	const auto start = std::chrono::steady_clock::now();
	target.reset();
	const auto took = std::chrono::steady_clock::now() - start;
	CHECK(took < 2s);
}

TEST_CASE("tcp_direct: a direct path that answers first wins over a relay that does not"){
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve(echo());
	const Silent relay;  // a second path to b, through a relay that never answers
	const gfs::PeerId relay_id = gfs::test::keys(4).public_key;
	net.book.learn(relay_id, loopback(relay.port));
	net.book.learn(
		gfs::test::keys(2).public_key,
		{.kind = gfs::PathKind::relayed, .host = "127.0.0.1", .port = relay.port, .relay = relay_id});
	const auto start = std::chrono::steady_clock::now();
	CHECK(a->call(to(2, gfs::test::text("direct"), 1000ms)).ok());
	CHECK(std::chrono::steady_clock::now() - start < 500ms);
	CHECK_FALSE(a->relay_of(gfs::test::keys(2).public_key).has_value());
}

TEST_CASE("tcp_direct: a path whose handshake completes after the winner's is closed"){
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve(echo());
	const Silent late;  // a second address of keys(2), which answers only once the call is done
	net.book.learn(gfs::test::keys(2).public_key, loopback(late.port));
	std::atomic<bool> answered{false};
	int64_t after = -1;
	std::thread loser([&]{
		const Socket fd = accept_raw(late.sock);
		while (!answered){
			std::this_thread::sleep_for(5ms);
		}
		(void)raw_handshake(fd, gfs::test::keys(2), gfs::Side::responder);
		gfs::Bytes buffer(16);
		after = recv_raw(fd, buffer);
		gfs::net::close(fd);
	});
	const auto r = a->call(to(2, gfs::test::text("first"), 2000ms));
	answered = true;
	loser.join();
	REQUIRE(r.ok());
	CHECK(after == 0);  // the caller closed the session it no longer needs
	CHECK(a->call(to(2, gfs::test::text("again"))).ok());
}

TEST_CASE("tcp_direct: a relayed path wins when the direct ones are refused or silent"){
	const gfs::StaticAddressBook relay_book;
	gfs::StaticAddressBook target_book;
	Loopback net;
	gfs::TcpEndpoint r = Loopback::endpoint(2);
	r.relays = true;
	auto relay = gfs::TcpDirect::open(std::move(r), gfs::test::asking(relay_book)).value();
	const gfs::PeerId relay_id = gfs::test::keys(2).public_key;
	target_book.learn(relay_id, loopback(relay->port()));
	net.book.learn(relay_id, loopback(relay->port()));
	gfs::TcpEndpoint t = Loopback::endpoint(3);
	t.relay_via = relay_id;
	auto target = gfs::TcpDirect::open(std::move(t), gfs::test::asking(target_book)).value();
	target->serve(echo());
	uint16_t refused = 0;
	{
		auto gone = net.open(7);
		refused = gone->port();
	}
	const Silent silent;
	const gfs::PeerId target_id = gfs::test::keys(3).public_key;
	net.book.learn(target_id, loopback(refused));
	net.book.learn(target_id, loopback(silent.port));
	net.book.learn(
		target_id,
		{.kind = gfs::PathKind::relayed, .host = "127.0.0.1", .port = relay->port(), .relay = relay_id});
	auto caller = net.open(1);
	gfs::Result<gfs::Bytes> relayed = gfs::Error{"not called"};
	for (int i = 0; i < 20 && !relayed.ok(); ++i){  // the target parks its standby first
		relayed = caller->call(to(3, gfs::test::text("via relay"), 1000ms));
	}
	REQUIRE(relayed.ok());
	CHECK(caller->relay_of(target_id) == relay_id);
}

TEST_CASE("tcp_direct: a peer whose every path fails gets the last failure, within the timeout"){
	Loopback net;
	auto a = net.open(1);
	std::array<uint16_t, 2> closed{};
	for (size_t i = 0; i < closed.size(); ++i){
		auto gone = net.open(static_cast<uint8_t>(7 + i));
		closed.at(i) = gone->port();
	}
	net.book.learn(gfs::test::keys(9).public_key, loopback(closed[0]));
	net.book.learn(gfs::test::keys(9).public_key, loopback(closed[1]));
	// Windows reports a refused connect after about two seconds, Linux at once
	const auto refused = a->call(to(9, {}, 3000ms));
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("connect to 127.0.0.1:") != std::string::npos);
	const Silent one;
	const Silent two;
	net.book.learn(gfs::test::keys(10).public_key, loopback(one.port));
	net.book.learn(gfs::test::keys(10).public_key, loopback(two.port));
	const auto start = std::chrono::steady_clock::now();
	CHECK_FALSE(a->call(to(10, {}, 300ms)).ok());
	CHECK(std::chrono::steady_clock::now() - start < 2s);
}
