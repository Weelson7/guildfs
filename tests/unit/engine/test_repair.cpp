// repair by each segment's primary and purge (Architecture §13.5, §11.3), on an in-process network
// with a clock the test moves
#include <doctest/doctest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "chunking/gear/gear.hpp"
#include "cipher/plain/plain.hpp"
#include "codec/raw/raw.hpp"
#include "control/local_store/local_store.hpp"
#include "engine/standard/versions.hpp"
#include "fetch/static/static.hpp"
#include "liveness/swim/swim.hpp"
#include "placement/gcrush/gcrush.hpp"
#include "redundancy/replication/replication.hpp"
#include "repair/full/full.hpp"
#include "repair/standard/standard.hpp"
#include "routing/por/por.hpp"
#include "support/network.hpp"
#include "support/refusing.hpp"
#include "support/repair_services.hpp"
#include "support/whole.hpp"
#include "wire/bytes.hpp"
#include "write/chain/chain.hpp"

using gfs::test::text;
using namespace std::chrono_literals;

namespace{

constexpr gfs::LayerId LAYER{0};
// how long a purge keeps what a later version replaced: the retention and the clock skew allowed
constexpr uint64_t RETENTION_US = gfs::to_us(gfs::TOMBSTONE_RETENTION_ARCHIVE + gfs::CERTIFICATE_SKEW);

struct Clock{
	std::chrono::steady_clock::time_point now{std::chrono::hours(1)};
	gfs::MonoClock fn(){
		return [this] { return now; };
	}
};

std::vector<gfs::PeerId> ids(uint8_t n){
	std::vector<gfs::PeerId> out;
	for (uint8_t i = 1; i <= n; ++i){
		out.push_back(gfs::test::peer(i));
	}
	return out;
}

gfs::CallPeer calls(gfs::ITransport &transport){
	return [&transport](const gfs::Call &call) { return transport.call(call); };
}

// peer i refuses every call (it is down), or only calls from `from` (a broken link)
void cut(gfs::test::StoragePeer &p, std::optional<gfs::PeerId> from = std::nullopt){
	gfs::Node *node = p.node.get();
	p.transport->serve([node, from](const gfs::Credential &who, gfs::FrameType type, gfs::ByteView payload){
		if (!from || who.subject == *from){
			return gfs::Result<gfs::Bytes>(gfs::Error{"down"});
		}
		return node->handle(who, type, payload);
	});
}

// a record store that runs `before_get` before each get, to change what a caller reads next, or
// fails the get when it returns true
class Hooked final : public gfs::IControlPlaneBackend{
public:
	[[nodiscard]] gfs::Topology layout() const override { return store.layout(); }
	[[nodiscard]] gfs::Result<void> publish_layout(const gfs::Topology &next) override{
		return store.publish_layout(next);
	}
	[[nodiscard]] gfs::Result<gfs::Versioned> get(gfs::ByteView key) override{
		if (before_get && before_get(key)){
			return gfs::Error{"hooked: get"};
		}
		gfs::Result<gfs::Versioned> got = store.get(key);
		if (got.ok() && incomplete){
			got.value().complete = false;  // as a quorum store that reached too few replicas
		}
		return got;
	}
	[[nodiscard]] gfs::Result<void> put(gfs::ByteView key, gfs::ByteView value,
	                                    gfs::ByteView context) override{
		return store.put(key, value, context);
	}
	// a scan reads each record as a get would
	[[nodiscard]] gfs::Result<gfs::Scan> scan(const gfs::ScanFrom &from) override{
		gfs::Result<gfs::Scan> listed = store.scan(from);
		for (gfs::Scanned &at : listed.value().records){
			if (before_get && before_get(at.key)){
				return gfs::Error{"hooked: get"};
			}
			at.record.complete = !incomplete;
		}
		return listed;
	}

	std::function<bool(gfs::ByteView)> before_get;
	bool incomplete = false;
	gfs::LocalStore store;
};

// a guild of `n` storage peers with replication 3, a shared record store, and a repairer that runs
// as `self` and probes from the client endpoint
struct Guild{
	explicit Guild(uint8_t n) : net(n, gfs::GiB), redundancy(3){
		net.node_clock = [this] { return wall; };  // the holders' clock runs as the guild's
	}

	gfs::FileServices files(){
		const gfs::RedundancySpec spec{
			.kind = gfs::RedundancyKind::replication, .data_units = 3, .parity_units = 0};
		return {.io = {.chunker = &chunker,
		               .placement = &placement,
		               .router = &router,
		               .redundancy = nullptr,
		               .codec = &codec,
		               .cipher = &cipher,
		               .transport = &net.client,
		               .writer = &writer,
		               .fetch = &fetch},
		        .redundancy = {.spec_for = [spec](gfs::StorageClass) { return spec; },
		                       .scheme_for =
		                           [this, spec](const gfs::RedundancySpec &s){
									   return s == spec ? &redundancy : nullptr;
								   }},
		        .control = control_in_use,
		        .author = {.key = &author, .proof = {}},
		        .identity = &members,
		        .clock = [this] { return ++wall; }};
	}

	// stores `path` with its own name as its bytes, unless `bytes` says otherwise
	gfs::Manifest put(const std::string &path, gfs::StorageClass c, const std::string &bytes = ""){
		const gfs::Bytes data = text(bytes.empty() ? path : bytes);
		return gfs::put_file(files(), net.eligible,
		                     {.layer = LAYER,
		                      .path = path,
		                      .storage_class = c,
		                      .size = data.size(),
		                      .read = gfs::test::bytes_source(data)})
		    .value();
	}

	gfs::test::StoragePeer &peer(const gfs::PeerId &id){
		for (size_t i = 0; i < net.peers.size(); ++i){
			if (gfs::test::peer(static_cast<uint8_t>(i + 1)) == id){
				return net.peers[i];
			}
		}
		return net.peers.front();
	}

	gfs::test::Network net;
	gfs::GearChunker chunker;
	gfs::ChainWriter writer;
	gfs::StaticScheduler fetch;
	gfs::StandardRepair repair{std::make_unique<gfs::FullScan>()};
	gfs::Gcrush placement;
	gfs::Por router;
	gfs::ReplicationScheme redundancy;
	gfs::RawCodec codec;
	gfs::PlainCipher cipher;
	gfs::test::FlakyControl control;
	gfs::IControlPlaneBackend *control_in_use = &control;
	gfs::KeyPair author = gfs::test::keys(1);
	gfs::FlatAcl members{gfs::test::signers(1, 2, gfs::test::WRITE_AND_APPROVE)};
	uint64_t wall = gfs::wall_us();  // units are stored by the real clock (IStorageBackend)
	Clock clock;
};

}  // namespace

