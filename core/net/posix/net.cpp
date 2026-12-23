#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <string_view>
#include <system_error>

#include "net/api.hpp"

namespace gfs::net{

namespace{

using Clock = std::chrono::steady_clock;

int fd_of(Socket socket) { return static_cast<int>(socket.handle); }

std::string reason(int code) { return std::error_code(code, std::generic_category()).message(); }

// the step and errno's reason
Error os_error(std::string_view what) { return Error{std::string(what) + ": " + reason(errno)}; }

// polls until one of `fds` is ready or failed, or the deadline passes; poll reports a failed
// socket too, so the next send, receive or SO_ERROR names the actual error
int poll_until(std::span<pollfd> fds, Deadline deadline){
	int n = -1;
	while (n < 0){
		const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
		n = ::poll(fds.data(), fds.size(), static_cast<int>(std::clamp<int64_t>(left.count(), 0, INT_MAX)));
		n = n < 0 && errno != EINTR ? 0 : n;  // interrupted: poll again; failed: not ready
	}
	return n;
}

void configure(int fd){
	const int one = 1;
	// NOLINTBEGIN(*-vararg): fcntl() is variadic, POSIX has no other form
	::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK);
	::fcntl(fd, F_SETFD, FD_CLOEXEC);
	// NOLINTEND(*-vararg)
	::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	::setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
}

Result<addrinfo *> resolve(const std::string &host, uint16_t port, bool passive){
	addrinfo hints{};
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = passive ? AI_PASSIVE : 0;
	addrinfo *found = nullptr;
	const int rc = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &found);
	if (rc != 0){
		return Error{"cannot resolve " + host + ": " + ::gai_strerror(rc)};
	}
	return found;
}

// 0 once `fd` is connected, else the error that stopped it
int connect_one(int fd, const addrinfo &ai, Deadline deadline){
	if (::connect(fd, ai.ai_addr, ai.ai_addrlen) != 0 && errno != EINPROGRESS){
		return errno;
	}
	int error = 0;
	socklen_t length = sizeof(error);
	if (!wait(Socket{fd}, Ready::write, deadline)){
		return ETIMEDOUT;
	}
	::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length);
	return error;
}

// what a send or receive of `n` bytes did: a non-blocking call is never interrupted but may find
// nothing after a spurious wake-up (EAGAIN); nothing moved when bytes were asked is the stream's end
Result<size_t> moved(ssize_t n, std::string_view what){
	if (n > 0){
		return static_cast<size_t>(n);
	}
	if (n == 0){
		return Error{"the connection closed"};
	}
	return errno == EAGAIN ? Result<size_t>(size_t{0}) : Result<size_t>(os_error(what));
}

}  // namespace

Result<Socket> listen(const std::string &host, uint16_t port){
	const Result<addrinfo *> found = resolve(host, port, true);
	GFS_TRY(found);
	const addrinfo &ai = *found.value();
	const int fd = ::socket(ai.ai_family, ai.ai_socktype, ai.ai_protocol);
	const int one = 1;
	configure(fd);
	const bool ok = fd >= 0 && ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0 &&
	                ::bind(fd, ai.ai_addr, ai.ai_addrlen) == 0 && ::listen(fd, SOMAXCONN) == 0;
	const Error error = os_error("listen on " + host + ":" + std::to_string(port));
	::freeaddrinfo(found.value());
	if (!ok){
		::close(fd);
		return error;
	}
	return Socket{fd};
}

uint16_t local_port(Socket socket){
	sockaddr_storage address{};
	socklen_t length = sizeof(address);
	::getsockname(fd_of(socket), static_cast<sockaddr *>(static_cast<void *>(&address)), &length);
	const auto *v4 = static_cast<const sockaddr_in *>(static_cast<const void *>(&address));
	const auto *v6 = static_cast<const sockaddr_in6 *>(static_cast<const void *>(&address));
	return ntohs(address.ss_family == AF_INET6 ? v6->sin6_port : v4->sin_port);
}

Socket accept(Socket listener){
	const int fd = ::accept(fd_of(listener), nullptr, nullptr);
	if (fd >= 0){
		configure(fd);
	}
	return Socket{fd};
}

Result<Socket> connect(const std::string &host, uint16_t port, Deadline deadline){
	const Result<addrinfo *> found = resolve(host, port, false);
	GFS_TRY(found);
	int error = EADDRNOTAVAIL;
	for (const addrinfo *ai = found.value(); ai != nullptr; ai = ai->ai_next){
		const int fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		configure(fd);
		error = fd < 0 ? errno : connect_one(fd, *ai, deadline);
		if (error == 0){
			::freeaddrinfo(found.value());
			return Socket{fd};
		}
		::close(fd);
	}
	::freeaddrinfo(found.value());
	return Error{"connect to " + host + ":" + std::to_string(port) + ": " + reason(error)};
}

bool wait(Socket socket, Ready what, Deadline deadline){
	const auto events = static_cast<short>(what == Ready::read ? POLLIN : POLLOUT);
	std::array<pollfd, 1> fds{pollfd{.fd = fd_of(socket), .events = events, .revents = 0}};
	return poll_until(fds, deadline) > 0;
}

std::array<bool, 2> wait_read(std::array<Socket, 2> sockets, Deadline deadline){
	std::array<pollfd, 2> fds{pollfd{.fd = fd_of(sockets[0]), .events = POLLIN, .revents = 0},
	                          pollfd{.fd = fd_of(sockets[1]), .events = POLLIN, .revents = 0}};
	poll_until(fds, deadline);
	return {fds[0].revents != 0, fds[1].revents != 0};
}

Result<size_t> send(Socket socket, ByteView bytes){
	return moved(::send(fd_of(socket), bytes.data(), bytes.size(), MSG_NOSIGNAL), "send");
}

Result<size_t> receive(Socket socket, std::span<std::byte> out){
	return moved(::recv(fd_of(socket), out.data(), out.size(), 0), "receive");
}

void shutdown(Socket socket, Shutdown how){
	::shutdown(fd_of(socket), how == Shutdown::write ? SHUT_WR : SHUT_RDWR);
}

void close(Socket socket) { ::close(fd_of(socket)); }

}  // namespace gfs::net
