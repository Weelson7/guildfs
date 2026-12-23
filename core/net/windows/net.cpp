#include <winsock2.h>
// after winsock2.h, whose types it uses
#include <ws2tcpip.h>

#include <algorithm>
#include <array>
#include <bit>
#include <climits>
#include <string_view>

#include "file/api.hpp"
#include "net/api.hpp"

namespace gfs::net{

namespace{

using Clock = std::chrono::steady_clock;

SOCKET sock_of(Socket socket) { return static_cast<SOCKET>(socket.handle); }

Socket socket_of(SOCKET sock) { return Socket{static_cast<intptr_t>(sock)}; }

// winsock's and getaddrinfo's codes are system error codes
std::string reason(int code) { return system_reason(static_cast<uint32_t>(code)); }

// the step and winsock's reason
Error os_error(std::string_view what){
	return Error{std::string(what) + ": " + reason(::WSAGetLastError())};
}

// Winsock must be started once per process before its first call, exit cleans it up
int start_winsock(){
	WSADATA data{};
	return ::WSAStartup(MAKEWORD(2, 2), &data);
}

// waits with WSAPoll, which reports a failed socket too, so the next send, receive or SO_ERROR
// names the actual error; Windows has no signals, so no call is interrupted
int poll_until(std::span<WSAPOLLFD> fds, Deadline deadline){
	const auto left = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
	const int n = ::WSAPoll(fds.data(), static_cast<ULONG>(fds.size()),
	                        static_cast<INT>(std::clamp<int64_t>(left.count(), 0, INT_MAX)));
	return std::max(n, 0);  // failed: not ready
}

int set_option(SOCKET sock, int level, int name, int value){
	return ::setsockopt(sock, level, name, static_cast<const char *>(static_cast<void *>(&value)),
	                    sizeof(value));
}

// `sock` made non-blocking, or closed and invalid if it cannot be: a blocking socket would ignore
// every deadline
SOCKET configure(SOCKET sock){
	u_long on = 1;
	if (sock == INVALID_SOCKET){
		return sock;  // its error stays the last one
	}
	if (::ioctlsocket(sock, static_cast<long>(FIONBIO), &on) != 0){
		::closesocket(sock);
		return INVALID_SOCKET;
	}
	set_option(sock, IPPROTO_TCP, TCP_NODELAY, 1);
	set_option(sock, SOL_SOCKET, SO_KEEPALIVE, 1);
	return sock;
}

// a socket that child processes do not inherit, as FD_CLOEXEC does on posix
SOCKET open_socket(const addrinfo &ai){
	return configure(::WSASocketW(ai.ai_family, ai.ai_socktype, ai.ai_protocol, nullptr, 0,
	                              WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT));
}

Result<addrinfo *> resolve(const std::string &host, uint16_t port, bool passive){
	static const int started = start_winsock();
	if (started != 0){
		return Error{"cannot start winsock: " + reason(started)};
	}
	addrinfo hints{};
	hints.ai_socktype = SOCK_STREAM;
	hints.ai_flags = passive ? AI_PASSIVE : 0;
	addrinfo *found = nullptr;
	const int rc = ::getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &found);
	return rc == 0 ? Result<addrinfo *>(found) : Error{"cannot resolve " + host + ": " + reason(rc)};
}

// 0 once `sock` is connected, else the error that stopped it; Windows also resends a refused SYN
// for about two seconds, so a refused connect fails then or at the deadline, Linux at once
int connect_one(SOCKET sock, const addrinfo &ai, Deadline deadline){
	if (::connect(sock, ai.ai_addr, static_cast<int>(ai.ai_addrlen)) != 0 &&
	    ::WSAGetLastError() != WSAEWOULDBLOCK){
		return ::WSAGetLastError();
	}
	int error = 0;
	int length = sizeof(error);
	if (!wait(socket_of(sock), Ready::write, deadline)){
		return WSAETIMEDOUT;
	}
	if (::getsockopt(sock, SOL_SOCKET, SO_ERROR, static_cast<char *>(static_cast<void *>(&error)), &length) !=
	    0){
		return ::WSAGetLastError();
	}
	return error;
}

// what a send or receive of `n` bytes did: WSAEWOULDBLOCK is a spurious wake-up with nothing to
// do yet, and nothing moved by a call that asked for bytes is the end of the stream
Result<size_t> moved(int n, std::string_view what){
	if (n > 0){
		return static_cast<size_t>(n);
	}
	if (n == 0){
		return Error{"the connection closed"};
	}
	return ::WSAGetLastError() == WSAEWOULDBLOCK ? Result<size_t>(size_t{0}) : Result<size_t>(os_error(what));
}

int chunk(size_t size) { return static_cast<int>(std::min<size_t>(size, INT_MAX)); }

// whether a receive would not block: data, the end of the stream, a failure, or a shutdown of
// this side, which WSAPoll never reports; a listening socket is not connected and says nothing
bool readable_now(SOCKET sock){
	char byte = 0;
	const int error = ::recv(sock, &byte, 1, MSG_PEEK) >= 0 ? 0 : ::WSAGetLastError();
	return error != WSAEWOULDBLOCK && error != WSAENOTCONN;
}

}  // namespace

