// the baseline, like OpenMP's schedule(static): call i goes to holder i modulo the holders, all at
// once, so the slowest holder sets the time; a call that failed is then tried on the other holders
// one by one
#pragma once

#include "fetch/api.hpp"

namespace gfs{

class StaticScheduler final : public IPieceScheduler{
public:
	[[nodiscard]] size_t run(const PieceCalls &calls) const override;
};

}  // namespace gfs
