#include "engine/api.hpp"

namespace gfs{

Services Algorithms::services(ITransport *transport, StorageClass storage_class, bool parallel) const{
	return Services{.chunker = chunker.get(),
	                .placement = placement.get(),
	                .router = router.get(),
	                .redundancy = scheme_for(specs.at(static_cast<size_t>(storage_class))),
	                .codec = codec.get(),
	                .cipher = cipher.get(),
	                .transport = transport,
	                .writer = writer.get(),
	                .fetch = fetch.get(),
	                .parallel = parallel,
	                .tuning = tuning};
}

// any replication count a manifest may carry reads back, whatever guild.toml says today
const IRedundancyScheme *Algorithms::scheme_for(const RedundancySpec &spec) const{
	if (spec.kind == RedundancyKind::erasure){
		const bool coded = spec.data_units >= 1 && spec.parity_units >= 1 &&
		                   spec.data_units + spec.parity_units <= MAX_ERASURE_UNITS;
		return coded ? erasure.at((spec.data_units - 1U) * MAX_ERASURE_UNITS + spec.parity_units - 1U).get()
		             : nullptr;
	}
	const bool known = spec.parity_units == 0 && spec.data_units >= 1 && spec.data_units <= MAX_REPLICAS;
	return known ? replication.at(spec.data_units - 1U).get() : nullptr;
}

RedundancyChoice Algorithms::choice() const{
	return {.spec_for = [this](StorageClass c) { return specs.at(static_cast<size_t>(c)); },
	        .scheme_for = [this](const RedundancySpec &spec) { return scheme_for(spec); }};
}

}  // namespace gfs