TEST_CASE("repair: the layout it repairs over has every dead member marked down"){
	gfs::test::Network net(4);
	Clock clock;
	gfs::Swim live(calls(net.client), gfs::test::peer(0), ids(4), clock.fn());
	cut(net.peers[1]);  // peer 2
	for (int i = 0; i < 4; ++i){
		live.round();
	}
	clock.now += gfs::DEAD_TIMEOUT;
	const gfs::Topology seen = gfs::without_dead(live, net.eligible);
	CHECK_FALSE(seen.peers[1].alive);
	CHECK(seen.peers[0].alive);
	gfs::Topology down = net.eligible;
	down.peers[0].alive = false;  // what the layout says down stays down
	CHECK_FALSE(gfs::without_dead(live, down).peers[0].alive);
}

TEST_CASE("repair: nothing before the class's delay, then the lost unit is rewritten elsewhere"){
	Guild g(5);
	const gfs::Manifest m = g.put("archive.txt", gfs::StorageClass::archive);
	const std::vector<gfs::PeerId> holders = m.segments[0].holders;
	REQUIRE(holders.size() == 3);
	cut(g.peer(holders[2]));
	gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	for (int i = 0; i < 5; ++i){
		live.round();
	}
	const gfs::FileServices files = g.files();
	gfs::test::RepairServices repair{.files = &files,
	                                 .liveness = &live,
	                                 .repair = &g.repair,
	                                 .self = holders[0],
	                                 .clock = g.clock.fn(),
	                                 .policy = {.archive_delay = 10min, .critical_delay = 1min}};
	g.clock.now += 9min;
	CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 0);
	repair.self = holders[1];  // not the primary: never repairs
	g.clock.now += 2min;
	CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 0);
	repair.self = holders[0];
	const gfs::RepairReport report = gfs::test::repair_layer(repair, g.net.eligible, LAYER).value();
	CHECK(report.files == 1);
	CHECK(report.segments == 1);
	// no version is written: the unit's new holder is announced, where the lost one is refused
	CHECK(gfs::file_history(files, LAYER, "archive.txt").value().size() == 1);
	const gfs::LiveHolder but_lost = [&](const gfs::UnitRef &, const gfs::PeerId &p, bool){
		return p != holders[2];
	};
	const std::vector<gfs::PeerId> now = gfs::placed(files, LAYER, m.segments[0], but_lost).value().holders;
	CHECK(std::ranges::find(now, holders[2]) == now.end());
	CHECK(now[0] == holders[0]);
	CHECK(now[1] == holders[1]);
	// the next pass goes by the announcement, and a read finds the copy once the other holders go
	CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 0);
	cut(g.peer(holders[0]));
	cut(g.peer(holders[1]));
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "archive.txt"}).value() == text("archive.txt"));
}

TEST_CASE("repair: a holder that fails its audit is replaced, at once; honest ones are not"){
	Guild g(5);
	const gfs::Manifest m = g.put("audited.txt", gfs::StorageClass::archive);
	const std::vector<gfs::PeerId> holders = m.segments[0].holders;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	const gfs::FileServices files = g.files();
	const gfs::test::RepairServices repair{
		.files = &files,
		.liveness = &live,
		.repair = &g.repair,
		.self = holders[0],
		.clock = g.clock.fn(),
		.policy = {.archive_delay = 10min, .critical_delay = 1min, .audit_odds = 1}};
	CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 0);
	// a holder that answers nothing, a ping included, is down rather than lying, though not yet
	// suspected: it waits out the delay
	gfs::test::StoragePeer &down = g.peer(holders[2]);
	down.transport->serve([](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		return gfs::Result<gfs::Bytes>(gfs::Error{"down"});
	});
	for (int pass = 0; pass < 20; ++pass){
		CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 0);
	}
	down.transport->serve(
		[node = down.node.get()](const gfs::Credential &who, gfs::FrameType type, gfs::ByteView payload){
			return node->handle(who, type, payload);
		});
	// the second holder answers every fetch with other bytes, the third is honest
	gfs::Node *node = g.peer(holders[1]).node.get();
	g.peer(holders[1])
		.transport->serve([node](const gfs::Credential &who, gfs::FrameType type, gfs::ByteView payload){
			gfs::Result<gfs::Bytes> out = node->handle(who, type, payload);
			if (type == gfs::FrameType::shard_get && out.ok() && !out.value().empty()){
				out.value()[0] ^= std::byte{1};
			}
			return out;
		});
	bool replaced = false;
	for (int pass = 0; pass < 40 && !replaced; ++pass){  // the holder asked is drawn at random
		replaced = gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 1;
	}
	REQUIRE(replaced);
	// its unit was stored on another peer, announced for whoever refuses the liar
	const gfs::LiveHolder but_liar = [&](const gfs::UnitRef &, const gfs::PeerId &p, bool){
		return p != holders[1];
	};
	const std::vector<gfs::PeerId> now = gfs::placed(files, LAYER, m.segments[0], but_liar).value().holders;
	CHECK(std::ranges::find(now, holders[1]) == now.end());
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "audited.txt"}).value() == text("audited.txt"));
}

TEST_CASE("repair: audits come at their odds, and a holder honest on its second try stays"){
	Guild g(5);
	const gfs::Manifest m = g.put("audited.txt", gfs::StorageClass::archive);
	const std::vector<gfs::PeerId> holders = m.segments[0].holders;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	const gfs::FileServices files = g.files();
	gfs::test::RepairServices repair{
		.files = &files,
		.liveness = &live,
		.repair = &g.repair,
		.self = holders[0],
		.clock = g.clock.fn(),
		.policy = {.archive_delay = 10min, .critical_delay = 1min, .audit_odds = 2}};
	// every other fetch from the second holder returns other bytes: one try fails, the next not
	int fetches = 0;
	gfs::Node *node = g.peer(holders[1]).node.get();
	g.peer(holders[1])
		.transport->serve([node, &fetches](const gfs::Credential &who, gfs::FrameType type,
	                                       gfs::ByteView payload){
			gfs::Result<gfs::Bytes> out = node->handle(who, type, payload);
			if (type == gfs::FrameType::shard_get && out.ok() && !out.value().empty() && fetches++ % 2 == 0){
				out.value()[0] ^= std::byte{1};
			}
			return out;
		});
	for (int pass = 0; pass < 20; ++pass){
		CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 0);
	}
	repair.policy.audit_odds = 1;
	for (int pass = 0; pass < 20; ++pass){
		CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 0);
	}
	CHECK(fetches > 0);
}

