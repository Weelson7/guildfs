#include "identity/flat_acl/flat_acl.hpp"

#include <string>
#include <utility>

namespace gfs{

FlatAcl::FlatAcl(std::vector<AclEntry> entries) : entries_(std::move(entries)) {}

Result<void> FlatAcl::authorize(const Credential &who, LayerId layer, Capability capability) const{
	const auto bit = static_cast<uint16_t>(capability);
	for (const AclEntry &entry : entries_){
		if (entry.subject == who.subject && entry.layer == layer && (entry.capabilities & bit) != 0){
			return {};
		}
	}
	return Error{"flat_acl: peer " + short_hex(who.subject) + " lacks capability bit " + std::to_string(bit) +
	             " in layer " + std::to_string(layer.value)};
}

Result<void> FlatAcl::authorize_at(const Credential &who, LayerId layer, Capability capability,
                                   uint64_t /*at_us*/) const{
	return authorize(who, layer, capability);
}

}  // namespace gfs
