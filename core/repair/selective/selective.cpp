#include "repair/selective/selective.hpp"

#include <algorithm>
#include <utility>

namespace gfs{

// a full pass forgets every settled file, so a change this scan missed is caught late rather than
// never, and so does a scrub that found damage, as a damaged unit of this peer's changes no holder
bool SelectiveScan::lists(const RepairInputs &in, const Topology &keepers){
	now_ = in.clock();
	audit_odds_ = in.policy.audit_odds;
	const uint64_t damage = in.damage();
	const bool full = passes_++ % in.policy.full_scan_every == 0 || damage != damage_;
	if (full){
		files_.clear();
		held_.clear();
		holders_.clear();
	}
	damage_ = damage;
	return forget_changed(in, keepers) || full;
}

// the files that changed, wait on a delay or audit now due, or that no pass settled
std::vector<size_t> SelectiveScan::active(std::span<ScanFile> files){
	std::vector<size_t> out;
	for (size_t i = 0; i < files.size(); ++i){
		const auto seen = files_.find(files[i].path);
		const bool look = seen == files_.end() || seen->second.version != files[i].version ||
		                  seen->second.due.value_or(SteadyTime::max()) <= now_;
		files[i].audit = !look && seen->second.audit_pass <= passes_;
		if (look || files[i].audit){
			out.push_back(i);
		}
	}
	return out;
}

// forgets the settled files of every peer whose state changed since the last pass: down, back, or
// out of the live keepers (revoked or out of the layout); whether any peer's did
bool SelectiveScan::forget_changed(const RepairInputs &in, const Topology &keepers){
	bool changed = false;
	std::map<PeerId, Holder> now;
	for (const PeerDescriptor &p : keepers.peers){
		now[p.id] = {};
	}
	for (const auto &[id, peer] : held_){
		now[id] = {};
	}
	for (auto &[id, peer] : now){
		const auto kept = std::ranges::find(keepers.peers, id, &PeerDescriptor::id);
		peer = {.since = in.suspected_since(id), .kept = kept != keepers.peers.end() && kept->alive};
		const auto before = holders_.find(id);
		const auto files = held_.find(id);
		changed = changed || before == holders_.end() || before->second != peer;
		if ((before == holders_.end() || before->second != peer) && files != held_.end()){
			std::ranges::for_each(files->second, [this](const std::string &path) { files_.erase(path); });
			held_.erase(files);
		}
	}
	holders_ = std::move(now);
	return changed;
}

// skips `file` until a holder changes, its delay falls due, or its audit comes round after a draw
// of 1 to 2 * audit_odds - 1 passes, as often on average as under the full scan. A delay already
// past is the primary's to act on; this peer looks again when a holder changes.
void SelectiveScan::settled(const ScanFile &file, const Manifest &m){
	const uint64_t audit =
		audit_odds_ == 0 ? UINT64_MAX : passes_ + 1 + (draw_() % (2 * uint64_t{audit_odds_} - 1));
	const std::optional<SteadyTime> due = file.due && *file.due > now_ ? file.due : std::nullopt;
	files_.insert_or_assign(std::string(file.path),
	                        Settled{.version = file.version, .due = due, .audit_pass = audit});
	for (const SegmentRecord &r : m.segments){
		std::ranges::for_each(r.holders, [&](const PeerId &p) { held_[p].insert(std::string(file.path)); });
	}
}

}  // namespace gfs
