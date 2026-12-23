// what a peer's repair and purge (repair/api.hpp) are handed: its file layer and transport, as the
// functions of RepairInputs
#include <algorithm>

#include "engine/standard/versions.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

// when this peer first saw what `key` names, by its clock `now`, noted in `seen` the first time;
// an error when the note could not be kept, as what that replaced would then never be freed
Result<uint64_t> first_seen_us(IControlPlaneBackend &seen, const Bytes &key, uint64_t now){
	const Result<Versioned> kept = seen.get(key);
	if (kept.ok() && kept.value().siblings.size() == 1){
		Reader r(kept.value().siblings[0]);
		const uint64_t at = r.u64();
		if (r.at_end()){
			return std::min(at, now);
		}
	}
	Bytes stamp;
	Writer(stamp).u64(now);
	GFS_TRY(seen.put(key, stamp, kept.ok() ? kept.value().context : Bytes{}));
	return now;
}

// how the segments of `m` are audited and written again, with its redundancy scheme and codec;
// `self` reads its own replica of a segment it rewrites
Result<SegmentWork> segment_work(const FileServices &files, LayerId layer, const Manifest &m,
                                 const PeerId &self){
	const Result<Services> io = services_of(files, m);
	GFS_TRY(io);
	return SegmentWork{
		.required = io.value().redundancy->required_units(),
		.prove = [io = io.value()](const UnitRef &ref, const PeerId &holder,
	                               uint32_t piece) { return audit_unit(io, ref, holder, piece); },
		.rewrite =
			[io = io.value(), layer, c = m.storage_class, self](const SegmentRecord &old,
	                                                            const Topology &targets, const Held &held){
				return repair_segment(
					io, targets,
					{.layer = layer, .storage_class = c, .record = &old, .held = held, .reader = self});
			}};
}

}  // namespace

RepairInputs repair_inputs(const FileServices &files, IControlPlaneBackend *seen, const PeerId &self){
	RepairInputs in{.self = self, .policy = {}, .clock = {}, .wall = files.clock};
	in.call = [&files](const Call &c) { return files.io.transport->call(c); };
	in.list = [&files](LayerId layer) { return list_files(files, layer, ""); };
	in.segments = [&files, self](LayerId layer, const Manifest &m){
		return segment_work(files, layer, m, self);
	};
	// an announced holder counts once it proves it holds the unit: an announcement is any member's word
	in.placed = [&files](const Manifest &m, const std::function<bool(const PeerId &)> &suspected){
		const Result<Services> io = services_of(files, m);
		return io.ok() ? placed(files, m,
		                        [&](const UnitRef &ref, const PeerId &p, bool announced){
									return !suspected(p) && (!announced || holds_unit(io.value(), ref, p));
								})
		               : Result<Manifest>(io.error());
	};
	in.announce = [&files](const UnitRef &ref, const PeerId &peer){
		return announce_holder(files, ref, peer);
	};
	in.written_us = [&files](LayerId layer, const Manifest &m) { return written_us(files, layer, m); };
	in.whole_history = [&files](LayerId layer, const Manifest &m){
		return file_history(files, layer, m.path, true);
	};
	in.snapshotted = [&files](LayerId layer) { return snapshot_versions(files, layer); };
	if (seen != nullptr){
		in.first_seen_us = [seen, &files](const Bytes &key){
			return first_seen_us(*seen, key, files.clock());
		};
	}
	return in;
}

Topology without_dead(const ILiveness &liveness, Topology layout){
	std::ranges::for_each(layout.peers,
	                      [&](PeerDescriptor &p) { p.alive = p.alive && !liveness.dead(p.id); });
	return layout;
}

}  // namespace gfs
