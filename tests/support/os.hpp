// what the tests need from the OS beyond core/: one implementation per OS (support/posix/,
// support/windows/), chosen by the build like core's OS modules
#pragma once

#include <cstdint>
#include <filesystem>

namespace gfs::test{

// this process's id
[[nodiscard]] uint64_t process_id();

// whether no process has this id any more
[[nodiscard]] bool process_gone(uint64_t pid);

// whether a file's permission bits keep this process out: not for root, and Windows has none
[[nodiscard]] bool permission_bits_apply();

// whether only the file's owner may read or write it: no group or other permission bits, or on
// Windows an access list of its own, inheriting nothing, that allows the current user alone
[[nodiscard]] bool owner_only(const std::filesystem::path &path);

}  // namespace gfs::test
