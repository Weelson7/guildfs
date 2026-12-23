// GFS_ASSERT: checks internal invariants only, never untrusted input
// enabled in every build type, on failure prints file, line and message, then aborts
#pragma once

#include <cstdint>

namespace gfs{

[[noreturn]] void assert_fail(const char *expr, const char *msg, const char *file, uint32_t line);

}  // namespace gfs

// a macro, to capture the condition text and the call site
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage)
#define GFS_ASSERT(cond, msg) \
	((cond) ? static_cast<void>(0) : ::gfs::assert_fail(#cond, (msg), __FILE__, __LINE__))
