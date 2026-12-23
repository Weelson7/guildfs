// system calls that fail on demand, for the error paths no working system takes
// on Linux gfs_tests links with `--wrap` on these calls (tests/CMakeLists.txt), so every call of
// core/file/posix and core/net/posix goes through tests/support/posix/faults.cpp
// a fault is per thread: it hits the caller's own call, not those of the peers a test runs
// Windows has no such linker option, there fail_next does nothing and says so
#pragma once

#include <doctest/doctest.h>

#include <cstddef>
#include <cstdint>
#include <source_location>

namespace gfs::test{

enum class Syscall : uint8_t{
	poll,
	send,
	recv,
	connect,
	socket,
	setsockopt,
	bind,
	listen,
	fsync,
	fstat,
	write
};

// after `after` more calls of `call` on this thread succeed, the next one fails with `error`;
// false where this build cannot make a call fail
bool fail_next(Syscall call, int error, int after = 0);

// for the wrappers: whether this call of `call` fails now, errno is set if so
[[nodiscard]] bool failing_call(Syscall call);

// how many faults armed on this thread have not fired yet, and disarms them
[[nodiscard]] size_t take_unfired();

// the faults one test arms: each must fire before the next is armed and before the scope ends,
// or the test fails, so a fault that missed its call (another thread, or none) cannot fire later
class Faults{
public:
	Faults() = default;
	Faults(const Faults &) = delete;
	Faults(Faults &&) = delete;
	Faults &operator=(const Faults &) = delete;
	Faults &operator=(Faults &&) = delete;
	~Faults() { settled(); }

	bool fail_next(Syscall call, int error, int after = 0,
	               std::source_location at = std::source_location::current()) const{
		settled();
		armed_at_ = at.line();
		return test::fail_next(call, error, after);
	}

private:
	mutable uint32_t armed_at_ = 0;

	void settled() const{
		CHECK_MESSAGE(take_unfired() == 0, "the fault armed at line " << armed_at_ << " never fired");
	}
};

}  // namespace gfs::test
