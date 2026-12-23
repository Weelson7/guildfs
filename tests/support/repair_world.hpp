// a layer of archive files and a liveness view, faked for the repair module alone: what a pass
// rewrites, announces and how many files it looked at
#pragma once

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "repair/api.hpp"
#include "support/fixtures.hpp"

namespace gfs::test{

// NOLINTBEGIN(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs them
struct RepairWorld{
	SteadyTime now{std::chrono::hours(1)};
	std::map<PeerId, SteadyTime> down;  // whom this peer suspects, and since when
	std::map<std::string, Manifest, std::less<>> files;
	bool failing = false;  // every rewrite fails
	size_t rewrites = 0;
	size_t announces = 0;
	std::map<PeerId, PeerId> moved;  // a suspected holder's units, where a repair put them
	size_t audits = 0;
	Topology keepers = topology(9, 0);

	// one archive file of one segment held by `holders`
	void add(const std::string &path, std::vector<PeerId> holders){
		Manifest m;
		m.path = path;
		m.version = 1;
		m.storage_class = StorageClass::archive;
		m.segments.resize(1);
		m.segments[0].unit_ids.resize(holders.size());
		m.segments[0].holders = std::move(holders);
		files[path] = m;
	}

	RepairInputs inputs(){
		RepairInputs in{.self = peer(1),
		                .policy = {.archive_delay = std::chrono::minutes(10),
		                           .critical_delay = std::chrono::minutes(1),
		                           .audit_odds = 0},
		                .clock = [this] { return now; },
		                .wall = [] { return uint64_t{1} << 50U; }};
		in.suspected_since = [this](const PeerId &p){
			const auto d = down.find(p);
			return d == down.end() ? std::nullopt : std::optional(d->second);
		};
		in.list = [this](LayerId){
			FileList out;
			for (const auto &[path, m] : files){
				out.files.push_back({.current = m, .versions = 1});
			}
			return Result<FileList>(out);
		};
		in.segments = [this](LayerId, const Manifest &) { return Result<SegmentWork>(work()); };
		// as the engine does: a suspected holder gives way to the one a repair announced for it
		in.placed = [this](const Manifest &m, const std::function<bool(const PeerId &)> &suspected){
			Manifest out = m;
			for (PeerId &p : out.segments[0].holders){
				p = suspected(p) && moved.contains(p) ? moved.at(p) : p;
			}
			return Result<Manifest>(out);
		};
		in.announce = [this](const UnitRef &, const PeerId &){
			++announces;
			return Result<void>{};
		};
		return in;
	}

	// a rewrite moves every suspected holder's unit to peer 9
	SegmentWork work(){
		return {.required = 1,
		        .prove =
		            [this](const UnitRef &, const PeerId &, uint32_t){
						++audits;
						return Result<void>{};
					},
		        .rewrite =
		            [this](const SegmentRecord &old, const Topology &, const Held &){
						if (failing){
							return Result<SegmentRecord>(Error{"no live holder answered"});
						}
						++rewrites;
						SegmentRecord next = old;
						for (PeerId &p : next.holders){
							if (down.contains(p)){
								moved[p] = peer(9);
								p = peer(9);
							}
						}
						return Result<SegmentRecord>(next);
					}};
	}
};
// NOLINTEND(readability-redundant-member-init)

}  // namespace gfs::test
