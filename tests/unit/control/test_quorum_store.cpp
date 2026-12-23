// QuorumStore and its records beyond the conformance suite: dotted version vectors, concurrent
// writers under every delivery the harness generates, partitions, read repair and refusals
// Roadmap P4 exit gates: the cases named "quorum store: concurrent*" and "quorum store: a
// partition*"
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "control/local_store/local_store.hpp"
#include "control/quorum_store/records.hpp"
#include "control/quorum_store/replica.hpp"
#include "identity/flat_acl/flat_acl.hpp"
#include "support/fixtures.hpp"
#include "support/quorum.hpp"
#include "support/refusing.hpp"
#include "wire/bytes.hpp"

using gfs::test::text;

namespace{

const gfs::Bytes KEY = text("head/0/report.pdf");

// a sibling signed by keys(writer), stored under `key`
gfs::Sibling sibling(uint8_t writer, uint64_t counter, const gfs::VersionVector &past,
                     const std::string &value){
	const gfs::KeyPair signer = gfs::test::keys(writer);
	gfs::Sibling s{.dot = {.writer = gfs::writer_id(signer.public_key, {}), .counter = counter},
	               .past = past,
	               .value = text(value),
	               .signer = {},
	               .salt = {},
	               .signature = {}};
	gfs::sign_sibling(KEY, signer, s);
	return s;
}

// `s`, signed again by keys(writer) to be stored under `key`
gfs::Sibling under(const gfs::Bytes &key, uint8_t writer, gfs::Sibling s){
	s.signer = {};
	s.salt = {};
	s.signature = {};
	gfs::sign_sibling(key, gfs::test::keys(writer), s);
	return s;
}

gfs::Bytes put_payload(const gfs::Record &record){
	gfs::Bytes out;
	gfs::Writer w(out);
	w.blob(KEY);
	w.fixed(gfs::encode_record(record));
	return out;
}

std::vector<gfs::Bytes> values(const gfs::Versioned &v) { return v.siblings; }

// a version vector of `count` writers, none of them a test::peer
gfs::VersionVector wide(size_t count, uint8_t tag){
	gfs::VersionVector out;
	for (size_t i = 0; i < count; ++i){
		gfs::PeerId id;
		id.bytes[1] = tag;
		id.bytes[2] = static_cast<uint8_t>(i);
		id.bytes[3] = static_cast<uint8_t>(i >> 8U);
		REQUIRE(out.raise(id, 1).ok());
	}
	return out;
}

// MAX_RECORD_SIBLINGS concurrent siblings of one writer
gfs::Record full_record(){
	gfs::Record full;
	for (uint64_t i = 1; i <= gfs::MAX_RECORD_SIBLINGS; ++i){
		REQUIRE(gfs::apply(full, sibling(1, i, {}, "v")).ok());
	}
	return full;
}

}  // namespace

TEST_CASE("quorum store records: obsolete and duplicate siblings are dropped, in any order"){
	const gfs::Sibling base = sibling(1, 1, {}, "base");
	gfs::Record one;
	REQUIRE(gfs::apply(one, base).ok());
	const gfs::VersionVector seen = gfs::context_of(one).value();
	const gfs::Sibling a = sibling(2, 1, seen, "a");
	const gfs::Sibling b = sibling(3, 1, seen, "b");
	gfs::Record forward = one;
	gfs::Record backward;
	for (const gfs::Sibling &s : {a, b}){
		REQUIRE(gfs::apply(forward, s).ok());
	}
	for (const gfs::Sibling &s : {b, a, base, a}){  // late base, duplicate a
		REQUIRE(gfs::apply(backward, s).ok());
	}
	CHECK(gfs::encode_record(forward) == gfs::encode_record(backward));
	REQUIRE(forward.size() == 2);
	const gfs::Sibling merged = sibling(2, 2, gfs::context_of(forward).value(), "merged");
	REQUIRE(gfs::apply(forward, merged).ok());
	CHECK(forward.size() == 1);
	CHECK(gfs::decode_record(gfs::encode_record(forward)).value()[0].value == text("merged"));
}

