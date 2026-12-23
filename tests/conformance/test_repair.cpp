// IRepairScan conformance (Architecture §3, §13.5), alone and inside the repair pass: every
// implementation is listed in implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <set>
#include <string_view>
#include <vector>

#include "repair/api.hpp"
#include "repair/full/full.hpp"
#include "repair/selective/selective.hpp"
#include "repair/standard/standard.hpp"
#include "support/repair_world.hpp"

using namespace std::chrono_literals;

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::IRepairScan>()> make;
};

std::vector<Implementation> implementations(){
	return {{"full", [] { return std::make_unique<gfs::FullScan>(); }},
	        {"selective", [] { return std::make_unique<gfs::SelectiveScan>(); }}};
}

constexpr gfs::LayerId LAYER{0};

gfs::RepairReport pass(gfs::IRepair &repair, gfs::test::RepairWorld &w){
	return repair.repair(w.inputs(), w.keepers, LAYER).value();
}

}  // namespace

TEST_CASE("repair conformance: a pass visits distinct files, closest to loss first"){
	using gfs::StorageClass;
	const std::vector<gfs::ScanFile> files{{.storage_class = StorageClass::archive, .margin = 3},
	                                       {.storage_class = StorageClass::archive, .margin = 1},
	                                       {.storage_class = StorageClass::critical, .margin = 3},
	                                       {.storage_class = StorageClass::critical, .margin = 2}};
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto scan = impl.make();
		const std::vector<size_t> order = scan->order(files);
		CHECK(std::set<size_t>(order.begin(), order.end()).size() == order.size());
		for (size_t i = 1; i < order.size(); ++i){
			REQUIRE(order[i] < files.size());
			CHECK(files[order[i - 1]].margin <= files[order[i]].margin);
		}
		// the first pass visits every file, so nothing waits for a pass that never comes
		CHECK(order.size() == files.size());
		CHECK(scan->order({}).empty());
	}
}

TEST_CASE("full scan: Critical before Archive at the same margin, else the order listed"){
	gfs::FullScan scan;
	using gfs::StorageClass;
	const std::vector<gfs::ScanFile> files{{.storage_class = StorageClass::archive, .margin = 3},
	                                       {.storage_class = StorageClass::archive, .margin = 1},
	                                       {.storage_class = StorageClass::critical, .margin = 3},
	                                       {.storage_class = StorageClass::archive, .margin = 3}};
	CHECK(scan.order(files) == std::vector<size_t>{1, 2, 0, 3});
}

TEST_CASE("repair conformance: a file that lost a holder is repaired once its delay is due"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		gfs::StandardRepair repair(impl.make());
		gfs::test::RepairWorld w;
		w.add("a", {gfs::test::peer(1), gfs::test::peer(2), gfs::test::peer(3)});
		w.down[gfs::test::peer(3)] = w.now;
		CHECK(pass(repair, w).segments == 0);  // the delay lasts
		w.now += 5min;
		CHECK(pass(repair, w).segments == 0);
		w.now += 5min;
		CHECK(pass(repair, w).segments == 1);
		// no version is written: the unit's new holder is announced, and the next pass goes by it
		CHECK(w.moved.at(gfs::test::peer(3)) == gfs::test::peer(9));
		CHECK(w.announces == 1);
		CHECK(w.files["a"].version == 1);
		CHECK(pass(repair, w).segments == 0);
	}
}

TEST_CASE("repair conformance: a whole file is never rewritten nor announced"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		gfs::StandardRepair repair(impl.make());
		gfs::test::RepairWorld w;
		w.add("a", {gfs::test::peer(1), gfs::test::peer(2), gfs::test::peer(3)});
		for (int i = 0; i < 3; ++i){
			CHECK(pass(repair, w).segments == 0);
			w.now += 1h;
		}
		CHECK(w.rewrites == 0);
		CHECK(w.announces == 0);
	}
}

TEST_CASE("repair conformance: a file a pass could not finish is tried again"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		gfs::StandardRepair repair(impl.make());
		gfs::test::RepairWorld w;
		w.add("a", {gfs::test::peer(1), gfs::test::peer(2), gfs::test::peer(3)});
		w.down[gfs::test::peer(3)] = w.now - 1h;
		w.failing = true;
		CHECK(pass(repair, w).errors.size() == 1);
		w.failing = false;
		CHECK(pass(repair, w).segments == 1);
		CHECK(w.announces == 1);
	}
}

TEST_CASE("repair conformance: a purge frees the units no kept version names"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		gfs::StandardRepair repair(impl.make());
		gfs::test::RepairWorld w;
		w.add("a", {gfs::test::peer(2), gfs::test::peer(3)});
		gfs::RepairInputs in = w.inputs();
		in.snapshotted = [](gfs::LayerId) { return gfs::Result<gfs::Snapshotted>(gfs::Snapshotted{}); };
		in.holders = []{
			gfs::Topology two;
			two.peers.resize(2);
			two.peers[0].id = gfs::test::peer(2);
			two.peers[1].id = gfs::test::peer(3);
			return two;
		};
		// each holder lists the file's unit, whose id is all zeros, and one no version names
		size_t removed = 0;
		in.call = [&](const gfs::Call &c){
			gfs::Bytes ids(c.type == gfs::FrameType::shard_list ? 2 * gfs::ID_SIZE : 0);
			removed += ids.empty() ? 1 : 0;
			if (!ids.empty()){
				ids.back() = std::byte{1};
			}
			return gfs::Result<gfs::Bytes>(ids);
		};
		const gfs::RepairReport purged = repair.purge(in, w.keepers, LAYER).value();
		CHECK(purged.files == 2);
		CHECK(purged.segments == 2);
		CHECK(removed == 2);
	}
}
