// IRepairScan decides which files a repair pass visits and in what order; IRepair runs the pass, its
// audits and the purge of the units no kept version names (Architecture §13.5). The engine hands them its
// file layer, liveness view and transport as the functions of RepairInputs. Every scan answers indices of the
// files it is given, the first one first. The maintenance thread owns both; a scan may remember past passes.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/call.hpp"
#include "common/clock.hpp"
#include "common/config.hpp"
#include "common/interface.hpp"
#include "common/result.hpp"
#include "common/types.hpp"
#include "manifest/manifest.hpp"

namespace gfs{

// NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them

using SteadyTime = std::chrono::steady_clock::time_point;
// since when a holder to replace at once is suspected, whatever its class's delay and however
// short this machine has been up: a revoked one
inline constexpr SteadyTime OVERDUE = SteadyTime::min();

struct ScanFile{
	StorageClass storage_class = StorageClass::swarm;
	size_t margin = 0;        // the fewest holders of any of its segments that this peer does not suspect
	std::string_view path{};  // which file, within the layer a pass is over
	std::optional<SteadyTime> due{};  // when its first suspected holder's delay falls due, if any
	uint64_t version = 0;             // which version of it the listing read
	bool audit = false;               // looked at for an audit alone: every segment is audited
};

// the guild's repair rules (Architecture §13.5): a segment's primary replaces a holder suspected past
// its class's delay, or any suspected one once the live holders are down to what a rebuild needs.
// Swarm files are not repaired (§8).
struct RepairPolicy{
	std::chrono::steady_clock::duration archive_delay = REPAIR_DELAY_ARCHIVE;
	std::chrono::steady_clock::duration critical_delay = REPAIR_DELAY_CRITICAL;
	uint32_t audit_odds = 0;                     // AUDIT_ODDS on a peer; 1: every segment each pass; 0: never
	uint32_t full_scan_every = SCAN_FULL_EVERY;  // a selective scan looks at every file again
};

struct RepairReport{
	size_t files = 0;                 // durable files checked
	size_t segments = 0;              // segments rewritten
	std::vector<std::string> errors;  // per file; the next round retries them
};

// one path of the engine's listing of a layer, which ls shows and the repair walks: its current
// version, how many are current (more than one is a conflict), how many were dropped as untrusted,
// and whether all were, so `current` is the newest trusted one in the history instead
struct Listing{
	Manifest current;
	size_t versions = 0;
	size_t untrusted = 0;
	bool fell_back = false;
	bool complete = true;  // read from a quorum of the record's keepers (Versioned::complete)
};

// every path under a prefix with a trusted current version, in path order, and whether the control
// plane could list every path (Scan::complete)
struct FileList{
	std::vector<Listing> files;
	bool complete = true;
};

// whether `target` already holds unit `unit` of a segment, so it is not sent again
using Held = std::function<bool(uint32_t unit, const PeerId &target)>;

// one file's segments, audited and written again with its redundancy scheme and codec
struct SegmentWork{
	size_t required = 1;  // the units that rebuild a segment: one replica, or the k of a code
	// whether `holder` serves piece `piece` of `ref` as its id commits to
	std::function<Result<void>(const UnitRef &ref, const PeerId &holder, uint32_t piece)> prove;
	// stores again the units of `old` on `targets` that `held` says lack them: the new record
	std::function<Result<SegmentRecord>(const SegmentRecord &old, const Topology &targets, const Held &held)>
		rewrite;
};

// every version some snapshot names, by path
using Snapshotted = std::map<std::string, std::set<uint64_t>, std::less<>>;

// what the repair is handed: this peer, its clocks and liveness view, its transport, and the
// engine's file layer
struct RepairInputs{
	PeerId self;
	RepairPolicy policy;
	MonoClock clock;  // what repair delays count on
	WallClock wall;   // what retentions count on
	// asked between files: once it says yes, a pass ends where it is, so a peer stops promptly
	std::function<bool()> stopped = [] { return false; };
	std::function<std::optional<SteadyTime>(const PeerId &)> suspected_since{};
	// whether a unit of this peer's failed its check or is gone: this peer then rewrites the segment,
	// as no other suspects it
	std::function<bool(const UnitRef &)> damaged = [](const UnitRef &) { return false; };
	// counts the scrubs that found other damaged units than the one before: a scan that skips
	// settled files looks at every file again when it moves
	std::function<uint64_t()> damage = [] { return uint64_t{0}; };
	CallPeer call{};  // pings a holder that failed an audit; asks a holder to free a unit
	std::function<Result<FileList>(LayerId)> list{};
	std::function<Result<SegmentWork>(LayerId, const Manifest &)> segments{};
	// `m` with each holder `suspected` names replaced by one announced since that proves it holds
	// the unit, where there is one: where earlier repairs put the units of holders now gone
	std::function<Result<Manifest>(const Manifest &m, const std::function<bool(const PeerId &)> &suspected)>
		placed{};
	// announces `peer` as the new holder of a unit a repair stored again; no version is written
	std::function<Result<void>(const UnitRef &, const PeerId &peer)> announce{};
	// when version `m` counts from: its timestamp, or a Critical deletion's last approval
	std::function<uint64_t(LayerId, const Manifest &m)> written_us{};
	// every version of `current`'s path, oldest first, or an error if one could not be read
	std::function<Result<std::vector<Manifest>>(LayerId, const Manifest &current)> whole_history{};
	std::function<Result<Snapshotted>(LayerId)> snapshotted{};
	std::function<Topology()> holders{};  // every peer that may store a unit
	// when this peer first saw what `key` names, by its own clock, which its state notes the first
	// time; unset, the timestamps alone count
	std::function<Result<uint64_t>(const Bytes &key)> first_seen_us{};
};

// active() sees only each file's path, version and class; order() also sees the margin and due
// time of the files active() returned. A file the pass left with nothing to do is settled().
class IRepairScan : public Interface{
public:
	// whether this pass lists the files again, called once at its start: always, unless the scan
	// knows that nothing a pass acts on changed since the listing it has
	[[nodiscard]] virtual bool lists(const RepairInputs & /*in*/, const Topology & /*keepers*/){
		return true;
	}
	// the files a pass looks at: all of them, unless the scan remembers past passes
	[[nodiscard]] virtual std::vector<size_t> active(std::span<ScanFile> files) = 0;
	// closest to loss first, then Critical before Archive, as HDFS orders under-replicated blocks
	[[nodiscard]] virtual std::vector<size_t> order(std::span<const ScanFile> files){
		std::vector<size_t> out(files.size());
		std::iota(out.begin(), out.end(), size_t{0});
		std::ranges::stable_sort(out, {}, [&](size_t i){
			return std::pair(files[i].margin, files[i].storage_class != StorageClass::critical);
		});
		return out;
	}
	virtual void settled(const ScanFile & /*file*/, const Manifest & /*m*/) {}
};

class IRepair : public Interface{
public:
	// one pass over every current file of `layer`; `keepers` is the layout durable units go to
	[[nodiscard]] virtual Result<RepairReport> repair(const RepairInputs &in, const Topology &keepers,
	                                                  LayerId layer) = 0;
	// one mark and sweep of `layer` (Architecture §11.3), by the first of `keepers` this peer does
	// not suspect: every holder lists the units it stored before PURGE_WRITE_WINDOW ago and frees
	// those no kept version names. A version is kept while current, while a snapshot names it, and
	// until a later version replaced it longer ago than its class's retention, counted also from
	// when this peer first saw that version, so a backdated one waits as long as any; a Critical
	// version yields only to an approved Critical deletion. `files` counts the holders that
	// listed, `segments` the units freed.
	[[nodiscard]] virtual Result<RepairReport> purge(const RepairInputs &in, const Topology &keepers,
	                                                 LayerId layer) = 0;
};

// NOLINTEND(readability-redundant-member-init)

}  // namespace gfs