Result<Socket> listen(const std::string &host, uint16_t port){
	const Result<addrinfo *> found = resolve(host, port, true);
	GFS_TRY(found);
	const addrinfo &ai = *found.value();
	const SOCKET sock = open_socket(ai);
	const bool ok = sock != INVALID_SOCKET && set_option(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, 1) == 0 &&
	                ::bind(sock, ai.ai_addr, static_cast<int>(ai.ai_addrlen)) == 0 &&
	                ::listen(sock, SOMAXCONN) == 0;
	const Error error = os_error("listen on " + host + ":" + std::to_string(port));
	::freeaddrinfo(found.value());
	if (!ok){
		::closesocket(sock);
		return error;
	}
	return socket_of(sock);
}

uint16_t local_port(Socket socket){
	sockaddr_storage address{};
	int length = sizeof(address);
	::getsockname(sock_of(socket), static_cast<sockaddr *>(static_cast<void *>(&address)), &length);
	const auto *v4 = static_cast<const sockaddr_in *>(static_cast<const void *>(&address));
	const auto *v6 = static_cast<const sockaddr_in6 *>(static_cast<const void *>(&address));
	return ntohs(address.ss_family == AF_INET6 ? v6->sin6_port : v4->sin_port);
}

Socket accept(Socket listener) { return socket_of(configure(::accept(sock_of(listener), nullptr, nullptr))); }

Result<Socket> connect(const std::string &host, uint16_t port, Deadline deadline){
	const Result<addrinfo *> found = resolve(host, port, false);
	GFS_TRY(found);
	int error = WSAEADDRNOTAVAIL;
	for (const addrinfo *ai = found.value(); ai != nullptr; ai = ai->ai_next){
		const SOCKET sock = open_socket(*ai);
		error = sock == INVALID_SOCKET ? ::WSAGetLastError() : connect_one(sock, *ai, deadline);
		if (error == 0){
			::freeaddrinfo(found.value());
			return socket_of(sock);
		}
		::closesocket(sock);
	}
	::freeaddrinfo(found.value());
	return Error{"connect to " + host + ":" + std::to_string(port) + ": " + reason(error)};
}

// a read wait peeks before and after WSAPoll, so a socket shut down here counts as failed, as
// poll reports it on Linux
bool wait(Socket socket, Ready what, Deadline deadline){
	const bool read = what == Ready::read;
	const auto events = static_cast<SHORT>(read ? POLLIN : POLLOUT);
	std::array<WSAPOLLFD, 1> fds{WSAPOLLFD{.fd = sock_of(socket), .events = events, .revents = 0}};
	return (read && readable_now(sock_of(socket))) || poll_until(fds, deadline) > 0 ||
	       (read && readable_now(sock_of(socket)));
}

std::array<bool, 2> wait_read(std::array<Socket, 2> sockets, Deadline deadline){
	std::array<WSAPOLLFD, 2> fds{WSAPOLLFD{.fd = sock_of(sockets[0]), .events = POLLIN, .revents = 0},
	                             WSAPOLLFD{.fd = sock_of(sockets[1]), .events = POLLIN, .revents = 0}};
	poll_until(fds, deadline);
	return {fds[0].revents != 0, fds[1].revents != 0};
}

Result<size_t> send(Socket socket, ByteView bytes){
	const auto *data = static_cast<const char *>(static_cast<const void *>(bytes.data()));
	return moved(::send(sock_of(socket), data, chunk(bytes.size()), 0), "send");
}

Result<size_t> receive(Socket socket, std::span<std::byte> out){
	auto *data = static_cast<char *>(static_cast<void *>(out.data()));
	return moved(::recv(sock_of(socket), data, chunk(out.size()), 0), "receive");
}

// Winsock does not wake a thread in WSAPoll on a socket shut down both ways, as Linux does, so
// cancelling the socket's pending I/O ends that wait
void shutdown(Socket socket, Shutdown how){
	::shutdown(sock_of(socket), how == Shutdown::write ? SD_SEND : SD_BOTH);
	if (how == Shutdown::both){
		::CancelIoEx(std::bit_cast<HANDLE>(sock_of(socket)), nullptr);
	}
}

void close(Socket socket) { ::closesocket(sock_of(socket)); }

}  // namespace gfs::net
