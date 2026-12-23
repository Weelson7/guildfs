// the repair module alone, handed fakes instead of a guild
#include <doctest/doctest.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "placement/gcrush/gcrush.hpp"
#include "repair/full/full.hpp"
#include "repair/selective/selective.hpp"
#include "repair/standard/standard.hpp"
#include "support/fixtures.hpp"
#include "support/repair_world.hpp"

using namespace std::chrono_literals;

namespace{

constexpr gfs::LayerId LAYER{0};

// one archive file of one segment held by peers 1 to 3, peer 3 suspected since `since`
struct Fakes{
	gfs::SteadyTime now{std::chrono::hours(1)};
	gfs::SteadyTime since = now;
	std::vector<gfs::PeerId> announced;  // the new holder of each unit a repair stored again
	gfs::StandardRepair repair{std::make_unique<gfs::FullScan>()};

	gfs::RepairInputs inputs(){
		gfs::RepairInputs in{.self = gfs::test::peer(1),
		                     .policy = {.archive_delay = 10min, .critical_delay = 1min},
		                     .clock = [this] { return now; },
		                     .wall = [] { return uint64_t{0}; }};
		in.suspected_since = [this](const gfs::PeerId &p){
			return p == gfs::test::peer(3) ? std::optional(since) : std::nullopt;
		};
		in.list = [](gfs::LayerId) { return gfs::Result<gfs::FileList>(listing()); };
		in.segments = [](gfs::LayerId, const gfs::Manifest &){
			return gfs::Result<gfs::SegmentWork>(gfs::SegmentWork{
				.required = 1,
				.prove = {},
				.rewrite = [](const gfs::SegmentRecord &old, const gfs::Topology &, const gfs::Held &){
					gfs::SegmentRecord next = old;
					next.holders[2] = gfs::test::peer(4);
					return gfs::Result<gfs::SegmentRecord>(next);
				}});
		};
		in.placed = [](const gfs::Manifest &m, const std::function<bool(const gfs::PeerId &)> &){
			return gfs::Result<gfs::Manifest>(m);
		};
		in.announce = [this](const gfs::UnitRef &, const gfs::PeerId &peer){
			announced.push_back(peer);
			return gfs::Result<void>{};
		};
		return in;
	}

	static gfs::FileList listing(){
		gfs::Manifest m;
		m.path = "a";
		m.storage_class = gfs::StorageClass::archive;
		m.segments.resize(1);
		m.segments[0].unit_ids.resize(3);
		m.segments[0].holders = {gfs::test::peer(1), gfs::test::peer(2), gfs::test::peer(3)};
		return {.files = {{.current = m, .fell_back = false, .complete = true}}, .complete = true};
	}
};

}  // namespace

TEST_CASE("repair module: a holder suspected past its delay is replaced and its new holder announced"){
	Fakes f;
	gfs::RepairInputs in = f.inputs();
	CHECK(f.repair.repair(in, {}, LAYER).value().segments == 0);  // the delay lasts
	CHECK(f.announced.empty());
	f.now += 10min;
	const gfs::RepairReport report = f.repair.repair(in, {}, LAYER).value();
	CHECK(report.files == 1);
	CHECK(report.segments == 1);
	REQUIRE(f.announced.size() == 1);
	CHECK(f.announced[0] == gfs::test::peer(4));
	in.self = gfs::test::peer(2);  // not the primary: never repairs
	CHECK(f.repair.repair(in, {}, LAYER).value().segments == 0);
}

TEST_CASE("repair module: an overdue holder is replaced at once, on a machine just started too"){
	Fakes f;
	f.now = gfs::SteadyTime{1s};  // up for less than any delay
	f.since = gfs::OVERDUE;
	const gfs::RepairInputs in = f.inputs();
	CHECK(f.repair.repair(in, {}, LAYER).value().segments == 1);
	CHECK(f.announced.size() == 1);
	// a file whose segments cannot be worked on is reported, and the pass goes on
	gfs::RepairInputs broken = f.inputs();
	broken.segments = [](gfs::LayerId, const gfs::Manifest &){
		return gfs::Result<gfs::SegmentWork>(gfs::Error{"no scheme for it"});
	};
	const gfs::RepairReport report = f.repair.repair(broken, {}, LAYER).value();
	REQUIRE(report.errors.size() == 1);
	CHECK(report.errors[0].find("no scheme for it") != std::string::npos);
}

