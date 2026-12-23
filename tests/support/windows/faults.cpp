#include "support/faults.hpp"

namespace gfs::test{

// no --wrap here: no system call can be made to fail, and the caller skips its check
bool fail_next(Syscall /*call*/, int /*error*/, int /*after*/) { return false; }

size_t take_unfired() { return 0; }

}  // namespace gfs::test
