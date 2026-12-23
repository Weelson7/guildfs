#include "common/assert.hpp"

#include <cstdio>
#include <cstdlib>

namespace gfs{

void assert_fail(const char *expr, const char *msg, const char *file, uint32_t line){
	// one call, so concurrent failures do not interleave within a line
	// NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
	(void)std::fprintf(stderr, "%s:%u: assertion `%s` failed: %s\n", file, static_cast<unsigned>(line), expr,
	                   msg);
	std::abort();
}

}  // namespace gfs
