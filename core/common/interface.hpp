// Interface: base class of every api.hpp interface (Architecture §3)
// the composition root owns implementations through std::unique_ptr, never copied or moved, so
// the references it hands out stay valid for their whole lifetime
#pragma once

namespace gfs{

class Interface{
public:
	Interface() = default;
	Interface(const Interface &) = delete;
	Interface &operator=(const Interface &) = delete;
	virtual ~Interface() = default;
};

}  // namespace gfs