TEST_CASE("quorum store records: malformed or oversized records are refused"){
	gfs::Record full = full_record();
	CHECK(gfs::apply(full, sibling(2, 1, {}, "one too many")).error().message.find("already holds") !=
	      std::string::npos);
	gfs::Bytes too_many;
	gfs::Writer(too_many).varint(gfs::MAX_RECORD_SIBLINGS + 1);
	CHECK_FALSE(gfs::decode_record(too_many).ok());
	gfs::Bytes cut;
	gfs::Writer(cut).varint(2);  // two siblings promised, none there
	CHECK_FALSE(gfs::decode_record(cut).ok());
	gfs::Record pair{sibling(1, 1, {}, "x"), sibling(2, 1, {}, "y")};
	std::ranges::sort(pair, {}, &gfs::Sibling::dot);
	gfs::Bytes reversed = gfs::encode_record(gfs::Record{pair[1], pair[0]});
	CHECK_FALSE(gfs::decode_record(reversed).ok());  // not in dot order
	CHECK_FALSE(gfs::decode_record(gfs::encode_record({sibling(1, 0, {}, "x")})).ok());
	gfs::Bytes bad_past;
	gfs::Writer w(bad_past);
	w.varint(1);
	const gfs::PeerId one = gfs::test::peer(1);
	w.fixed(std::as_bytes(std::span(one.bytes)));
	w.varint(1);
	w.blob(text("not a vector"));
	w.blob(text("x"));
	CHECK_FALSE(gfs::decode_record(bad_past).ok());
	CHECK_FALSE(gfs::decode_record(text("\x01")).ok());
	CHECK_FALSE(gfs::decode_scan(text("\x01\x02\x01")).ok());
	const gfs::ScanAnswer two{.more = true, .records = {{text("a"), text("ra")}, {text("b"), text("rb")}}};
	const gfs::ScanAnswer read = gfs::decode_scan(gfs::encode_scan(two)).value();
	CHECK(read.more);
	CHECK(read.records == two.records);
}

TEST_CASE("quorum store records: the siblings of one writer go in counter order, each once"){
	const gfs::Sibling first = sibling(1, 1, {}, "first");
	const gfs::Sibling second = sibling(1, 2, {}, "second");
	gfs::Record record;
	REQUIRE(gfs::apply(record, second).ok());
	REQUIRE(gfs::apply(record, first).ok());  // neither past covers the other
	REQUIRE(record.size() == 2);
	CHECK(record[0].dot.counter == 1);
	CHECK(gfs::decode_record(gfs::encode_record(record)).value().size() == 2);
	CHECK_FALSE(gfs::decode_record(gfs::encode_record({second, first})).ok());
	CHECK_FALSE(gfs::decode_record(gfs::encode_record({first, first})).ok());
}

TEST_CASE("quorum store records: a context wider than a version vector holds is refused"){
	const gfs::Record crowded{sibling(1, 1, wide(gfs::MAX_VECTOR_ENTRIES, 1), "x")};
	CHECK(gfs::context_of(crowded).error().message.find("cannot join") != std::string::npos);
	const gfs::Record split{sibling(1, 1, wide(200, 1), "x"), sibling(2, 1, wide(200, 2), "y")};
	CHECK_FALSE(gfs::context_of(split).ok());
}

TEST_CASE("quorum store: concurrent writers never lose an acknowledged write"){
	// writers A and B both read the base record and write
	// each write is acknowledged by a quorum (two or three keepers) and reaches each keeper in either
	// order; every read quorum then sees both writes as siblings
	const std::vector<uint8_t> reach{0b011, 0b101, 0b110, 0b111};  // keepers each write reached
	for (const uint8_t a_reach : reach){
		for (const uint8_t b_reach : reach){
			for (uint8_t b_first = 0; b_first < 8; ++b_first){  // per keeper: does B arrive first?
				CAPTURE(a_reach);
				CAPTURE(b_reach);
				CAPTURE(b_first);
				gfs::test::QuorumKeepers g(3);
				auto writer = g.writer(gfs::test::FIRST_WRITER);
				REQUIRE(writer->put(KEY, text("base"), {}).ok());
				const gfs::Bytes seen = writer->get(KEY).value().context;
				const gfs::VersionVector past = gfs::VersionVector::decode(seen).value();
				const gfs::Sibling a = sibling(2, 1, past, "a");
				const gfs::Sibling b = sibling(3, 1, past, "b");
				const gfs::Credential from{.subject = gfs::test::keys(gfs::test::FIRST_WRITER).public_key,
				                           .proof = {}};
				for (size_t k = 0; k < 3; ++k){
					std::vector<gfs::Sibling> order;
					if ((b_first >> k & 1U) == 0){
						order = {a, b};
					} else{
						order = {b, a};
					}
					for (const gfs::Sibling &s : order){
						const bool reached = ((s.value == a.value ? a_reach : b_reach) >> k & 1U) != 0;
						if (reached){
							REQUIRE(g.keepers[k]
							            ->replica->handle(from, gfs::FrameType::record_put, put_payload({s}))
							            .ok());
						}
					}
				}
				for (size_t down = 0; down < 3; ++down){  // every read quorum
					g.keepers[down]->down = true;
					const auto read = g.writer(gfs::test::FIRST_WRITER + 1)->get(KEY);
					REQUIRE(read.ok());
					CHECK(values(read.value()) == std::vector<gfs::Bytes>{text("a"), text("b")});
					g.keepers[down]->down = false;
				}
			}
		}
	}
}