TEST_CASE("repair module: only the first keeper this peer does not suspect purges"){
	Fakes f;
	gfs::RepairInputs in = f.inputs();
	in.list = [](gfs::LayerId) { return gfs::Result<gfs::FileList>(gfs::Error{"not asked"}); };
	gfs::Topology keepers;
	keepers.peers.resize(2);
	keepers.peers[0].id = gfs::test::peer(3);
	keepers.peers[1].id = gfs::test::peer(2);
	CHECK(f.repair.purge(in, keepers, LAYER).value().files == 0);  // peer 2 leads, not peer 1
	keepers.peers[1].id = gfs::test::peer(1);
	CHECK(f.repair.purge(in, keepers, LAYER).error().message == "no purge this round: not asked");
}

TEST_CASE("repair module: a purge reads a holder's units a list at a time"){
	Fakes f;
	gfs::RepairInputs in = f.inputs();
	in.list = [](gfs::LayerId) { return gfs::Result<gfs::FileList>(gfs::FileList{}); };
	in.snapshotted = [](gfs::LayerId) { return gfs::Result<gfs::Snapshotted>(gfs::Snapshotted{}); };
	in.holders = []{
		gfs::Topology only;
		only.peers.resize(1);
		only.peers[0].id = gfs::test::peer(2);
		return only;
	};
	// a full list of units, then a short one: the second is asked from the last unit of the first
	std::vector<gfs::Bytes> asked;
	size_t removed = 0;
	in.call = [&](const gfs::Call &c){
		if (c.type == gfs::FrameType::shard_remove){
			++removed;
			return gfs::Result<gfs::Bytes>(gfs::Bytes{});
		}
		asked.emplace_back(c.payload.begin(), c.payload.end());
		gfs::Bytes ids((asked.size() == 1 ? gfs::UNITS_PER_LIST : 1) * gfs::ID_SIZE);
		ids.back() = std::byte{7};
		return gfs::Result<gfs::Bytes>(ids);
	};
	gfs::Topology keepers;
	keepers.peers.resize(1);
	keepers.peers[0].id = gfs::test::peer(1);
	const gfs::RepairReport swept = f.repair.purge(in, keepers, LAYER).value();
	CHECK(swept.files == 1);
	CHECK(swept.segments == gfs::UNITS_PER_LIST + 1);
	CHECK(removed == swept.segments);
	REQUIRE(asked.size() == 2);
	CHECK(asked[1][gfs::UNIT_REF_SIZE - 1] == std::byte{7});
}

namespace{

using gfs::test::peer;

// how many files a pass of `repair` looked at
size_t looked(gfs::IRepair &repair, gfs::test::RepairWorld &w){
	return repair.repair(w.inputs(), w.keepers, LAYER).value().files;
}

}  // namespace

namespace{

// how many of the segments that held peer 1 each other keeper rewrites once peer 1 is lost, over
// `segments` segments of 3 replicas placed by gcrush on `keepers` keepers; the total last
std::vector<size_t> primaries(uint8_t keepers, uint32_t segments){
	const gfs::Gcrush gcrush;
	gfs::test::RepairWorld w;
	w.keepers = gfs::test::topology(keepers, 1);
	for (uint32_t i = 0; i < segments; ++i){
		const gfs::PlacementRequest unit{.seed = gfs::test::unit(i),
		                                 .units = 3,
		                                 .unit_bytes = 1,
		                                 .storage_class = gfs::StorageClass::archive};
		w.add(std::to_string(i), gcrush.place(w.keepers, unit).value());
	}
	w.down[peer(1)] = w.now - 1h;
	std::vector<size_t> out;
	size_t lost = 0;
	for (uint8_t k = 2; k <= keepers; ++k){
		gfs::test::RepairWorld mine = w;
		gfs::RepairInputs in = mine.inputs();
		in.self = peer(k);
		gfs::StandardRepair repair(std::make_unique<gfs::FullScan>());
		(void)repair.repair(in, mine.keepers, LAYER);
		out.push_back(mine.rewrites);
		lost += mine.rewrites;
	}
	out.push_back(lost);
	return out;
}

}  // namespace