TEST_CASE("cache: a copy announced on another peer serves reads once every recorded holder fails"){
	Guild g(6);
	const gfs::Manifest m = g.put("popular.txt", gfs::StorageClass::archive);
	const std::vector<gfs::PeerId> &holders = m.segments[0].holders;
	gfs::PeerId near;
	for (uint8_t i = 1; i <= 6; ++i){
		near = std::ranges::find(holders, gfs::test::peer(i)) == holders.end() ? gfs::test::peer(i) : near;
	}
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::cache_file(files, LAYER, "popular.txt", near).value() == 1);
	REQUIRE(gfs::cache_file(files, LAYER, "popular.txt", near).ok());  // announced twice: one peer
	// no such peer to copy to, or a provider record that cannot be read: an error
	CHECK_FALSE(gfs::cache_file(files, LAYER, "popular.txt", gfs::test::peer(99)).ok());
	g.control.only = "holder/";
	g.control.fail_get = true;
	CHECK_FALSE(gfs::cache_file(files, LAYER, "popular.txt", near).ok());
	g.control.fail_get = false;
	g.control.only.clear();
	for (const gfs::PeerId &h : holders){
		cut(g.peer(h));
	}
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "popular.txt"}).value() == text("popular.txt"));
	// its provider record unreadable, the read has only the holders it knows, and fails
	g.control.only = "holder/";
	g.control.fail_get = true;
	CHECK_FALSE(gfs::test::get_file(files, {.layer = LAYER, .path = "popular.txt"}).ok());
	g.control.fail_get = false;
	g.control.only.clear();
	cut(g.peer(near));
	CHECK_FALSE(gfs::test::get_file(files, {.layer = LAYER, .path = "popular.txt"}).ok());
	CHECK_FALSE(gfs::cache_file(files, LAYER, "absent", near).ok());
	// with no holder left and the provider record unreadable, where the units are now cannot be
	// told: for a listing, for a restore, and for a repair, which cannot work on a codec it lacks
	const gfs::LiveHolder nobody = [](const gfs::UnitRef &, const gfs::PeerId &, bool) { return false; };
	g.control.only = "holder/";
	g.control.fail_get = true;
	CHECK_FALSE(gfs::placed(files, m, nobody).ok());
	g.control.fail_get = false;
	g.control.only.clear();
	REQUIRE(gfs::remove_file(files, LAYER, "popular.txt").ok());
	g.control.only = "holder/";
	g.control.fail_get = true;
	CHECK_FALSE(gfs::restore_file(files, LAYER, "popular.txt").ok());
	gfs::Manifest odd = m;
	odd.codec_id = 9;
	CHECK(gfs::repair_inputs(files, nullptr, near).segments(LAYER, odd).error().message.find("codec 9") !=
	      std::string::npos);
}

TEST_CASE("repair: a holder whose own unit is damaged rewrites the segment, primary or not"){
	Guild g(5);
	const gfs::Manifest m = g.put("photo.jpg", gfs::StorageClass::archive);
	const std::vector<gfs::PeerId> holders = m.segments[0].holders;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	const gfs::FileServices files = g.files();
	const gfs::UnitRef damaged{.layer = LAYER, .id = m.segments[0].unit_ids[2]};
	// damaged() answers for the asking peer's own copy: the third holder's is damaged
	gfs::PeerId self = holders[1];
	gfs::test::RepairServices repair{
		.files = &files,
		.liveness = &live,
		.repair = &g.repair,
		.self = self,
		.clock = g.clock.fn(),
		.policy = {},
		.damaged = [&](const gfs::UnitRef &r) { return self == holders[2] && r == damaged; }};
	CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 0);
	self = holders[2];
	repair.self = self;
	CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().segments == 1);
	// put back where it was: no holder changed, so nothing is announced and no version written
	CHECK(gfs::file_history(files, LAYER, "photo.jpg").value().size() == 1);
	CHECK(
		g.control.get(text("holder/0/" + gfs::to_hex(gfs::view(damaged.id.bytes)))).value().siblings.empty());
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "photo.jpg"}).value() == text("photo.jpg"));
}

TEST_CASE("repair: a last live unit is repaired at once; Default files and stale bases are not"){
	Guild g(5);
	// Archive waits a day (the default policy), unless a single holder is left
	const gfs::Manifest kept = g.put("kept.txt", gfs::StorageClass::archive);
	(void)g.put("swarm.txt", gfs::StorageClass::swarm);
	const std::vector<gfs::PeerId> holders = kept.segments[0].holders;
	cut(g.peer(holders[1]));
	cut(g.peer(holders[2]));
	gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	for (int i = 0; i < 5; ++i){
		live.round();
	}
	const gfs::FileServices files = g.files();
	const gfs::test::RepairServices repair{.files = &files,
	                                       .liveness = &live,
	                                       .repair = &g.repair,
	                                       .self = holders[0],
	                                       .clock = g.clock.fn(),
	                                       .policy = {}};
	const gfs::RepairReport report = gfs::test::repair_layer(repair, g.net.eligible, LAYER).value();
	CHECK(report.files == 1);  // the Default file is not looked at
	CHECK(report.segments == 1);
	// a successor of a version that is no longer current is refused
	(void)g.put("kept.txt", gfs::StorageClass::archive, "newer");
	CHECK(gfs::commit_successor(files, LAYER, kept, kept).error().message.find("no longer current") !=
	      std::string::npos);
}