TEST_CASE(
	"quorum store: a partition without a quorum fails writes, reads only what it can reach, and a "
	"read heals replicas"){
	gfs::test::QuorumKeepers g(3);
	auto writer = g.writer(gfs::test::FIRST_WRITER);
	REQUIRE(writer->put(KEY, text("base"), {}).ok());
	const gfs::Bytes context = writer->get(KEY).value().context;
	// the writer's side holds one keeper of three: no quorum
	g.keepers[1]->down = true;
	g.keepers[2]->down = true;
	const auto refused = writer->put(KEY, text("lonely"), context);
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("1 of 2 keepers needed answered") != std::string::npos);
	// a read on that side still answers, from the one keeper it reaches, and says it may be stale
	const auto lonely = writer->get(KEY);
	REQUIRE(lonely.ok());
	CHECK_FALSE(lonely.value().complete);
	g.keepers[0]->down = true;
	CHECK(writer->get(KEY).error().message.find("0 of 2 keepers needed answered") != std::string::npos);
	g.keepers[0]->down = false;
	// healed: the record reads whole (the refused write may surface, as in Dynamo: it was stored where
	// it could be, never acknowledged), and the read writes it back to every keeper
	g.keepers[1]->down = false;
	g.keepers[2]->down = false;
	const auto healed = writer->get(KEY);
	REQUIRE(healed.ok());
	CHECK(healed.value().complete);
	REQUIRE(healed.value().siblings.size() == 1);
	CHECK((healed.value().siblings[0] == text("base") || healed.value().siblings[0] == text("lonely")));
	const gfs::Bytes whole = gfs::encode_record(g.keepers[0]->held(KEY));
	for (const auto &k : g.keepers){
		CHECK(gfs::encode_record(k->held(KEY)) == whole);
	}
	REQUIRE(writer->put(KEY, text("resolved"), healed.value().context).ok());
	CHECK(values(writer->get(KEY).value()) == std::vector<gfs::Bytes>{text("resolved")});
}

TEST_CASE("quorum store: a keeper that missed a write is repaired by the next read"){
	gfs::test::QuorumKeepers g(5);
	auto writer = g.writer(gfs::test::FIRST_WRITER);
	REQUIRE(writer->put(KEY, text("v1"), {}).ok());
	for (const auto &k : g.keepers){
		if (!k->held(KEY).empty()){
			k->down = true;  // one replica of three misses v2
			break;
		}
	}
	REQUIRE(writer->put(KEY, text("v2"), writer->get(KEY).value().context).ok());
	for (const auto &k : g.keepers){
		k->down = false;
	}
	REQUIRE(writer->get(KEY).value().siblings == std::vector<gfs::Bytes>{text("v2")});
	size_t holding = 0;
	for (const auto &k : g.keepers){
		const gfs::Record r = k->held(KEY);
		holding += r.empty() ? 0 : 1;
		CHECK((r.empty() || (r.size() == 1 && r[0].value == text("v2"))));
	}
	CHECK(holding == gfs::METADATA_REPLICAS);
}

TEST_CASE("quorum store: the layout epoch only goes up"){
	gfs::test::QuorumKeepers g(3);
	auto store = g.writer(gfs::test::FIRST_WRITER);
	gfs::Topology next = gfs::test::topology(3, gfs::MiB);
	next.epoch = store->layout().epoch + 1;
	REQUIRE(store->publish_layout(next).ok());
	CHECK(store->layout().epoch == next.epoch);
	CHECK_FALSE(store->publish_layout(next).ok());
	next.epoch -= 1;
	CHECK_FALSE(store->publish_layout(next).ok());
}

TEST_CASE("quorum store: during a layout change reads merge both layouts and a put needs a quorum in each"){
	gfs::test::QuorumKeepers g(6);
	gfs::Topology next = g.layout_;
	next.peers.erase(next.peers.begin(), next.peers.begin() + 3);  // keepers 4 to 6
	next.epoch = g.layout_.epoch + 1;
	g.layout_.peers.resize(3);                            // keepers 1 to 3
	auto before = g.writer(gfs::test::FIRST_WRITER);      // a member on the layout before
	auto moving = g.writer(gfs::test::FIRST_WRITER + 1);  // one that saw the next sealed
	REQUIRE(before->put(text("head/0/old"), text("v1"), {}).ok());
	REQUIRE(moving->publish_layout(next).ok());
	// it reads what the layout before holds, and the read puts the record on the next one's keepers
	CHECK(moving->get(text("head/0/old")).value().siblings == std::vector<gfs::Bytes>{text("v1")});
	for (size_t k = 3; k < 6; ++k){
		CHECK(g.keepers[k]->held(text("head/0/old")).size() == 1);
	}
	// its put goes to both, so a member on either layout reads it
	REQUIRE(moving->put(text("head/0/new"), text("v2"), {}).ok());
	CHECK(before->get(text("head/0/new")).value().siblings == std::vector<gfs::Bytes>{text("v2")});
	g.layout_ = next;
	auto after = g.writer(gfs::test::FIRST_WRITER + 2);  // a member restarted on the next
	CHECK(after->get(text("head/0/new")).value().siblings == std::vector<gfs::Bytes>{text("v2")});
	CHECK(after->get(text("head/0/old")).value().complete);
	// a scan moves what no read has moved yet
	REQUIRE(before->put(text("head/0/late"), text("v3"), {}).ok());
	CHECK(after->get(text("head/0/late")).value().siblings.empty());
	CHECK(moving->scan({}).value().records.size() == 3);
	CHECK(after->get(text("head/0/late")).value().siblings == std::vector<gfs::Bytes>{text("v3")});
	// short of a quorum in either layout, the put fails
	for (const size_t first : {size_t{0}, size_t{3}}){
		g.keepers[first]->down = g.keepers[first + 1]->down = true;
		CHECK_FALSE(moving->put(text("head/0/short"), text("v4"), {}).ok());
		g.keepers[first]->down = g.keepers[first + 1]->down = false;
	}
	CHECK(moving->put(text("head/0/short"), text("v4"), {}).ok());
}

