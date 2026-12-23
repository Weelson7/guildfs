// death tests: a failing assertion must abort and say where and why (Instructions §5)
// the failing code runs in a forked child, the parent checks how it died and what it printed
#include <doctest/doctest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <csignal>
#include <functional>
#include <string>

#include "common/assert.hpp"
#include "common/result.hpp"

namespace{

struct Death{
	int signal = 0;
	std::string stderr_text;
};

Death run_in_child(const std::function<void()> &body){
	std::array<int, 2> fds{};
	REQUIRE(pipe(fds.data()) == 0);
	const pid_t child = fork();
	REQUIRE(child >= 0);
	if (child == 0){
		// doctest's own SIGABRT handler would run in the child, die as production code does
		(void)std::signal(SIGABRT, SIG_DFL);
		dup2(fds[1], STDERR_FILENO);
		close(fds[0]);
		body();
		_exit(0);
	}
	close(fds[1]);
	Death death;
	std::array<char, 256> buf{};
	ssize_t n = 0;
	while ((n = read(fds[0], buf.data(), buf.size())) > 0){
		death.stderr_text.append(buf.data(), static_cast<size_t>(n));
	}
	close(fds[0]);
	int status = 0;
	REQUIRE(waitpid(child, &status, 0) == child);
	death.signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
	return death;
}

}  // namespace

TEST_CASE("a failed GFS_ASSERT aborts, naming the file, the condition and the message"){
	const Death death = run_in_child([] { GFS_ASSERT(1 + 1 == 3, "arithmetic broke"); });
	CHECK(death.signal == SIGABRT);
	CHECK(death.stderr_text.find("test_assert_posix.cpp") != std::string::npos);
	CHECK(death.stderr_text.find("1 + 1 == 3") != std::string::npos);
	CHECK(death.stderr_text.find("arithmetic broke") != std::string::npos);
}

TEST_CASE("a passing GFS_ASSERT does nothing"){
	const Death death = run_in_child([] { GFS_ASSERT(1 + 1 == 2, "unreachable"); });
	CHECK(death.signal == 0);
	CHECK(death.stderr_text.empty());
}

TEST_CASE("reading the absent side of a Result aborts"){
	const Death value = run_in_child([]{
		const gfs::Result<int> failed = gfs::Error{"no value"};
		(void)failed.value();
	});
	CHECK(value.signal == SIGABRT);
	CHECK(value.stderr_text.find("value() of a failed Result") != std::string::npos);
	const Death error = run_in_child([]{
		const gfs::Result<void> fine;
		(void)fine.error();
	});
	CHECK(error.signal == SIGABRT);
	CHECK(error.stderr_text.find("error() of a successful Result") != std::string::npos);
}
