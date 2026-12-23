// a peer's repair and purge in one struct, as the engine's tests drive them: the file layer, the
// liveness view and the repair module a peer hands over (engine/api.hpp's repair_inputs), with
// this peer, its policy and clock beside them
#pragma once

#include <functional>

#include "engine/api.hpp"

namespace gfs::test{

// NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
struct RepairServices{
	const FileServices *files = nullptr;  // files->author signs repaired versions
	const ILiveness *liveness = nullptr;  // whom this peer suspects, and since when
	IRepair *repair = nullptr;            // the pass and the purge, with the scan that orders them
	PeerId self;
	MonoClock clock;
	RepairPolicy policy;
	std::function<bool()> stopped = [] { return false; };
	IControlPlaneBackend *seen = nullptr;  // where purge notes when it first saw each version
	std::function<bool(const UnitRef &)> damaged = [](const UnitRef &) { return false; };
};
// NOLINTEND(readability-redundant-member-init)

inline RepairInputs inputs_of(const RepairServices &s){
	RepairInputs in = repair_inputs(*s.files, s.seen, s.self);
	in.policy = s.policy;
	in.clock = s.clock;
	in.stopped = s.stopped;
	in.suspected_since = [liveness = s.liveness](const PeerId &p) { return liveness->suspected_since(p); };
	in.damaged = s.damaged;
	return in;
}

inline Result<RepairReport> repair_layer(const RepairServices &s, const Topology &keepers, LayerId layer){
	return s.repair->repair(inputs_of(s), keepers, layer);
}

// the purge sweeps every peer of `keepers`
inline Result<RepairReport> purge_layer(const RepairServices &s, const Topology &keepers, LayerId layer){
	RepairInputs in = inputs_of(s);
	in.holders = [&keepers] { return keepers; };
	return s.repair->purge(in, keepers, layer);
}

}  // namespace gfs::test