TEST_CASE("quorum store: a scan reads what the keepers that answer hold; none answering fails"){
	gfs::test::QuorumKeepers g(4);
	auto writer = g.writer(gfs::test::FIRST_WRITER);
	for (const char *key : {"head/0/a", "head/0/b", "head/0/c"}){
		REQUIRE(writer->put(text(key), text(key), {}).ok());
	}
	const gfs::Bytes prefix = text("head/0/");
	const auto scan = [&] { return writer->scan({.prefix = prefix}); };
	const gfs::Scan whole = scan().value();
	REQUIRE(whole.records.size() == 3);
	CHECK(whole.records[1].key == text("head/0/b"));
	CHECK(whole.records[1].record.siblings == std::vector<gfs::Bytes>{text("head/0/b")});
	CHECK(whole.records[1].record.context == writer->get(text("head/0/b")).value().context);
	CHECK(whole.records[1].record.complete);
	g.keepers[0]->down = true;
	CHECK(scan().value().records.size() == 3);
	g.keepers[1]->down = true;
	// every key is on a quorum of 3 of 4, so two keepers list them all; each record is read from 2
	CHECK(scan().value().records.size() == 3);
	CHECK(scan().value().complete);
	CHECK_FALSE(scan().value().records[0].record.complete);
	g.keepers[2]->down = true;
	CHECK_FALSE(scan().value().complete);
	for (const auto &k : g.keepers){
		k->down = true;
	}
	CHECK(scan().error().message.find("scan") != std::string::npos);
}

TEST_CASE("quorum store: a scan reads page after page, and brings a replica that missed a put up to date"){
	gfs::test::QuorumKeepers g(3);
	auto writer = g.writer(gfs::test::FIRST_WRITER);
	// records of 1 MiB: a keeper answers about SCAN_BYTES of them at a time
	constexpr size_t RECORDS = 10;
	const gfs::Bytes value(gfs::MiB, std::byte{7});
	// the third keeper misses the first half: its lists then end at other keys than the others'
	for (size_t i = 0; i < RECORDS; ++i){
		g.keepers[2]->down = i < RECORDS / 2;
		REQUIRE(writer->put(text("head/0/" + std::to_string(i)), value, {}).ok());
	}
	CHECK(g.keepers[2]->held(text("head/0/3")).empty());
	const gfs::Bytes prefix = text("head/0/");
	const gfs::Scan all = writer->scan({.prefix = prefix}).value();
	REQUIRE(all.records.size() == RECORDS);
	CHECK(all.complete);
	CHECK_FALSE(all.more);
	for (size_t i = 0; i + 1 < RECORDS; ++i){
		CHECK(all.records[i].key < all.records[i + 1].key);
		CHECK(all.records[i].record.siblings == std::vector<gfs::Bytes>{value});
	}
	CHECK(g.keepers[2]->held(text("head/0/3")).size() == 1);  // read repair
	// a budget stops the scan between rounds, and it goes on from the last key
	const gfs::Scan some = writer->scan({.prefix = prefix, .after = {}, .budget = 1}).value();
	REQUIRE(some.more);
	REQUIRE(some.records.size() < RECORDS);
	const gfs::Bytes after = some.records.back().key;
	const gfs::Scan rest = writer->scan({.prefix = prefix, .after = after}).value();
	CHECK(some.records.size() + rest.records.size() == RECORDS);
	// a key whose replicas cannot be placed is missing from the list, which says so
	gfs::InProcessTransport transport(
		g.hub_, {.subject = gfs::test::keys(gfs::test::FIRST_WRITER + 3).public_key, .proof = {}});
	gfs::QuorumServices unplaced = gfs::test::services_over(transport, g.placement_);
	unplaced.place = [](const gfs::Topology &, const gfs::UnitId &, uint32_t){
		return gfs::Result<std::vector<gfs::PeerId>>(gfs::Error{"no placement"});
	};
	const gfs::Scan lost = gfs::QuorumStore(std::move(unplaced), g.layout_).scan({.prefix = prefix}).value();
	CHECK(lost.records.empty());
	CHECK_FALSE(lost.complete);
}