// declustered repair (hw3): the segments of a lost keeper are spread over the survivors, so each
// rewrites about its share, and every one is rewritten by exactly one of them
TEST_CASE("repair module: a lost keeper's segments are spread over the survivors' primaries"){
	constexpr uint32_t SEGMENTS = 3000;
	for (const uint8_t keepers : {uint8_t{4}, uint8_t{6}, uint8_t{8}}){
		const std::vector<size_t> counts = primaries(keepers, SEGMENTS);
		const size_t lost = counts.back();
		const size_t share = lost / (keepers - 1U);
		std::string line;
		for (size_t i = 0; i + 1 < counts.size(); ++i){
			line += std::to_string(counts[i]) + " ";
			CHECK(counts[i] * 4 > share * 3);
			CHECK(counts[i] * 4 < share * 5);
		}
		MESSAGE(int{keepers} << " keepers, " << lost << " segments lost, primaries " << line);
		CHECK(lost * keepers > SEGMENTS * 3 * 9 / 10);  // about 3 of every `keepers` held peer 1
	}
}

TEST_CASE("selective scan: a settled file is skipped, and the files are listed again once a keeper changes"){
	gfs::StandardRepair repair(std::make_unique<gfs::SelectiveScan>());
	gfs::test::RepairWorld w;
	w.add("a", {peer(1), peer(2), peer(3)});
	w.add("b", {peer(2), peer(3), peer(4)});
	gfs::RepairInputs in = w.inputs();
	size_t lists = 0;
	bool failing = false;
	in.list = [&, list = in.list](gfs::LayerId layer){
		++lists;
		return failing ? gfs::Result<gfs::FileList>(gfs::Error{"no quorum"}) : list(layer);
	};
	const auto looked_at = [&] { return repair.repair(in, w.keepers, LAYER).value().files; };
	CHECK(looked_at() == 2);
	CHECK(looked_at() == 0);
	// a new version and a new file are healthy as written: the listing kept serves while no keeper
	// changes state
	w.files["b"].version = 2;
	w.add("c", {peer(5), peer(6), peer(7)});
	CHECK(looked_at() == 0);
	CHECK(lists == 1);
	w.down[peer(8)] = w.now;  // a keeper that holds none of them
	CHECK(looked_at() == 2);  // listed again: the new version of b, and c
	CHECK(lists == 2);
	CHECK(looked_at() == 0);
	// a listing that failed is asked for again at the next pass, though nothing changed since
	w.down[peer(9)] = w.now;
	failing = true;
	CHECK(repair.repair(in, w.keepers, LAYER).error().message == "no quorum");
	failing = false;
	CHECK(looked_at() == 0);
	CHECK(lists == 4);
}

TEST_CASE("selective scan: a file is looked at again once one of its holders changes"){
	gfs::StandardRepair repair(std::make_unique<gfs::SelectiveScan>());
	gfs::test::RepairWorld w;
	w.add("a", {peer(1), peer(2), peer(3)});
	w.add("b", {peer(1), peer(2), peer(4)});
	CHECK(looked(repair, w) == 2);
	w.down[peer(3)] = w.now;  // went down: only a holds a unit of it
	CHECK(looked(repair, w) == 1);
	CHECK(looked(repair, w) == 0);  // its delay lasts
	w.down.clear();                 // came back
	CHECK(looked(repair, w) == 1);
	w.keepers.peers[3].alive = false;  // peer 4 left the live keepers
	CHECK(looked(repair, w) == 1);
	CHECK(looked(repair, w) == 0);
}