TEST_CASE("repair: a segment with no live holder left is reported, not crashed on"){
	Guild g(4);
	const gfs::Manifest m = g.put("lost.txt", gfs::StorageClass::archive);
	for (const gfs::PeerId &h : m.segments[0].holders){
		if (h != m.segments[0].holders[0]){
			cut(g.peer(h));
		}
	}
	// the primary itself answers probes but has lost the unit
	gfs::test::StoragePeer &primary = g.peer(m.segments[0].holders[0]);
	primary.storage = std::make_unique<gfs::InMemoryStorage>(gfs::GiB);
	primary.node = std::make_unique<gfs::Node>(g.net.identity, *primary.storage);
	primary.transport->serve(
		[node = primary.node.get()](const gfs::Credential &who, gfs::FrameType type, gfs::ByteView p){
			return node->handle(who, type, p);
		});
	gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	for (int i = 0; i < 4; ++i){
		live.round();
	}
	const gfs::FileServices files = g.files();
	const gfs::test::RepairServices repair{.files = &files,
	                                       .liveness = &live,
	                                       .repair = &g.repair,
	                                       .self = m.segments[0].holders[0],
	                                       .clock = g.clock.fn(),
	                                       .policy = {}};
	const gfs::RepairReport report = gfs::test::repair_layer(repair, g.net.eligible, LAYER).value();
	REQUIRE(report.errors.size() == 1);
	CHECK(report.errors[0].find("repair lost.txt") != std::string::npos);
}

TEST_CASE("files: a deletion is restorable while its retention lasts, not after"){
	Guild g(4);
	(void)g.put("doc", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "doc").ok());
	CHECK_FALSE(gfs::test::get_file(files, {.layer = LAYER, .path = "doc"}).ok());
	const auto restored = gfs::restore_file(files, LAYER, "doc");
	REQUIRE(restored.ok());
	CHECK(restored.value().version == 3);
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "doc"}).value() == text("doc"));
	CHECK(gfs::restore_file(files, LAYER, "doc").error().message.find("is not deleted") != std::string::npos);
	CHECK(gfs::restore_file(files, LAYER, "never").error().message.find("no such file") != std::string::npos);
	REQUIRE(gfs::remove_file(files, LAYER, "doc").ok());
	g.wall += RETENTION_US;
	CHECK(gfs::restore_file(files, LAYER, "doc").error().message.find("retention ended") !=
	      std::string::npos);
}

TEST_CASE("purge: units of a deletion are freed after its retention, once, by the first keeper"){
	Guild g(4);
	const gfs::Manifest m = g.put("gone", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "gone").ok());
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	gfs::test::RepairServices purge{.files = &files,
	                                .liveness = &live,
	                                .repair = &g.repair,
	                                .self = gfs::test::peer(1),
	                                .clock = g.clock.fn(),
	                                .policy = {}};
	// retention lasts
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
	g.wall += RETENTION_US;
	purge.self = gfs::test::peer(2);  // not the first keeper: leaves it to peer 1
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().files == 0);
	purge.self = gfs::test::peer(1);
	const gfs::RepairReport freed = gfs::test::purge_layer(purge, g.net.eligible, LAYER).value();
	CHECK(freed.files == 4);  // every holder listed its units
	CHECK(freed.segments == 3);
	for (const gfs::PeerId &h : m.segments[0].holders){
		CHECK(g.peer(h).storage->free_bytes() == gfs::GiB);
	}
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);  // nothing is left
}

TEST_CASE("purge: a version replaced longer ago than its retention is freed, a Critical one never"){
	Guild g(5);
	for (uint8_t i = 0; i < 5; ++i){
		g.net.eligible.peers[i].domains[0] = i;
	}
	(void)g.put("log", gfs::StorageClass::archive, "monday");
	const gfs::SegmentRecord deed = g.put("vault", gfs::StorageClass::critical, "old deed").segments[0];
	const gfs::FileServices files = g.files();
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	g.wall += RETENTION_US;  // a single version, however old, stays
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
	(void)g.put("log", gfs::StorageClass::archive, "tuesday");
	(void)g.put("vault", gfs::StorageClass::critical, "new deed");
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);  // just replaced
	g.wall += gfs::to_us(gfs::TOMBSTONE_RETENTION_CRITICAL + gfs::CERTIFICATE_SKEW);
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 3);  // monday's
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "log"}).value() == text("tuesday"));
	for (size_t u = 0; u < deed.holders.size(); ++u){
		CHECK(g.peer(deed.holders[u]).storage->pieces({.layer = LAYER, .id = deed.unit_ids[u]}).ok());
	}
}

TEST_CASE("purge: a unit no version names is freed once older than the write window"){
	Guild g(4);
	const gfs::Manifest kept = g.put("kept", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	// what a put that failed, or the losing side of two repairs, leaves behind
	const gfs::Bytes orphan = text("stored, never committed");
	const gfs::UnitPieces pieces{.size = orphan.size(), .hashes = gfs::piece_hashes(orphan)};
	const gfs::UnitRef ref{.layer = LAYER, .id = gfs::unit_id(pieces.size, pieces.hashes)};
	gfs::IStorageBackend &holder = *g.net.peers[3].storage;
	const uint64_t before = holder.free_bytes();
	REQUIRE(holder.put(ref, orphan).ok());
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	// within the window a write in flight may be about to name it
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
	g.wall += gfs::to_us(gfs::PURGE_WRITE_WINDOW) + 1'000'000;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 1);
	CHECK(holder.free_bytes() == before);
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "kept"}).value() == text("kept"));
	CHECK(kept.segments.size() == 1);
}

TEST_CASE("purge: a deletion also waits its retention from when the keeper first saw it"){
	Guild g(4);
	(void)g.put("late", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "late").ok());
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	gfs::test::FlakyControl seen;
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {},
	                                      .seen = &seen};
	const uint64_t retention = RETENTION_US;
	// first seen only once its own timestamp says it is due, as a backdated one would be
	g.wall += retention;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
	const gfs::Bytes key = gfs::test::text("seen/0/late#2");
	REQUIRE(seen.get(key).value().siblings.size() == 1);
	// a note that does not decode, or that cannot be read, is taken as now: no earlier
	REQUIRE(seen.put(key, gfs::test::text("junk"), seen.get(key).value().context).ok());
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
	REQUIRE(seen.put(key, gfs::test::text("nine byte"), seen.get(key).value().context).ok());
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
	seen.fail_get = true;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
	seen.fail_get = false;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
	constexpr uint64_t SLACK_US = 1000;  // the clock ticks on every read
	g.wall += retention - SLACK_US;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
	g.wall += 2 * SLACK_US;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 3);
	// a note that cannot be kept stops the round: what the deletion replaced would never be freed
	REQUIRE(seen.put(key, gfs::test::text("junk"), seen.get(key).value().context).ok());
	seen.fail_put = true;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).error().message.find("flaky control: put") !=
	      std::string::npos);
}