TEST_CASE("quorum store: refusals: no keepers, a failing counter, strangers and bad payloads"){
	gfs::test::QuorumKeepers none(0);
	CHECK_FALSE(none.writer(gfs::test::FIRST_WRITER)->put(KEY, text("v"), {}).ok());
	CHECK_FALSE(none.writer(gfs::test::FIRST_WRITER)->get(KEY).ok());

	gfs::test::QuorumKeepers g(3);
	gfs::InProcessHub unused;
	const gfs::Gcrush placement;
	gfs::InProcessTransport transport(unused, {.subject = gfs::test::keys(1).public_key, .proof = {}});
	gfs::QuorumServices services = gfs::test::services_over(transport, placement);
	gfs::QuorumStore reader(services, gfs::test::topology(3, gfs::GiB));
	CHECK(reader.put(KEY, text("v"), {}).error().message.find("only reads") != std::string::npos);
	const gfs::KeyPair key = gfs::test::keys(1);
	services.signer = &key;
	CHECK(gfs::QuorumStore(services, gfs::test::topology(3, gfs::GiB))
	          .put(KEY, text("v"), {})
	          .error()
	          .message.find("only reads") != std::string::npos);
	services.next_counter = [] { return gfs::Result<uint64_t>(gfs::Error{"disk"}); };
	gfs::QuorumStore broken(std::move(services), gfs::test::topology(3, gfs::GiB));
	CHECK(broken.put(KEY, text("v"), {}).error().message.find("disk") != std::string::npos);

	const gfs::Credential stranger{.subject = gfs::test::keys(7).public_key, .proof = {}};
	gfs::RecordReplica &replica = *g.keepers[0]->replica;
	CHECK_FALSE(replica.handle(stranger, gfs::FrameType::record_get, KEY).ok());
	const gfs::Credential writer{.subject = gfs::test::keys(gfs::test::FIRST_WRITER).public_key, .proof = {}};
	CHECK_FALSE(replica.handle(writer, gfs::FrameType::record_put, text("\x05short")).ok());
	CHECK_FALSE(replica.handle(writer, gfs::FrameType::record_put, text("\x09short")).ok());
	CHECK(replica.handle(writer, gfs::FrameType::record_put, put_payload({})).ok());
	CHECK(gfs::RecordReplica::handles(gfs::FrameType::record_scan));
	CHECK_FALSE(gfs::RecordReplica::handles(gfs::FrameType::shard_get));
	const gfs::Bytes everything(2);  // an empty prefix, from the start
	CHECK(gfs::decode_scan(replica.handle(writer, gfs::FrameType::record_scan, everything).value())
	          .value()
	          .records.empty());
	CHECK_FALSE(replica.handle(writer, gfs::FrameType::record_scan, {}).ok());
}

TEST_CASE("quorum store: a replica that cannot merge with the others is outvoted, or none count"){
	gfs::test::QuorumKeepers g(3);
	auto writer = g.writer(gfs::test::FIRST_WRITER);
	const gfs::Bytes wide_key = text("head/0/wide");
	const auto hold = [&](size_t keeper, const gfs::Bytes &key, const gfs::Record &r){
		REQUIRE(g.keepers[keeper]->records.put(key, gfs::encode_record(r), {}).ok());
	};
	hold(0, KEY, full_record());
	hold(1, KEY, {sibling(2, 1, {}, "other")});
	hold(2, KEY, {sibling(2, 1, {}, "other")});
	// keeper 0 drifted past the sibling bound, keepers 1 and 2 agree and are a quorum
	const auto read = writer->get(KEY);
	REQUIRE(read.ok());
	CHECK(values(read.value()) == std::vector<gfs::Bytes>{text("other")});
	// a record no reader could take a context of counts as no answer at all
	for (size_t k = 0; k < 3; ++k){
		hold(k, wide_key, {under(wide_key, 1, sibling(1, 1, wide(gfs::MAX_VECTOR_ENTRIES, 1), "x"))});
	}
	CHECK(writer->get(wide_key).error().message.find("0 of 2 keepers needed answered") != std::string::npos);
	CHECK(writer->put(gfs::Bytes(gfs::MAX_KEY_BYTES + 1, std::byte{'k'}), text("v"), {})
	          .error()
	          .message.find("a key of") != std::string::npos);
}

TEST_CASE("quorum store: a keeper's unsigned sibling that covers every dot hides nothing"){
	gfs::test::QuorumKeepers g(3);
	auto writer = g.writer(gfs::test::FIRST_WRITER);
	REQUIRE(writer->put(KEY, text("signed"), {}).ok());
	gfs::VersionVector all;
	REQUIRE(all.raise(gfs::writer_id(gfs::test::keys(gfs::test::FIRST_WRITER).public_key,
	                                 {gfs::test::FIRST_WRITER}),
	                  1000)
	            .ok());
	gfs::Sibling forged = sibling(1, 1, all, "nothing here");
	forged.value = text("forged");
	REQUIRE(g.keepers[0]->records.put(KEY, gfs::encode_record({forged}), {}).ok());
	const auto read = writer->get(KEY);
	REQUIRE(read.ok());
	CHECK(values(read.value()) == std::vector<gfs::Bytes>{text("signed")});
}