TEST_CASE("selective scan: a holder this peer is not primary for leaves the file to its primary"){
	gfs::StandardRepair repair(std::make_unique<gfs::SelectiveScan>());
	gfs::test::RepairWorld w;
	w.add("a", {peer(2), peer(1), peer(3)});
	w.down[peer(3)] = w.now - 1h;
	CHECK(looked(repair, w) == 1);
	CHECK(looked(repair, w) == 0);
	CHECK(w.rewrites == 0);
	w.down[peer(2)] = w.now;  // the primary went down too: this peer is the primary now
	CHECK(looked(repair, w) == 1);
	CHECK(w.rewrites == 1);
}

TEST_CASE("selective scan: a settled file is audited when its audit comes round"){
	gfs::StandardRepair repair(std::make_unique<gfs::SelectiveScan>());
	gfs::test::RepairWorld w;
	w.add("a", {peer(1), peer(2), peer(3)});
	gfs::RepairInputs in = w.inputs();
	in.policy.audit_odds = 1;
	CHECK(repair.repair(in, w.keepers, LAYER).value().files == 1);
	const size_t first = w.audits;
	CHECK(repair.repair(in, w.keepers, LAYER).value().files == 1);  // audits are due every pass
	CHECK(w.audits > first);
}

TEST_CASE("selective scan: a scrub that found other damage makes it look at every file again"){
	gfs::StandardRepair repair(std::make_unique<gfs::SelectiveScan>());
	gfs::test::RepairWorld w;
	w.add("a", {peer(1), peer(2), peer(3)});
	w.add("b", {peer(1), peer(3), peer(4)});
	gfs::RepairInputs in = w.inputs();
	uint64_t damage = 0;
	in.damage = [&damage] { return damage; };
	in.policy.audit_odds = 0;
	const auto looked_at = [&] { return repair.repair(in, w.keepers, LAYER).value().files; };
	CHECK(looked_at() == 2);
	CHECK(looked_at() == 0);
	// a damaged unit of this peer's changes no holder and no version: only the scrub tells
	damage = 1;
	CHECK(looked_at() == 2);
	CHECK(looked_at() == 0);  // the same damage, still there, is no reason to look again
}

TEST_CASE("selective scan: every SCAN_FULL_EVERY passes it looks at every file again"){
	gfs::StandardRepair repair(std::make_unique<gfs::SelectiveScan>());
	gfs::test::RepairWorld w;
	w.add("a", {peer(1), peer(2), peer(3)});
	size_t total = 0;
	for (uint64_t i = 0; i <= gfs::SCAN_FULL_EVERY; ++i){
		total += looked(repair, w);
	}
	CHECK(total == 2);
}

// the files a pass looks at when 1 of 1,000 lost a holder: every one under full, one under
// selective, plus the audits that come round
TEST_CASE("selective scan: files looked at per pass, 1 of 1,000 files lost a holder"){
	for (const uint32_t odds : {0U, gfs::AUDIT_ODDS}){
		gfs::StandardRepair full(std::make_unique<gfs::FullScan>());
		gfs::StandardRepair selective(std::make_unique<gfs::SelectiveScan>());
		gfs::test::RepairWorld w;
		for (int i = 0; i < 1000; ++i){
			w.add(std::to_string(i), {peer(1), peer(2), peer(i == 0 ? 5 : 3)});
		}
		gfs::RepairInputs in = w.inputs();
		in.policy.audit_odds = odds;
		(void)full.repair(in, w.keepers, LAYER);
		(void)selective.repair(in, w.keepers, LAYER);
		w.down[peer(5)] = w.now;
		const size_t by_full = full.repair(in, w.keepers, LAYER).value().files;
		const size_t by_selective = selective.repair(in, w.keepers, LAYER).value().files;
		size_t steady = 0;  // over the next 32 passes, nothing changing
		for (int i = 0; i < 32; ++i){
			steady += selective.repair(in, w.keepers, LAYER).value().files;
		}
		MESSAGE("audit odds " << odds << ": full looked at " << by_full << ", selective at " << by_selective
		                      << ", then " << steady << " in 32 passes");
		CHECK(by_full == 1000);
		CHECK(by_selective >= 1);
		CHECK(by_selective <= (odds == 0 ? 1 : 1000 / odds * 2));
	}
}
