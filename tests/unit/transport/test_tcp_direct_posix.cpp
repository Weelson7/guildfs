// TcpDirect cases that need Linux: system calls failing through tests/support/faults.hpp, and a
// listener whose small backlog is full, which Linux answers by dropping new connection attempts
#include <doctest/doctest.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <utility>
#include <vector>

#include "discovery/static_address_book/static_address_book.hpp"
#include "support/faults.hpp"
#include "support/fixtures.hpp"
#include "support/raw_socket.hpp"
#include "support/tcp_loopback.hpp"
#include "transport/tcp_direct/tcp_direct.hpp"

using namespace std::chrono_literals;
using gfs::test::echo;
using gfs::test::loopback;
using gfs::test::Loopback;
using gfs::test::Silent;
using gfs::test::to;

namespace{

// a socket listening on loopback with a backlog of `backlog`, and its port
std::pair<int, uint16_t> listen_with(int backlog){
	const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
	sockaddr_in a{};
	a.sin_family = AF_INET;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	socklen_t len = sizeof(a);
	REQUIRE(::bind(fd, static_cast<sockaddr *>(static_cast<void *>(&a)), len) == 0);
	REQUIRE(::listen(fd, backlog) == 0);
	::getsockname(fd, static_cast<sockaddr *>(static_cast<void *>(&a)), &len);
	return {fd, ntohs(a.sin_port)};
}

}  // namespace

TEST_CASE("tcp_direct: a connect that cannot complete in time is an error"){
	Loopback net;
	auto a = net.open(1);
	// a listener with a full backlog drops new connection attempts, which then time out
	const auto [full, port] = listen_with(4);
	std::vector<int> queued;
	for (int i = 0; i < 16; ++i){
		const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
		sockaddr_in addr{};
		addr.sin_family = AF_INET;
		addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		addr.sin_port = htons(port);
		const int started = ::connect(fd, static_cast<sockaddr *>(static_cast<void *>(&addr)), sizeof(addr));
		CHECK((started == 0 || errno == EINPROGRESS));
		queued.push_back(fd);
	}
	net.book.learn(gfs::test::keys(2).public_key, loopback(port));
	CHECK_FALSE(a->call(to(2, {}, 300ms)).ok());
	for (const int fd : queued){
		::close(fd);
	}
	::close(full);
}

TEST_CASE("tcp_direct: a socket call that fails is an error, and an interrupted one is retried"){
	using gfs::test::Syscall;
	const gfs::test::Faults faults;
	gfs::StaticAddressBook book;
	const auto cannot_open = [&book, &faults](Syscall call, int after = 0){
		faults.fail_next(call, EACCES, after);
		return !gfs::TcpDirect::open(Loopback::endpoint(1), gfs::test::asking(book)).ok();
	};
	CHECK(cannot_open(Syscall::socket));
	CHECK(cannot_open(Syscall::setsockopt, 2));  // SO_REUSEADDR, after the two every socket gets
	CHECK(cannot_open(Syscall::bind));
	CHECK(cannot_open(Syscall::listen));
	Loopback net;
	auto a = net.open(1);
	auto b = net.open(2);
	b->serve(echo());
	// no socket for a new session, or a connect refused at once
	faults.fail_next(Syscall::socket, EMFILE);
	CHECK_FALSE(a->call(to(2, gfs::test::text("x"))).ok());
	faults.fail_next(Syscall::connect, ECONNREFUSED);
	CHECK_FALSE(a->call(to(2, gfs::test::text("x"))).ok());
	REQUIRE(a->call(to(2, gfs::test::text("warm"))).ok());
	// on a session: an interrupted poll is repeated, a spurious wake-up finds nothing and waits again
	faults.fail_next(Syscall::poll, EINTR);
	CHECK(a->call(to(2, gfs::test::text("x"))).ok());
	faults.fail_next(Syscall::send, EAGAIN);
	CHECK(a->call(to(2, gfs::test::text("x"))).ok());
	faults.fail_next(Syscall::recv, EAGAIN);
	CHECK(a->call(to(2, gfs::test::text("x"))).ok());
	// a poll that fails counts as not ready: the session is given up, and a new one carries the call
	faults.fail_next(Syscall::poll, EBADF);
	CHECK(a->call(to(2, gfs::test::text("x"))).ok());
	// a relay request that cannot be sent
	const Silent relay;
	const gfs::PeerId relay_id = gfs::test::keys(4).public_key;
	net.book.learn(relay_id, loopback(relay.port));
	net.book.learn(
		gfs::test::keys(5).public_key,
		{.kind = gfs::PathKind::relayed, .host = "127.0.0.1", .port = relay.port, .relay = relay_id});
	faults.fail_next(Syscall::send, EPIPE);
	CHECK_FALSE(a->call(to(5, {}, 500ms)).ok());
}
