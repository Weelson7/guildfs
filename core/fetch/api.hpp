// IPieceScheduler decides which holder serves which call of a read (Architecture §10.1); a call is
// PIECES_PER_CALL pieces, the holders come best first, and `width` calls may run at once.
// Every implementation makes every call until some holder serves it, and answers how many calls,
// from the first, were served. The reading thread owns it; `fetch` may run on several threads.
#pragma once

#include <cstddef>
#include <functional>
#include <span>

#include "common/interface.hpp"
#include "common/types.hpp"

namespace gfs{

struct PieceCalls{
	size_t calls = 0;
	size_t width = 1;
	std::span<const PeerId> holders;
	// makes call `i` to `holder`: whether its pieces came back whole and matching their hashes
	std::function<bool(size_t i, const PeerId &holder)> fetch;
};

class IPieceScheduler : public Interface{
public:
	[[nodiscard]] virtual size_t run(const PieceCalls &calls) const = 0;
};

}  // namespace gfs
