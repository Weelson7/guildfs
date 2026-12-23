#include "write/direct/direct.hpp"

namespace gfs{

size_t DirectWriter::send(const UnitWrite & /*write*/) const { return 0; }

}  // namespace gfs