TEST_CASE("quorum store: an append-only key keeps every sibling, whatever a writer's past covers"){
	gfs::test::QuorumKeepers g(3);
	const auto all = [](gfs::ByteView) { return true; };
	for (const auto &k : g.keepers){
		k->replica = std::make_unique<gfs::RecordReplica>(gfs::test::authorize_by(*g.identity_), k->records,
		                                                  gfs::test::RECORDS_LAYER, all);
	}
	auto honest = g.writer(gfs::test::FIRST_WRITER);
	REQUIRE(honest->put(KEY, text("version 1"), {}).ok());
	// a member with WRITE puts a sibling whose past covers every dot it read
	auto eraser = g.writer(gfs::test::FIRST_WRITER + 1);
	REQUIRE(eraser->put(KEY, text("junk"), eraser->get(KEY).value().context).ok());
	for (const auto &k : g.keepers){
		CHECK(k->held(KEY).size() == 2);
	}
	gfs::QuorumServices services = gfs::test::services_over(*g.transports_.back(), g.placement_);
	services.append_only = all;
	gfs::QuorumStore reader(std::move(services), g.layout_);
	CHECK(values(reader.get(KEY).value()) == std::vector<gfs::Bytes>{text("junk"), text("version 1")});
	// a flood of siblings fills the key up to its bound and is refused past it; nothing stored goes
	size_t stored = 2;
	while (eraser->put(KEY, text("junk"), {}).ok()){
		++stored;
	}
	CHECK(stored == gfs::MAX_RECORD_SIBLINGS);
	CHECK(std::ranges::count(values(reader.get(KEY).value()), text("version 1")) == 1);
}

TEST_CASE("quorum store: a replica passes on its store's failures and a merge it cannot hold"){
	const gfs::test::QuorumKeepers g(1);
	gfs::test::FlakyControl durable;
	gfs::RecordReplica replica(gfs::test::authorize_by(*g.identity_), durable, gfs::test::RECORDS_LAYER);
	const gfs::Credential writer{.subject = gfs::test::keys(gfs::test::FIRST_WRITER).public_key, .proof = {}};
	REQUIRE(replica.handle(writer, gfs::FrameType::record_put, put_payload(full_record())).ok());
	CHECK(replica.handle(writer, gfs::FrameType::record_put, put_payload({sibling(2, 1, {}, "y")}))
	          .error()
	          .message.find("already holds") != std::string::npos);
	durable.fail_get = true;
	CHECK_FALSE(replica.handle(writer, gfs::FrameType::record_get, KEY).ok());
	CHECK_FALSE(replica.handle(writer, gfs::FrameType::record_put, put_payload(full_record())).ok());
	durable.fail_scan = true;
	CHECK_FALSE(replica.handle(writer, gfs::FrameType::record_scan, gfs::Bytes(2)).ok());
}

TEST_CASE("quorum store: with parallel_calls 1, keepers asked in parallel answer one by one"){
	constexpr std::chrono::milliseconds DELAY{40};
	gfs::test::QuorumKeepers g(5);
	for (auto &k : g.keepers){
		k->delay = DELAY;
	}
	g.parallel_calls = 1;
	const auto store = g.writer(gfs::test::FIRST_WRITER, true);
	const auto start = std::chrono::steady_clock::now();
	REQUIRE(store->put(KEY, text("v"), {}).ok());
	CHECK(std::chrono::steady_clock::now() - start >= 5 * DELAY);
}

TEST_CASE("quorum store: asked in parallel, slow keepers cost one delay, not one each"){
	using std::chrono::milliseconds;
	gfs::test::QuorumKeepers g(5);
	constexpr milliseconds DELAY{200};
	for (auto &k : g.keepers){
		k->delay = DELAY;
	}
	const auto timed = [&](gfs::QuorumStore &store){
		const auto start = std::chrono::steady_clock::now();
		REQUIRE(store.put(KEY, text("v"), {}).ok());
		REQUIRE(store.get(KEY).value().complete);
		REQUIRE(store.scan({}).value().records.size() == 1);
		return std::chrono::duration_cast<milliseconds>(std::chrono::steady_clock::now() - start);
	};
	const auto one_by_one = timed(*g.writer(gfs::test::FIRST_WRITER));
	const auto at_once = timed(*g.writer(gfs::test::FIRST_WRITER + 1, true));
	MESSAGE("three operations over 5 keepers: " << one_by_one.count() << " ms one by one, " << at_once.count()
	                                            << " ms in parallel");
	CHECK(one_by_one >= 15 * DELAY);
	CHECK(at_once < 6 * DELAY);
	// a dead keeper among them changes nothing but its answer, and is not asked again soon after
	g.keepers[0]->down = true;
	const auto store = g.writer(gfs::test::FIRST_WRITER + 2, true, gfs::KEEPER_DOWN_MEMORY);
	CHECK(store->get(KEY).value().siblings.size() == 2);
	g.keepers[0]->delay = 20 * DELAY;
	const auto start = std::chrono::steady_clock::now();
	CHECK(store->get(KEY).value().complete);
	CHECK(std::chrono::steady_clock::now() - start < 10 * DELAY);
}

