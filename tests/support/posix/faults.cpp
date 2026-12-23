#include "support/faults.hpp"

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstddef>

namespace gfs::test{

namespace{

struct Fault{
	int error = 0;  // 0: none set
	int after = 0;
};

constexpr size_t SYSCALLS = static_cast<size_t>(Syscall::write) + 1;
thread_local std::array<Fault, SYSCALLS> faults{};

}  // namespace

// whether this call of `call` is the one to fail, errno is set if so
bool failing_call(Syscall call){
	Fault &f = faults.at(static_cast<size_t>(call));
	if (f.error == 0 || f.after-- > 0){
		return false;
	}
	errno = f.error;
	f.error = 0;
	return true;
}

bool fail_next(Syscall call, int error, int after){
	faults.at(static_cast<size_t>(call)) = Fault{.error = error, .after = after};
	return true;
}

size_t take_unfired(){
	size_t left = 0;
	for (Fault &f : faults){
		left += f.error != 0 ? 1 : 0;
		f = Fault{};
	}
	return left;
}

}  // namespace gfs::test

// NOLINTBEGIN(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp,
// readability-identifier-naming)
using gfs::test::failing_call;

extern "C"{

int __real_poll(pollfd *fds, nfds_t count, int timeout);
int __wrap_poll(pollfd *fds, nfds_t count, int timeout){
	return failing_call(gfs::test::Syscall::poll) ? -1 : __real_poll(fds, count, timeout);
}

int __real___poll_chk(pollfd *fds, nfds_t count, int timeout, size_t size);
int __wrap___poll_chk(pollfd *fds, nfds_t count, int timeout, size_t size){
	return failing_call(gfs::test::Syscall::poll) ? -1 : __real___poll_chk(fds, count, timeout, size);
}

ssize_t __real_send(int fd, const void *bytes, size_t size, int flags);
ssize_t __wrap_send(int fd, const void *bytes, size_t size, int flags){
	return failing_call(gfs::test::Syscall::send) ? -1 : __real_send(fd, bytes, size, flags);
}

ssize_t __real_recv(int fd, void *bytes, size_t size, int flags);
ssize_t __wrap_recv(int fd, void *bytes, size_t size, int flags){
	return failing_call(gfs::test::Syscall::recv) ? -1 : __real_recv(fd, bytes, size, flags);
}

int __real_connect(int fd, const sockaddr *address, socklen_t size);
int __wrap_connect(int fd, const sockaddr *address, socklen_t size){
	return failing_call(gfs::test::Syscall::connect) ? -1 : __real_connect(fd, address, size);
}

int __real_socket(int domain, int type, int protocol);
int __wrap_socket(int domain, int type, int protocol){
	return failing_call(gfs::test::Syscall::socket) ? -1 : __real_socket(domain, type, protocol);
}

int __real_setsockopt(int fd, int level, int name, const void *value, socklen_t size);
int __wrap_setsockopt(int fd, int level, int name, const void *value, socklen_t size){
	return failing_call(gfs::test::Syscall::setsockopt) ? -1
	                                                    : __real_setsockopt(fd, level, name, value, size);
}

int __real_bind(int fd, const sockaddr *address, socklen_t size);
int __wrap_bind(int fd, const sockaddr *address, socklen_t size){
	return failing_call(gfs::test::Syscall::bind) ? -1 : __real_bind(fd, address, size);
}

int __real_listen(int fd, int backlog);
int __wrap_listen(int fd, int backlog){
	return failing_call(gfs::test::Syscall::listen) ? -1 : __real_listen(fd, backlog);
}

int __real_fsync(int fd);
int __wrap_fsync(int fd) { return failing_call(gfs::test::Syscall::fsync) ? -1 : __real_fsync(fd); }

int __real_fstat(int fd, struct stat *info);
int __wrap_fstat(int fd, struct stat *info){
	return failing_call(gfs::test::Syscall::fstat) ? -1 : __real_fstat(fd, info);
}

ssize_t __real_write(int fd, const void *bytes, size_t size);
ssize_t __wrap_write(int fd, const void *bytes, size_t size){
	return failing_call(gfs::test::Syscall::write) ? -1 : __real_write(fd, bytes, size);
}

}  // extern "C"
// NOLINTEND(bugprone-reserved-identifier, cert-dcl37-c, cert-dcl51-cpp,
// readability-identifier-naming)
