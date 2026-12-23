// the file layer's own calls, which repair, purge and snapshots share; stateless
#pragma once

#include <map>
#include <set>
#include <string>

#include "engine/standard/segment_io.hpp"

namespace gfs{

// when a tombstone of `layer` stops being restorable, in microseconds since the Unix epoch
[[nodiscard]] uint64_t retention_end_us(const FileServices &s, LayerId layer, const Manifest &tombstone);
// when version `m` counts from: its timestamp, or a Critical deletion's last approval that counts
[[nodiscard]] uint64_t written_us(const FileServices &services, LayerId layer, const Manifest &m);
// the services that read the segments of `m`: its redundancy scheme and codec
[[nodiscard]] Result<Services> services_of(const FileServices &services, const Manifest &m);
// whether a holder counts for a unit: one a manifest names, or one announced since
using LiveHolder = std::function<bool(const UnitRef &ref, const PeerId &holder, bool announced)>;
// `record` with each holder `live` refuses replaced by an announced holder of its unit that `live`
// takes, where there is one (a repair's new holder, §13.5, or a cached copy, §11.4); it reads one
// provider record per unit whose holder is refused
[[nodiscard]] Result<SegmentRecord> placed(const FileServices &services, LayerId layer, SegmentRecord record,
                                           const LiveHolder &live);
[[nodiscard]] Result<Manifest> placed(const FileServices &services, Manifest m, const LiveHolder &live);
// announces `peer` as a holder of `ref` beyond its manifests, in `holder/<layer>/<unit id>`: a
// sibling of its own, so announcements made at once never replace each other, and once per peer
[[nodiscard]] Result<void> announce_holder(const FileServices &s, const UnitRef &ref, const PeerId &peer);
// signs `next` as the version after `base` and makes it current, if `base` still is
[[nodiscard]] Result<Manifest> commit_successor(const FileServices &services, LayerId layer,
                                                const Manifest &base, Manifest next);
// every version some snapshot of `layer` names, by path; an error unless every snapshot was read
// from a quorum, and a record that does not decode names nothing
[[nodiscard]] Result<std::map<std::string, std::set<uint64_t>, std::less<>>> snapshot_versions(
	const FileServices &services, LayerId layer);

}  // namespace gfs