TEST_CASE("quorum store: a put of a key waits for the put before it, and gives up after its wait"){
	using std::chrono::milliseconds;
	gfs::test::QuorumKeepers g(3);
	constexpr milliseconds SLOW{150};
	constexpr milliseconds PATIENCE{30};
	for (auto &k : g.keepers){
		k->delay = SLOW;
	}
	const auto store = g.writer(gfs::test::FIRST_WRITER, false, {}, PATIENCE);
	std::thread first([&] { CHECK(store->put(KEY, text("first"), {}).ok()); });
	std::this_thread::sleep_for(PATIENCE);  // the first put holds the key by now
	const gfs::Result<void> second = store->put(KEY, text("second"), {});
	first.join();
	REQUIRE_FALSE(second.ok());
	CHECK(second.error().message == "quorum_store: put: another put of this key is still in flight");
	// once the first has ended the key is free again, and another key never waited
	CHECK(store->put(KEY, text("third"), {}).ok());
}

TEST_CASE("quorum store: a replica refuses a key or a record no reader could take a context of"){
	const gfs::test::QuorumKeepers g(1);
	gfs::LocalStore durable;
	gfs::RecordReplica replica(gfs::test::authorize_by(*g.identity_), durable, gfs::test::RECORDS_LAYER);
	const gfs::Credential writer{.subject = gfs::test::keys(gfs::test::FIRST_WRITER).public_key, .proof = {}};
	const gfs::Bytes too_long(gfs::MAX_KEY_BYTES + 1, std::byte{'k'});
	gfs::Sibling under_long = sibling(1, 1, {}, "x");
	gfs::sign_sibling(too_long, gfs::test::keys(1), under_long);
	gfs::Bytes long_key;
	gfs::Writer w(long_key);
	w.blob(too_long);
	w.fixed(gfs::encode_record({under_long}));
	CHECK(
		replica.handle(writer, gfs::FrameType::record_put, long_key).error().message.find("over the limit") !=
		std::string::npos);
	const std::string big(gfs::MAX_RECORD_BYTES, 'v');
	CHECK(replica.handle(writer, gfs::FrameType::record_put, put_payload({sibling(1, 1, {}, big)}))
	          .error()
	          .message.find("over the limit") != std::string::npos);
	// a past that already fills a version vector, from a writer outside it: stored, it would make the
	// key unreadable for good
	// a sibling under another writer's id, or changed since it was signed, is refused
	gfs::Sibling forged = sibling(1, 1, {}, "x");
	forged.dot.writer = gfs::writer_id(gfs::test::keys(2).public_key, {});
	CHECK(replica.handle(writer, gfs::FrameType::record_put, put_payload({forged}))
	          .error()
	          .message.find("not signed by its writer") != std::string::npos);
	gfs::Sibling changed = sibling(1, 1, {}, "x");
	changed.value = text("y");
	CHECK_FALSE(replica.handle(writer, gfs::FrameType::record_put, put_payload({changed})).ok());
	const gfs::Record crowded{sibling(1, 1, wide(gfs::MAX_VECTOR_ENTRIES, 1), "x")};
	CHECK_FALSE(replica.handle(writer, gfs::FrameType::record_put, put_payload(crowded)).ok());
	CHECK(
		gfs::decode_record(replica.handle(writer, gfs::FrameType::record_get, KEY).value()).value().empty());
}

TEST_CASE("quorum store: a storage peer puts only its own member record, a keeper any record"){
	const auto entry = [](uint8_t n, std::initializer_list<gfs::Capability> rights){
		uint16_t bits = 0;
		for (const gfs::Capability c : rights){
			bits = static_cast<uint16_t>(bits | static_cast<uint16_t>(c));
		}
		return gfs::AclEntry{.subject = gfs::test::keys(n).public_key,
		                     .layer = gfs::test::RECORDS_LAYER,
		                     .capabilities = bits};
	};
	const gfs::FlatAcl acl(
		std::vector<gfs::AclEntry>{entry(50, {gfs::Capability::store_plaintext}),
	                               entry(51, {gfs::Capability::store_plaintext, gfs::Capability::keeper}),
	                               entry(52, {gfs::Capability::read})});
	gfs::LocalStore durable;
	gfs::RecordReplica replica(gfs::test::authorize_by(acl), durable, gfs::test::RECORDS_LAYER);
	const auto as = [](uint8_t n){
		return gfs::Credential{.subject = gfs::test::keys(n).public_key, .proof = {}};
	};
	const auto put_at = [](uint8_t n){
		gfs::Bytes out;
		gfs::Writer w(out);
		w.blob(text("member/" + gfs::to_hex(gfs::view(gfs::test::keys(n).public_key.bytes))));
		w.fixed(gfs::encode_record({}));
		return out;
	};
	CHECK(replica.handle(as(50), gfs::FrameType::record_put, put_at(50)).ok());
	CHECK_FALSE(replica.handle(as(50), gfs::FrameType::record_put, put_at(51)).ok());
	CHECK_FALSE(replica.handle(as(50), gfs::FrameType::record_put, put_payload({})).ok());
	CHECK_FALSE(replica.handle(as(52), gfs::FrameType::record_put, put_at(52)).ok());
	CHECK(replica.handle(as(51), gfs::FrameType::record_put, put_payload({})).ok());
	CHECK(replica.handle(as(51), gfs::FrameType::record_put, put_at(50)).ok());
}