TEST_CASE("repair: no live primary, a deletion, a peer the layout marks down, and failures"){
	Guild g(5);
	const gfs::Manifest orphan = g.put("orphan", gfs::StorageClass::archive);
	(void)g.put("deleted", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "deleted").ok());
	gfs::Manifest odd = g.put("odd", gfs::StorageClass::archive);
	odd.codec_id = 9;
	odd.version = 2;
	gfs::sign_manifest(odd, {.key = &g.author, .proof = {}});
	const gfs::Bytes context = g.control.get(text("head/0/odd")).value().context;
	REQUIRE(g.control.put(text("head/0/odd"), gfs::encode_manifest(odd), context).ok());
	for (const gfs::PeerId &h : orphan.segments[0].holders){
		cut(g.peer(h));
	}
	gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	for (int i = 0; i < 5; ++i){
		live.round();
	}
	gfs::Topology keepers = g.net.eligible;
	keepers.peers[0].alive = false;
	const gfs::test::RepairServices repair{.files = &files,
	                                       .liveness = &live,
	                                       .repair = &g.repair,
	                                       .self = orphan.segments[0].holders[0],
	                                       .clock = g.clock.fn(),
	                                       .policy = {}};
	const gfs::RepairReport report = gfs::test::repair_layer(repair, keepers, LAYER).value();
	CHECK(report.files == 2);  // orphan and odd; the deletion is not looked at
	CHECK(report.segments == 0);
	REQUIRE(report.errors.size() == 1);
	CHECK(report.errors[0].find("repair odd") != std::string::npos);
	g.control.fail_scan = true;
	CHECK(gfs::test::repair_layer(repair, keepers, LAYER).error().message == "flaky control: scan");
}

TEST_CASE("repair: rewritten segments whose new version cannot be committed are reported"){
	Guild g(5);
	const gfs::Manifest kept = g.put("kept.txt", gfs::StorageClass::archive);
	cut(g.peer(kept.segments[0].holders[1]));
	cut(g.peer(kept.segments[0].holders[2]));
	gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	for (int i = 0; i < 5; ++i){
		live.round();
	}
	const gfs::FileServices files = g.files();
	const gfs::test::RepairServices repair{.files = &files,
	                                       .liveness = &live,
	                                       .repair = &g.repair,
	                                       .self = kept.segments[0].holders[0],
	                                       .clock = g.clock.fn(),
	                                       .policy = {}};
	g.control.fail_put = true;
	const gfs::RepairReport report = gfs::test::repair_layer(repair, g.net.eligible, LAYER).value();
	CHECK(report.segments == 0);
	REQUIRE(report.errors.size() == 1);
	CHECK(report.errors[0].find("flaky control: put") != std::string::npos);
}

TEST_CASE("purge: a holder that is away keeps its unit; failures are reported and retried"){
	Guild g(4);
	const gfs::Manifest m = g.put("gone", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "gone").ok());
	g.wall += RETENTION_US;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	// units are shared, so a purge needs every path's whole history: without it, none is freed
	g.control.only = "version/";
	g.control.fail_scan = true;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).error().message.find("flaky control: scan") !=
	      std::string::npos);
	g.control.fail_scan = false;
	g.control.incomplete = true;
	g.control.only = "head/";
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).error().message.find("list every path") !=
	      std::string::npos);
	g.control.incomplete = false;
	gfs::test::StoragePeer &away = g.peer(m.segments[0].holders[0]);
	cut(away);
	gfs::RepairReport report = gfs::test::purge_layer(purge, g.net.eligible, LAYER).value();
	CHECK(report.errors.size() == 1);
	CHECK(report.segments == 2);
	CHECK(g.peer(m.segments[0].holders[1]).storage->free_bytes() == gfs::GiB);
	CHECK(away.storage->free_bytes() < gfs::GiB);
	away.transport->serve(
		[node = away.node.get()](const gfs::Credential &from, gfs::FrameType type, gfs::ByteView payload){
			return node->handle(from, type, payload);
		});
	report = gfs::test::purge_layer(purge, g.net.eligible, LAYER).value();
	CHECK(report.segments == 1);  // back, it lists its unit and frees it
	CHECK(report.errors.empty());
	g.control.only = "";
	g.control.fail_scan = true;
	CHECK_FALSE(gfs::test::purge_layer(purge, g.net.eligible, LAYER).ok());
	CHECK(gfs::test::purge_layer(purge, gfs::Topology{}, LAYER).value().files == 0);  // no keepers
}

TEST_CASE("repair: files closest to loss go first, then Critical before Archive"){
	Guild g(5);
	const auto record = [&](const std::string &path, gfs::StorageClass c, std::vector<gfs::PeerId> holders){
		gfs::Manifest m;
		m.path = path;
		m.version = 1;
		m.storage_class = c;
		m.redundancy = {.kind = gfs::RedundancyKind::replication, .data_units = 3, .parity_units = 0};
		m.segments.push_back({.plain_bytes = 1,
		                      .stored_bytes = 1,
		                      .plaintext_hash = {},
		                      .key = {},
		                      .unit_ids = std::vector<gfs::UnitId>(3),
		                      .holders = std::move(holders)});
		gfs::sign_manifest(m, {.key = &g.author, .proof = {}});
		REQUIRE(g.control.put(text("head/0/" + path), gfs::encode_manifest(m), {}).ok());
	};
	const auto p = [](uint8_t i) { return gfs::test::peer(i); };
	// no unit exists, so every repair fails, in the order it was tried
	record("a", gfs::StorageClass::critical, {p(1), p(4), p(2)});
	record("b", gfs::StorageClass::archive, {p(1), p(4), p(5)});
	record("c", gfs::StorageClass::critical, {p(1), p(5), p(4)});
	cut(g.peer(p(4)));
	cut(g.peer(p(5)));
	gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	for (int i = 0; i < 5; ++i){
		live.round();
	}
	const gfs::FileServices files = g.files();
	const gfs::test::RepairServices repair{.files = &files,
	                                       .liveness = &live,
	                                       .repair = &g.repair,
	                                       .self = p(1),
	                                       .clock = g.clock.fn(),
	                                       .policy = {.archive_delay = 0s, .critical_delay = 0s}};
	const gfs::RepairReport report = gfs::test::repair_layer(repair, g.net.eligible, LAYER).value();
	REQUIRE(report.errors.size() == 3);
	CHECK(report.errors[0].starts_with("repair c:"));
	CHECK(report.errors[1].starts_with("repair b:"));
	CHECK(report.errors[2].starts_with("repair a:"));
}

