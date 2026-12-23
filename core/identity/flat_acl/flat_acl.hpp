// FlatAcl: a static table of (subject, layer, capability bits), test baseline only: it trusts the
// credential's subject as given and ignores its proof (Architecture §3)
#pragma once

#include <cstdint>
#include <vector>

#include "identity/api.hpp"

namespace gfs{

struct AclEntry{
	PeerId subject;
	LayerId layer;
	uint16_t capabilities = 0;
};

class FlatAcl final : public IIdentityBackend{
public:
	explicit FlatAcl(std::vector<AclEntry> entries);

	[[nodiscard]] Result<void> authorize(const Credential &who, LayerId layer,
	                                     Capability capability) const override;
	// the table has no time: the same answer as authorize
	[[nodiscard]] Result<void> authorize_at(const Credential &who, LayerId layer, Capability capability,
	                                        uint64_t at_us) const override;

private:
	std::vector<AclEntry> entries_;
};

}  // namespace gfs
