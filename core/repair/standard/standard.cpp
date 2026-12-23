#include "repair/standard/standard.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "common/crypto.hpp"
#include "wire/bytes.hpp"
#include "wire/unit_ref.hpp"

namespace gfs{

namespace{

using Duration = std::chrono::steady_clock::duration;

bool suspected(const RepairInputs &s, const PeerId &p) { return s.suspected_since(p).has_value(); }

// how many holders of `record` this peer does not suspect
size_t unsuspected(const RepairInputs &s, const SegmentRecord &record){
	return static_cast<size_t>(
		std::ranges::count_if(record.holders, [&](const PeerId &p) { return !suspected(s, p); }));
}

// whether this peer is the first holder of `record` it does not suspect
bool primary(const RepairInputs &s, const SegmentRecord &record){
	const auto first =
		std::ranges::find_if_not(record.holders, [&](const PeerId &p) { return suspected(s, p); });
	return first != record.holders.end() && *first == s.self;
}

// the layer a pass is over, and the odds, 1 in `odds`, that a segment's primary audits one holder:
// the policy's, or 1 for a file the scan picked for its audit
struct Audit{
	LayerId layer;
	uint32_t odds = 0;
};

// the holder of `record` that failed an audit: one other unsuspected holder, drawn at random by
// the segment's primary with odds of 1 in audit.odds, that answered wrongly
std::optional<PeerId> failed_audit(const RepairInputs &s, const SegmentWork &io, const Audit &audit,
                                   const SegmentRecord &record){
	std::vector<uint32_t> others;
	for (uint32_t u = 0; u < record.holders.size(); ++u){
		if (record.holders[u] != s.self && !suspected(s, record.holders[u])){
			others.push_back(u);
		}
	}
	std::array<uint8_t, sizeof(uint64_t)> bytes{};
	random_bytes(bytes);
	const auto draw = std::bit_cast<uint64_t>(bytes);
	if (audit.odds == 0 || draw % audit.odds != 0 || others.empty() || !primary(s, record)){
		return std::nullopt;
	}
	const uint32_t u = others[(draw / audit.odds) % others.size()];
	const UnitRef ref{.layer = audit.layer, .id = record.unit_ids[u]};
	const auto piece = static_cast<uint32_t>(draw >> 32U);
	// a holder that does not even answer a ping is down, not lying: the repair delay covers it
	const Call ping{.to = record.holders[u], .type = FrameType::ping, .payload = {}, .timeout = PING_TIMEOUT};
	const bool honest = io.prove(ref, record.holders[u], piece).ok() ||
	                    io.prove(ref, record.holders[u], piece).ok() || !s.call(ping).ok();
	return honest ? std::nullopt : std::optional<PeerId>(record.holders[u]);
}

Duration delay_of(const RepairPolicy &policy, StorageClass storage_class){
	return storage_class == StorageClass::critical ? policy.critical_delay : policy.archive_delay;
}

// how long a lost unit may wait, and how few live holders make it wait no longer: one replica, or
// the k units an erasure code needs
struct Urgency{
	Duration delay{};
	size_t last = 1;
};

// whether this peer must repair `record` now: its own unit is damaged, or it is the primary and a
// holder is overdue, or suspected while no more holders are live than the segment needs
bool due(const RepairInputs &s, const SegmentRecord &record, LayerId layer, const Urgency &urgency){
	for (uint32_t u = 0; u < record.holders.size(); ++u){
		if (record.holders[u] == s.self && s.damaged({.layer = layer, .id = record.unit_ids[u]})){
			return true;
		}
	}
	if (!primary(s, record)){
		return false;
	}
	const auto now = s.clock();
	const size_t live = unsuspected(s, record);
	return std::ranges::any_of(record.holders, [&](const PeerId &p){
		const auto since = s.suspected_since(p);
		return since && (*since + urgency.delay <= now || live <= urgency.last);
	});
}

// whether `target` already holds unit `u` of `old`: one of its holders, unsuspected, not `liar`,
// and not this peer with its copy damaged
std::function<bool(uint32_t, const PeerId &)> held_in(const RepairInputs &s, LayerId layer,
                                                      const SegmentRecord &old, std::optional<PeerId> liar){
	return [&s, layer, &old, liar](uint32_t u, const PeerId &target){
		const UnitRef ref{.layer = layer, .id = old.unit_ids[u]};
		for (uint32_t j = 0; j < old.holders.size(); ++j){
			if (old.holders[j] == target && old.unit_ids[j] == ref.id && target != liar &&
			    !suspected(s, target) && !(target == s.self && s.damaged(ref))){
				return true;
			}
		}
		return false;
	};
}

// `keepers` without the peers this one suspects, dead or not yet, nor `liar`
Topology targets_for(const RepairInputs &s, Topology keepers, const std::optional<PeerId> &liar){
	std::ranges::for_each(
		keepers.peers, [&](PeerDescriptor &p) { p.alive = p.alive && !suspected(s, p.id) && p.id != liar; });
	return keepers;
}

// announces each holder of `now` that `old` did not name for its unit
Result<void> announce_moved(const RepairInputs &s, LayerId layer, const SegmentRecord &old,
                            const SegmentRecord &now){
	for (size_t u = 0; u < now.holders.size(); ++u){
		if (now.holders[u] != old.holders[u]){
			GFS_TRY(s.announce({.layer = layer, .id = now.unit_ids[u]}, now.holders[u]));
		}
	}
	return {};
}

// stores again the units of the due segments of `repaired` on targets that lack them, announces
// their new holders, and returns how many segments were repaired
Result<size_t> rewrite(const RepairInputs &s, const Topology &keepers, const Audit &audit,
                       Manifest &repaired){
	const LayerId layer = audit.layer;
	const Result<SegmentWork> io = s.segments(layer, repaired);
	GFS_TRY(io);
	const Urgency urgency{.delay = delay_of(s.policy, repaired.storage_class), .last = io.value().required};
	size_t count = 0;
	Result<void> failed;
	for (SegmentRecord &old : repaired.segments){
		// a holder that failed its audit holds nothing and gets nothing, as far as this repair goes
		const std::optional<PeerId> liar = failed_audit(s, io.value(), audit, old);
		if (!liar && !due(s, old, layer, urgency)){
			continue;
		}
		Result<SegmentRecord> record =
			io.value().rewrite(old, targets_for(s, keepers, liar), held_in(s, layer, old, liar));
		const Result<void> told =
			record.ok() ? announce_moved(s, layer, old, record.value()) : Result<void>(record.error());
		if (!told.ok()){
			failed = told.error();
			continue;
		}
		old = std::move(record).value();
		++count;
	}
	return count > 0 || failed.ok() ? Result<size_t>(count) : Result<size_t>(failed.error());
}

// what the scan knows of `m` once its segments are read: the fewest unsuspected holders of any
// segment, and when the first suspected holder's delay falls due
ScanFile scan_file(const RepairInputs &s, const Manifest &m, ScanFile out){
	out.margin = SIZE_MAX;
	const Duration delay = delay_of(s.policy, m.storage_class);
	for (const SegmentRecord &r : m.segments){
		out.margin = std::min(out.margin, unsuspected(s, r));
		for (const PeerId &p : r.holders){
			const std::optional<SteadyTime> since = s.suspected_since(p);
			out.due = since && (!out.due || *since + delay < *out.due) ? *since + delay : out.due;
		}
	}
	return out;
}

// a file a pass looks at: its current version as placed now, after earlier repairs, and what the
// scan knows of it; `placed` holds the error if its provider records could not be read
struct Look{
	Result<Manifest> placed;
	ScanFile scan;
};

// the durable files of `listed` a pass looks at, as the scan picks and orders them; the others'
// segments are not read
std::vector<Look> repair_order(const RepairInputs &s, IRepairScan &scan, const std::vector<Listing> &listed){
	std::vector<const Listing *> durable;
	std::vector<ScanFile> files;
	for (const Listing &l : listed){
		const Manifest &m = l.current;
		// a file read from fewer keepers than a quorum waits: its commit would be refused anyway
		if (m.kind == ManifestKind::file && m.storage_class != StorageClass::swarm && l.complete){
			durable.push_back(&l);
			files.push_back({.storage_class = m.storage_class, .path = m.path, .version = m.version});
		}
	}
	std::vector<Look> looks;
	std::vector<ScanFile> active;
	for (const size_t i : scan.active(files)){
		Result<Manifest> now =
			s.placed(durable.at(i)->current, [&s](const PeerId &p) { return suspected(s, p); });
		const ScanFile known = scan_file(s, now.ok() ? now.value() : durable[i]->current, files[i]);
		looks.push_back({std::move(now), known});
		active.push_back(known);
	}
	std::vector<Look> out;
	std::ranges::for_each(scan.order(active), [&](size_t i) { out.push_back(looks.at(i)); });
	return out;
}

void add_units(std::set<UnitId> &out, const Manifest &m){
	std::ranges::for_each(
		m.segments, [&out](const SegmentRecord &r) { out.insert(r.unit_ids.begin(), r.unit_ids.end()); });
}

// when the versions above the one looked at arrived: the first of them, and the first approved
// Critical deletion; never, while there is none
struct Replaced{
	uint64_t at = UINT64_MAX;
	uint64_t deleted_at = UINT64_MAX;
};

// adds the units of the versions of `history`, oldest first, that are kept: one a snapshot names
// (`named`), and one no later version replaced longer ago than its class's retention and the
// guild's clock skew. Only an approved Critical deletion replaces a Critical version.
Result<void> add_kept(const RepairInputs &s, const std::vector<Manifest> &history,
                      const std::set<uint64_t> *named, std::set<UnitId> &live){
	const uint64_t now = s.wall();
	Replaced above;         // by the versions above the one looked at
	Replaced with = above;  // and by its siblings
	for (auto m = history.rbegin(); m != history.rend(); ++m){
		above = m != history.rbegin() && m->version != std::prev(m)->version ? with : above;
		const bool critical = m->storage_class == StorageClass::critical;
		const uint64_t since = critical ? above.deleted_at : above.at;
		if (since > now || now - since < to_us(retention_of(m->storage_class) + CERTIFICATE_SKEW) ||
		    (named != nullptr && named->contains(m->version))){
			add_units(live, *m);
		}
		if (m->version == history.front().version){
			continue;  // nothing below it to replace
		}
		// a version whose writer backdated it counts from when this peer first saw it
		const std::string key = "seen/" + std::to_string(m->layer.value) + "/" + m->path + "#";
		const Result<uint64_t> seen = s.first_seen_us
		                                  ? s.first_seen_us(text_bytes(key + std::to_string(m->version)))
		                                  : Result<uint64_t>(uint64_t{0});
		GFS_TRY(seen);
		const uint64_t arrived = std::max(s.written_us(m->layer, *m), seen.value());
		with.at = std::min(with.at, arrived);
		with.deleted_at = critical && m->kind == ManifestKind::tombstone ? std::min(with.deleted_at, arrived)
		                                                                 : with.deleted_at;
	}
	return {};
}

// adds the units the kept versions of `l`'s path name, beside its current one
Result<void> add_history(const RepairInputs &s, const Listing &l, const Snapshotted &snapshotted,
                         std::set<UnitId> &live){
	const Result<std::vector<Manifest>> history = l.complete && !s.stopped()
	                                                  ? s.whole_history(l.current.layer, l.current)
	                                                  : Error{"read from too few keepers, or stopped"};
	GFS_TRY(history);
	if (l.fell_back){
		// a head read from the history keeps every version: one since, maybe by a member now
		// revoked, may have brought a version back
		std::ranges::for_each(history.value(), [&](const Manifest &m) { add_units(live, m); });
		return {};
	}
	const auto named = snapshotted.find(l.current.path);
	return add_kept(s, history.value(), named == snapshotted.end() ? nullptr : &named->second, live);
}

// every unit a kept version of `layer` names, as units are shared by content. An error if a path,
// a history or the snapshots may be incomplete: the sweep frees what is not here.
Result<std::set<UnitId>> live_units(const RepairInputs &s, LayerId layer){
	const Result<FileList> listed = s.list(layer);
	GFS_TRY(listed);
	if (!listed.value().complete){
		return Error{"too few keepers answered to list every path"};
	}
	const Result<Snapshotted> snapshotted = s.snapshotted(layer);
	GFS_TRY(snapshotted);
	std::set<UnitId> live;
	for (const Listing &l : listed.value().files){
		add_units(live, l.current);
		const bool only = l.current.version == 1 && l.versions == 1 && !l.fell_back && l.complete;
		const Result<void> kept = only ? Result<void>{} : add_history(s, l, snapshotted.value(), live);
		if (!kept.ok()){
			return Error{l.current.path + ": " + kept.error().message};
		}
	}
	return live;
}

Result<Bytes> purge_call(const RepairInputs &s, FrameType type, const UnitRef &ref, const PeerId &holder){
	Bytes payload;
	encode_unit_ref(ref, payload);
	Writer(payload).u64(s.wall() - std::min<uint64_t>(s.wall(), to_us(PURGE_WRITE_WINDOW)));
	return s.call({.to = holder, .type = type, .payload = payload, .timeout = RPC_TIMEOUT});
}

// frees the units `holder` stored before the write window that are not in `live`, a list at a
// time; returns how many, or why it did not list them
Result<size_t> sweep(const RepairInputs &s, LayerId layer, const PeerId &holder,
                     const std::set<UnitId> &live){
	size_t freed = 0;
	UnitRef at{.layer = layer, .id = {}};
	for (size_t listed = UNITS_PER_LIST; listed == UNITS_PER_LIST && !s.stopped();){
		const Result<Bytes> ids = purge_call(s, FrameType::shard_list, at, holder);
		GFS_TRY(ids);
		listed = ids.value().size() / ID_SIZE;
		for (size_t i = 0; i < listed; ++i){
			std::ranges::copy(ByteView(ids.value()).subspan(i * ID_SIZE, ID_SIZE),
			                  std::as_writable_bytes(std::span(at.id.bytes)).begin());
			freed += !live.contains(at.id) && purge_call(s, FrameType::shard_remove, at, holder).ok() ? 1 : 0;
		}
	}
	return freed;
}

}  // namespace

Result<RepairReport> StandardRepair::repair(const RepairInputs &s, const Topology &keepers, LayerId layer){
	if (scan_->lists(s, keepers)){
		listed_.clear();
	}
	if (!listed_.contains(layer)){
		Result<FileList> listed = s.list(layer);
		GFS_TRY(listed);
		listed_.emplace(layer, std::move(listed).value());
	}
	RepairReport report;
	// a repair writes no version: it stores the units again and announces their holders, which the
	// next pass, a read and a listing find where the manifest's holder is gone
	for (Look &look : repair_order(s, *scan_, listed_.at(layer).files)){
		if (s.stopped()){
			break;
		}
		++report.files;
		const Audit audit{.layer = layer, .odds = look.scan.audit ? 1 : s.policy.audit_odds};
		const Result<size_t> rewritten =
			look.placed.ok() ? rewrite(s, keepers, audit, look.placed.value()) : look.placed.error();
		if (!rewritten.ok()){
			report.errors.push_back("repair " + std::string(look.scan.path) + ": " +
			                        rewritten.error().message);
			continue;
		}
		report.segments += rewritten.value();
		if (rewritten.value() == 0){
			scan_->settled(look.scan, look.placed.value());
		}
	}
	return report;
}

Result<RepairReport> StandardRepair::purge(const RepairInputs &s, const Topology &keepers, LayerId layer){
	const auto leader =
		std::ranges::find_if(keepers.peers, [&](const PeerDescriptor &p) { return !suspected(s, p.id); });
	if (leader == keepers.peers.end() || leader->id != s.self){
		return RepairReport{};
	}
	const Result<std::set<UnitId>> live = live_units(s, layer);
	if (!live.ok()){
		return s.stopped() ? Result<RepairReport>(RepairReport{})
		                   : Error{"no purge this round: " + live.error().message};
	}
	RepairReport report;
	// a holder that is away keeps its units, which a later round frees
	for (const PeerDescriptor &peer : s.holders().peers){
		const PeerId &holder = peer.id;
		if (suspected(s, holder) || s.stopped()){
			continue;
		}
		const Result<size_t> freed = sweep(s, layer, holder, live.value());
		report.files += freed.ok() ? 1 : 0;
		report.segments += freed.ok() ? freed.value() : 0;
		if (!freed.ok()){
			report.errors.push_back("purge: " + freed.error().message);
		}
	}
	return report;
}

}  // namespace gfs