TEST_CASE("purge: a file put again in a lower class and deleted keeps its Critical units"){
	Guild g(5);
	for (uint8_t i = 0; i < 5; ++i){
		g.net.eligible.peers[i].domains[0] = i;  // Critical needs a region per unit
	}
	(void)g.put("vault", gfs::StorageClass::critical);
	(void)g.put("vault", gfs::StorageClass::archive, "vault, later");  // bytes of its own
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "vault").value().done);  // no approval needed
	g.wall += RETENTION_US;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	const gfs::RepairReport report = gfs::test::purge_layer(purge, g.net.eligible, LAYER).value();
	CHECK(report.segments == 3);  // the Archive version's units only
	// past the retention, a restore brings back the Critical version, whose units are kept
	const gfs::Manifest restored = gfs::restore_file(files, LAYER, "vault").value();
	CHECK(restored.storage_class == gfs::StorageClass::critical);
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "vault"}).value() == text("vault"));
}

TEST_CASE("purge: a unit another file still holds stays; one a holder kept is tried again"){
	Guild g(4);
	const gfs::Manifest a = g.put("a", gfs::StorageClass::archive, "the same bytes");
	(void)g.put("b", gfs::StorageClass::archive, "the same bytes");
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "a").ok());
	g.wall += RETENTION_US;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	const gfs::RepairReport kept = gfs::test::purge_layer(purge, g.net.eligible, LAYER).value();
	CHECK(kept.segments == 0);  // "b" still needs them
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "b"}).value() == text("the same bytes"));
	// once "b" goes too, a holder that answers nothing keeps its unit until it does
	REQUIRE(gfs::remove_file(files, LAYER, "b").ok());
	g.wall += RETENTION_US;
	gfs::test::StoragePeer &holder = g.peer(a.segments[0].holders[0]);
	holder.transport->serve([](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		return gfs::Result<gfs::Bytes>(gfs::Error{"unit was " + std::string(gfs::STORED_AGAIN)});
	});
	const gfs::RepairReport waiting = gfs::test::purge_layer(purge, g.net.eligible, LAYER).value();
	CHECK(waiting.files == 3);
	CHECK(waiting.segments == 2);
	REQUIRE(waiting.errors.size() == 1);
	CHECK(waiting.errors[0].find("stored again") != std::string::npos);
	holder.transport->serve(
		[node = holder.node.get()](const gfs::Credential &from, gfs::FrameType type, gfs::ByteView payload){
			return node->handle(from, type, payload);
		});
	const gfs::RepairReport done = gfs::test::purge_layer(purge, g.net.eligible, LAYER).value();
	CHECK(done.segments == 1);
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 0);
}

TEST_CASE("snapshots: restore their versions, and keep their units through a purge until dropped"){
	Guild g(4);
	(void)g.put("docs/a", gfs::StorageClass::archive, "first a");
	(void)g.put("docs/b", gfs::StorageClass::archive, "first b");
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::take_snapshot(files, LAYER, "docs/", "monday").value() == 2);
	CHECK(gfs::take_snapshot(files, LAYER, "docs/", "monday").error().message.find("exists") !=
	      std::string::npos);
	// a snapshot of nothing is refused, and its name stays free
	CHECK(gfs::take_snapshot(files, LAYER, "nothing-here/", "empty").error().message ==
	      "snapshot: no file under 'nothing-here/'");
	CHECK(gfs::list_snapshots(files, LAYER).value().size() == 1);
	(void)g.put("docs/a", gfs::StorageClass::archive, "second a");
	REQUIRE(gfs::remove_file(files, LAYER, "docs/b").ok());
	CHECK(gfs::restore_snapshot(files, LAYER, "monday").value() == 2);
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "docs/a"}).value() == text("first a"));
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "docs/b"}).value() == text("first b"));
	CHECK(gfs::restore_snapshot(files, LAYER, "monday").value() == 0);  // nothing moved since
	CHECK_FALSE(gfs::restore_snapshot(files, LAYER, "tuesday").ok());
	// deleted past its retention, a version the snapshot names keeps its units; dropped, it goes
	REQUIRE(gfs::remove_file(files, LAYER, "docs/b").ok());
	g.wall += RETENTION_US;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	// only "second a" goes, replaced by the restore and named by no snapshot
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 3);
	REQUIRE(gfs::drop_snapshot(files, LAYER, "monday").ok());
	CHECK_FALSE(gfs::restore_snapshot(files, LAYER, "monday").ok());
	REQUIRE(gfs::remove_file(files, LAYER, "docs/a").ok());
	g.wall += RETENTION_US;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments > 0);
	// a snapshot of a path with no current version, or one that does not decode, restores nothing
	gfs::Bytes ghost;
	gfs::Writer w(ghost);
	w.varint(1);
	w.blob(text("ghost"));
	w.varint(1);
	REQUIRE(g.control.put(text("snapshot/0/ghost"), ghost, {}).ok());
	CHECK(gfs::restore_snapshot(files, LAYER, "ghost").error().message.find("no current version") !=
	      std::string::npos);
	REQUIRE(g.control.put(text("snapshot/0/junk"), text("junk"), {}).ok());
	CHECK(gfs::restore_snapshot(files, LAYER, "junk").error().message.find("malformed") != std::string::npos);
	CHECK(gfs::snapshot_versions(files, LAYER).value().contains("ghost"));
	// snapshots read from too few keepers make no purge, and none can be taken without a listing
	Hooked hooked;
	REQUIRE(hooked.store.put(text("snapshot/0/s"), ghost, {}).ok());
	hooked.incomplete = true;
	g.control_in_use = &hooked;
	CHECK_FALSE(gfs::snapshot_versions(g.files(), LAYER).ok());
	g.control_in_use = &g.control;
	// the keepers could not list every snapshot: no purge
	g.control.fail_scan = true;
	CHECK_FALSE(gfs::test::purge_layer(purge, g.net.eligible, LAYER).ok());
	CHECK_FALSE(gfs::snapshot_versions(files, LAYER).ok());
	CHECK_FALSE(gfs::take_snapshot(files, LAYER, "", "tuesday").ok());
}

namespace{

// a snapshot record naming one version of one path
gfs::Bytes snapshot_of(const std::string &path, uint64_t version){
	gfs::Bytes out;
	gfs::Writer w(out);
	w.varint(1);
	w.blob(text(path));
	w.varint(version);
	return out;
}

}  // namespace

