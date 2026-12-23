// TCP stream sockets, the part of the network each OS does its own way (Architecture §12.2)
// an OS module: one implementation per OS (posix/, windows/), chosen by the build
// every socket is non-blocking with TCP_NODELAY and keep-alives: send and receive move what they can
// at once, wait() blocks until more could move or a deadline; errors carry the system's reason
#pragma once

#include <array>
#include <chrono>
#include <compare>
#include <cstdint>
#include <span>
#include <string>

#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs::net{

using Deadline = std::chrono::steady_clock::time_point;

// a socket as the OS names it (a descriptor, a SOCKET): a plain value, closed by close()
struct Socket{
	intptr_t handle = -1;  // -1 is no socket

	[[nodiscard]] bool valid() const { return handle != -1; }
	auto operator<=>(const Socket &) const = default;
};

enum class Ready : uint8_t { read, write };
enum class Shutdown : uint8_t { write, both };

// opens a listening socket on host:port, 0 lets the system pick the port
[[nodiscard]] Result<Socket> listen(const std::string &host, uint16_t port);

// the port a socket is bound to
[[nodiscard]] uint16_t local_port(Socket socket);

// the next connection waiting on a listening socket, or an invalid socket if none could be taken
[[nodiscard]] Socket accept(Socket listener);

// a socket connected to host:port, trying every address the host resolves to before `deadline`
[[nodiscard]] Result<Socket> connect(const std::string &host, uint16_t port, Deadline deadline);

// waits until the socket is ready for `what` or has failed; false once the deadline passes first
[[nodiscard]] bool wait(Socket socket, Ready what, Deadline deadline);

// waits until either socket can be read or has failed, or the deadline passes, and says which
[[nodiscard]] std::array<bool, 2> wait_read(std::array<Socket, 2> sockets, Deadline deadline);

// bytes sent at once, 0 when the socket takes none right now
[[nodiscard]] Result<size_t> send(Socket socket, ByteView bytes);

// bytes received at once, 0 when none have arrived yet; the end of the stream is an error
[[nodiscard]] Result<size_t> receive(Socket socket, std::span<std::byte> out);

// stops sending, or both ways, so a peer or a thread waiting on the socket sees the end
void shutdown(Socket socket, Shutdown how);

// frees the socket; its handle may then name a new one
void close(Socket socket);

}  // namespace gfs::net
