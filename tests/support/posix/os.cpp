#include "support/os.hpp"

#include <unistd.h>

#include <cerrno>
#include <csignal>

namespace gfs::test{

uint64_t process_id() { return static_cast<uint64_t>(::getpid()); }

bool process_gone(uint64_t pid) { return ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH; }

bool permission_bits_apply() { return ::geteuid() != 0; }

bool owner_only(const std::filesystem::path &path){
	const auto others = std::filesystem::perms::group_all | std::filesystem::perms::others_all;
	return (std::filesystem::status(path).permissions() & others) == std::filesystem::perms::none;
}

}  // namespace gfs::test