TEST_CASE("snapshots: each keeper failure is an error, and what names no file version is refused"){
	Guild g(4);
	(void)g.put("docs/a", gfs::StorageClass::archive);
	(void)g.put("docs/b", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "docs/b").ok());
	gfs::test::FlakyControl &c = g.control;
	const auto reset = [&c]{
		c.fail_get = c.fail_put = c.fail_scan = c.incomplete = false;
		c.only = "snapshot/";
	};
	reset();
	// a snapshot has a name with no slash, and one that was never taken is not dropped
	for (const char *name : {"", "a/b", "/"}){
		CHECK(gfs::take_snapshot(files, LAYER, "docs/", name).error().message ==
		      "snapshot: a name is not empty and holds no /");
	}
	CHECK(gfs::drop_snapshot(files, LAYER, "never").error().message ==
	      "drop snapshot never: it does not exist");
	// taking: the old record unreadable, read from too few keepers, or the new one not written
	c.fail_get = true;
	CHECK_FALSE(gfs::take_snapshot(files, LAYER, "docs/", "s").ok());
	reset();
	c.incomplete = true;
	CHECK(gfs::take_snapshot(files, LAYER, "docs/", "s").error().message.find("every path") !=
	      std::string::npos);
	reset();
	c.fail_put = true;
	CHECK_FALSE(gfs::take_snapshot(files, LAYER, "docs/", "s").ok());
	reset();
	c.only = "";
	c.incomplete = true;  // the paths listed from too few keepers
	CHECK_FALSE(gfs::take_snapshot(files, LAYER, "docs/", "s").ok());
	reset();
	// the snapshots listed from too few keepers, or not at all: no versions
	c.incomplete = true;
	CHECK(gfs::snapshot_versions(files, LAYER).error().message.find("too few") != std::string::npos);
	reset();
	c.fail_scan = true;
	CHECK(gfs::snapshot_versions(files, LAYER).error().message.find("flaky") != std::string::npos);
	CHECK(gfs::list_snapshots(files, LAYER).error().message.find("flaky") != std::string::npos);
	reset();
	// a deleted path is not in a snapshot
	REQUIRE(gfs::take_snapshot(files, LAYER, "docs/", "s").value() == 1);
	// restoring: unreadable, taken twice at once, or naming a version the path never had as a file
	c.fail_get = true;
	CHECK_FALSE(gfs::restore_snapshot(files, LAYER, "s").ok());
	CHECK_FALSE(gfs::drop_snapshot(files, LAYER, "s").ok());
	CHECK(gfs::snapshot_versions(files, LAYER).error().message.find("flaky control: get") !=
	      std::string::npos);
	reset();
	c.only = "snapshot/0/s";  // listed whole, but that one read from too few keepers
	c.incomplete = true;
	CHECK(gfs::snapshot_versions(files, LAYER).error().message.find("quorum") != std::string::npos);
	reset();
	REQUIRE(c.put(text("snapshot/0/twice"), snapshot_of("docs/a", 1), {}).ok());
	REQUIRE(c.put(text("snapshot/0/twice"), snapshot_of("docs/a", 1), {}).ok());
	CHECK(gfs::restore_snapshot(files, LAYER, "twice").error().message.find("twice") != std::string::npos);
	const auto history = gfs::file_history(files, LAYER, "docs/b").value();
	const auto tombstone = std::ranges::find(history, gfs::ManifestKind::tombstone, &gfs::Manifest::kind);
	REQUIRE(tombstone != history.end());
	REQUIRE(c.put(text("snapshot/0/gone"), snapshot_of("docs/b", tombstone->version), {}).ok());
	CHECK(gfs::restore_snapshot(files, LAYER, "gone").error().message.find("not in its history") !=
	      std::string::npos);
	REQUIRE(c.put(text("snapshot/0/never"), snapshot_of("docs/a", 99), {}).ok());
	CHECK(gfs::restore_snapshot(files, LAYER, "never").error().message.find("not in its history") !=
	      std::string::npos);
	// the path's records unreadable, or the restored version not committed
	(void)g.put("docs/a", gfs::StorageClass::archive, "second a");
	REQUIRE(c.put(text("snapshot/0/first"), snapshot_of("docs/a", 1), {}).ok());
	c.only = "";
	c.fail_scan = true;
	CHECK_FALSE(gfs::restore_snapshot(files, LAYER, "first").ok());
	c.fail_scan = false;
	c.fail_put = true;
	CHECK_FALSE(gfs::restore_snapshot(files, LAYER, "first").ok());
	reset();
	// one snapshot read from too few keepers, among those listed: no versions
	c.incomplete = true;
	c.only = "snapshot/0/first";
	CHECK_FALSE(gfs::snapshot_versions(files, LAYER).ok());
	reset();
	CHECK(gfs::restore_snapshot(files, LAYER, "first").value() == 1);
	// snapshots that cannot be listed: no purge, as it could free what one keeps
	g.wall += RETENTION_US;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	c.fail_scan = true;
	CHECK_FALSE(gfs::test::purge_layer(purge, g.net.eligible, LAYER).ok());
	// a path read from too few keepers could have versions the purge does not see
	reset();
	c.only = "head/0/docs/a";
	c.incomplete = true;
	CHECK_FALSE(gfs::test::purge_layer(purge, g.net.eligible, LAYER).ok());
}

TEST_CASE("purge: a deletion restored while the purge reads keeps its units"){
	Guild g(4);
	Hooked hooked;
	g.control_in_use = &hooked;
	(void)g.put("doc", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "doc").ok());
	g.wall += RETENTION_US;
	// the listing reads the head, the restore lands before the purge reads the history
	bool restored = false;
	hooked.before_get = [&](gfs::ByteView key){
		if (gfs::history_key(key) && !restored){
			restored = true;
			const uint64_t now = g.wall;
			g.wall -= RETENTION_US;  // by the restorer's clock, still within the retention
			REQUIRE(gfs::restore_file(files, LAYER, "doc").ok());
			g.wall = now;
		}
		return false;
	};
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	const gfs::RepairReport report = gfs::test::purge_layer(purge, g.net.eligible, LAYER).value();
	CHECK(restored);
	CHECK(report.errors.empty());
	CHECK(report.segments == 0);
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "doc"}).value() == text("doc"));
}