TEST_CASE("quorum store: what a keeper that lies adds to a scan is left out, or stops it"){
	gfs::test::QuorumKeepers g(3);
	auto writer = g.writer(gfs::test::FIRST_WRITER);
	REQUIRE(writer->put(text("head/0/a"), text("v"), {}).ok());
	const gfs::Bytes prefix = text("head/0/");
	// keys outside the prefix and a key it holds no signed record of are left out
	bool more = false;
	g.keepers[0]->endpoint->serve([&more](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		const gfs::ScanAnswer lie{.more = more,
		                          .records = {{text("h"), text("r")}, {text("head/0/forged"), text("junk")}}};
		return gfs::Result<gfs::Bytes>(
			gfs::encode_scan(more ? gfs::ScanAnswer{.more = true, .records = {}} : lie));
	});
	const auto listed = writer->scan({.prefix = prefix});
	REQUIRE(listed.ok());
	REQUIRE(listed.value().records.size() == 1);
	CHECK(listed.value().records[0].key == text("head/0/a"));
	// more to come with no key passed would never end: the scan says so
	more = true;
	CHECK(writer->scan({.prefix = prefix}).error().message.find("passed no key") != std::string::npos);
}

namespace{

// a writer over `g`'s keepers that remembers a failed keeper for an hour and counts its calls to
// each keeper in `calls`
std::unique_ptr<gfs::QuorumStore> counted_writer(gfs::test::QuorumKeepers &g, uint8_t n,
                                                 std::map<gfs::PeerId, int> &calls){
	const gfs::KeyPair &k = *g.signers_.emplace_back(std::make_unique<gfs::KeyPair>(gfs::test::keys(n)));
	g.transports_.push_back(std::make_unique<gfs::InProcessTransport>(
		g.hub_, gfs::Credential{.subject = k.public_key, .proof = {}}));
	auto counter = std::make_shared<uint64_t>(0);
	gfs::QuorumServices services = gfs::test::services_over(*g.transports_.back(), g.placement_);
	services.call = [&calls, call = services.call](const gfs::Call &c){
		++calls[c.to];
		return call(c);
	};
	services.signer = &k;
	services.salt = {n};
	services.next_counter = [counter] { return gfs::Result<uint64_t>(++*counter); };
	services.down_memory = std::chrono::hours(1);
	return std::make_unique<gfs::QuorumStore>(std::move(services), g.layout_);
}

}  // namespace

TEST_CASE("quorum store: a skipped keeper that came back is asked when the others fall short"){
	gfs::test::QuorumKeepers g(3);
	std::map<gfs::PeerId, int> calls;
	auto store = counted_writer(g, gfs::test::FIRST_WRITER, calls);
	const gfs::PeerId first = g.keepers[0]->id;
	g.keepers[0]->down = true;
	REQUIRE(store->put(KEY, text("v1"), {}).ok());
	CHECK(calls[first] == 1);
	// the fast path: the two others make a quorum, so the down keeper is not asked
	g.keepers[0]->down = false;
	const auto seen = store->get(KEY).value();
	CHECK(seen.complete);
	REQUIRE(store->put(KEY, text("v2"), seen.context).ok());
	CHECK(calls[first] == 1);
	// one of the others fails: the skipped keeper, back now, makes the quorum
	g.keepers[1]->down = true;
	const auto again = store->get(KEY).value();
	CHECK(again.complete);
	CHECK(calls[first] == 3);  // asked, then repaired with the record it missed
	REQUIRE(store->put(KEY, text("v3"), again.context).ok());
	CHECK(values(store->get(KEY).value()) == std::vector<gfs::Bytes>{text("v3")});
}

TEST_CASE("quorum store: a skipped keeper still down is asked once, and the call fails"){
	gfs::test::QuorumKeepers g(3);
	std::map<gfs::PeerId, int> calls;
	auto store = counted_writer(g, gfs::test::FIRST_WRITER, calls);
	const gfs::PeerId first = g.keepers[0]->id;
	g.keepers[0]->down = true;
	REQUIRE(store->put(KEY, text("v1"), {}).ok());
	CHECK(calls[first] == 1);
	g.keepers[1]->down = true;
	const auto refused = store->put(KEY, text("v2"), {});
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("1 of 2 keepers needed answered") != std::string::npos);
	CHECK(calls[first] == 2);
}