TEST_CASE("purge: an approved Critical deletion frees the Critical units"){
	Guild g(5);
	for (uint8_t i = 0; i < 5; ++i){
		g.net.eligible.peers[i].domains[0] = i;
	}
	(void)g.put("vault", gfs::StorageClass::critical);
	for (uint8_t approver = 1; approver <= 2; ++approver){
		g.author = gfs::test::keys(approver);
		REQUIRE(gfs::remove_file(g.files(), LAYER, "vault").ok());
	}
	const gfs::FileServices files = g.files();
	g.wall += gfs::to_us(gfs::TOMBSTONE_RETENTION_CRITICAL + gfs::CERTIFICATE_SKEW);
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 3);
	CHECK(gfs::restore_file(files, LAYER, "vault").error().message.find("retention ended") !=
	      std::string::npos);
}

TEST_CASE("repair, purge: a head of untrusted records is left alone, and read from the history"){
	Guild g(4);
	(void)g.put("doc", gfs::StorageClass::archive);
	(void)g.put("gone", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "gone").ok());
	// a member the guild does not know writes over both heads, reads fall back to the history
	const gfs::KeyPair stranger = gfs::test::keys(9);
	for (const std::string path : {"doc", "gone"}){
		gfs::Manifest m = gfs::list_files(files, LAYER, path).value().files[0].current;
		m.version += 1;
		gfs::sign_manifest(m, {.key = &stranger, .proof = {}});
		const gfs::Bytes context = g.control.get(text("head/0/" + path)).value().context;
		REQUIRE(g.control.put(text("head/0/" + path), gfs::encode_manifest(m), context).ok());
	}
	g.wall += RETENTION_US;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	const gfs::test::RepairServices repair{.files = &files,
	                                       .liveness = &live,
	                                       .repair = &g.repair,
	                                       .self = gfs::test::peer(1),
	                                       .clock = g.clock.fn(),
	                                       .policy = {}};
	// the deletion read from the history may since have been undone: its units are kept
	CHECK(gfs::test::purge_layer(repair, g.net.eligible, LAYER).value().segments == 0);
	// a repair writes no version: the path is read from its history until a writer writes it again
	CHECK(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().errors.empty());
	const gfs::Listing doc = gfs::list_files(files, LAYER, "doc").value().files[0];
	CHECK(doc.fell_back);
	CHECK(doc.current.version == 1);
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "doc"}).value() == text("doc"));
	CHECK(g.put("doc", gfs::StorageClass::archive, "again").version == 2);  // the untrusted 2 makes no gap
	CHECK_FALSE(gfs::list_files(files, LAYER, "doc").value().files[0].fell_back);
}

TEST_CASE("repair: a deletion that is not Critical over a Critical file does not count"){
	Guild g(5);
	for (uint8_t i = 0; i < 5; ++i){
		g.net.eligible.peers[i].domains[0] = i;
	}
	const gfs::Manifest vault = g.put("vault", gfs::StorageClass::critical);
	// a writer stores an Archive tombstone straight over it, which needed no approval
	gfs::Manifest t;
	t.kind = gfs::ManifestKind::tombstone;
	t.path = "vault";
	t.version = 2;
	t.storage_class = gfs::StorageClass::archive;
	t.retention_s = std::chrono::seconds(gfs::TOMBSTONE_RETENTION_ARCHIVE).count();
	t.timestamp_us = g.wall;
	gfs::sign_manifest(t, {.key = &g.author, .proof = {}});
	const gfs::Bytes context = g.control.get(text("head/0/vault")).value().context;
	REQUIRE(g.control.put(text("head/0/vault"), gfs::encode_manifest(t), context).ok());
	const gfs::FileServices files = g.files();
	CHECK(gfs::test::get_file(files, {.layer = LAYER, .path = "vault"}).value() == text("vault"));
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(5), g.clock.fn());
	const gfs::test::RepairServices repair{.files = &files,
	                                       .liveness = &live,
	                                       .repair = &g.repair,
	                                       .self = gfs::test::peer(1),
	                                       .clock = g.clock.fn(),
	                                       .policy = {}};
	// every read falls back to the Critical version below the deletion; a repair writes no version
	REQUIRE(gfs::test::repair_layer(repair, g.net.eligible, LAYER).value().errors.empty());
	const gfs::Listing now = gfs::list_files(files, LAYER, "vault").value().files[0];
	CHECK(now.fell_back);
	CHECK(now.current.storage_class == gfs::StorageClass::critical);
	CHECK(now.current.segments[0].unit_ids == vault.segments[0].unit_ids);
}

TEST_CASE("repair, purge: a pass asked to stop ends before its next file"){
	Guild g(4);
	(void)g.put("doc", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "doc").ok());
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	const gfs::test::RepairServices stopped{.files = &files,
	                                        .liveness = &live,
	                                        .repair = &g.repair,
	                                        .self = gfs::test::peer(1),
	                                        .clock = g.clock.fn(),
	                                        .policy = {},
	                                        .stopped = [] { return true; }};
	(void)g.put("other", gfs::StorageClass::archive);
	CHECK(gfs::test::repair_layer(stopped, g.net.eligible, LAYER).value().files == 0);
	g.wall += RETENTION_US;
	CHECK(gfs::test::purge_layer(stopped, g.net.eligible, LAYER).value().files == 0);
	// asked to stop once the first deletion due is read: nothing is freed
	int asked = 0;
	gfs::test::RepairServices late = stopped;
	late.stopped = [&asked] { return ++asked > 1; };
	CHECK(gfs::test::purge_layer(late, g.net.eligible, LAYER).value().files == 0);
}

TEST_CASE("purge: a path read from fewer keepers than a quorum stops the round"){
	Guild g(4);
	Hooked hooked;
	g.control_in_use = &hooked;
	(void)g.put("doc", gfs::StorageClass::archive);
	const gfs::FileServices files = g.files();
	REQUIRE(gfs::remove_file(files, LAYER, "doc").ok());
	g.wall += RETENTION_US;
	const gfs::Swim live(calls(g.net.client), gfs::test::peer(0), ids(4), g.clock.fn());
	const gfs::test::RepairServices purge{.files = &files,
	                                      .liveness = &live,
	                                      .repair = &g.repair,
	                                      .self = gfs::test::peer(1),
	                                      .clock = g.clock.fn(),
	                                      .policy = {}};
	hooked.incomplete = true;  // a restore may sit on the keepers it could not reach
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).error().message.find("too few keepers") !=
	      std::string::npos);
	hooked.incomplete = false;
	CHECK(gfs::test::purge_layer(purge, g.net.eligible, LAYER).value().segments == 3);
}
