#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "cipher/aead/aead.hpp"
#include "cipher/plain/plain.hpp"
#include "codec/raw/raw.hpp"
#include "common/crypto.hpp"
#include "engine/standard/segment_io.hpp"
#include "fetch/dynamic/dynamic.hpp"
#include "fetch/static/static.hpp"
#include "placement/round_robin/round_robin.hpp"
#include "redundancy/erasure/erasure.hpp"
#include "redundancy/replication/replication.hpp"
#include "routing/greedy_nearest/greedy_nearest.hpp"
#include "routing/por/por.hpp"
#include "support/network.hpp"
#include "support/refusing.hpp"
#include "write/chain/chain.hpp"

using gfs::test::peer;

namespace{

struct Pipeline{
	explicit Pipeline(uint32_t replicas) : redundancy(replicas) {}

	gfs::Services services(gfs::ITransport &transport){
		return gfs::Services{.placement = &placement,
		                     .router = &router,
		                     .redundancy = &redundancy,
		                     .codec = &codec,
		                     .cipher = &cipher,
		                     .transport = &transport,
		                     .writer = &writer,
		                     .fetch = &fetch};
	}

	gfs::RoundRobin placement;
	gfs::GreedyNearest router;
	gfs::ReplicationScheme redundancy;
	gfs::RawCodec codec;
	gfs::PlainCipher cipher;
	gfs::ChainWriter writer;
	gfs::StaticScheduler fetch;
};

constexpr gfs::LayerId LAYER{0};

gfs::SegmentWrite write_of(const gfs::Bytes &data,
                           gfs::StorageClass storage_class = gfs::StorageClass::swarm){
	return gfs::SegmentWrite{.layer = LAYER, .storage_class = storage_class, .data = data};
}

gfs::SegmentRead read_of(const gfs::SegmentRecord &record, uint64_t offset = 0, uint64_t size = UINT64_MAX){
	return gfs::SegmentRead{.layer = LAYER, .record = &record, .offset = offset, .size = size};
}

// `record` with other holders
gfs::SegmentRecord held_by(gfs::SegmentRecord record, std::vector<gfs::PeerId> holders){
	record.holders = std::move(holders);
	return record;
}

// a record for a segment that was never written: `units` ids of nothing
gfs::SegmentRecord unwritten(uint32_t units){
	return gfs::SegmentRecord{.plain_bytes = 1,
	                          .stored_bytes = 1,
	                          .plaintext_hash = {},
	                          .key = {},
	                          .unit_ids = std::vector<gfs::UnitId>(units),
	                          .holders = std::vector<gfs::PeerId>(units)};
}

bool mentions(const gfs::Error &error, std::string_view text){
	return error.message.find(text) != std::string::npos;
}

// two units, each half of the segment, both needed: units that differ, as erasure codes make
class Halves final : public gfs::IRedundancyScheme{
public:
	[[nodiscard]] uint32_t unit_count() const override { return 2; }
	[[nodiscard]] uint32_t required_units() const override { return 2; }
	[[nodiscard]] bool replicates() const override { return false; }
	[[nodiscard]] uint64_t slice_bytes(uint64_t segment_bytes) const override{
		return (segment_bytes + 1) / 2;
	}
	[[nodiscard]] gfs::Result<std::vector<gfs::Bytes>> encode(gfs::ByteView segment) const override{
		const auto half = static_cast<std::ptrdiff_t>((segment.size() + 1) / 2);
		return std::vector<gfs::Bytes>{gfs::Bytes(segment.begin(), segment.begin() + half),
		                               gfs::Bytes(segment.begin() + half, segment.end())};
	}
	[[nodiscard]] gfs::Result<gfs::Bytes> decode(std::span<const std::optional<gfs::Bytes>> units,
	                                             uint64_t /*segment_bytes*/) const override{
		gfs::Bytes out = units[0].value_or(gfs::Bytes{});
		const gfs::Bytes second = units[1].value_or(gfs::Bytes{});
		out.insert(out.end(), second.begin(), second.end());
		return out;
	}
};

// the identity, under another codec's id: its pieces are not the plain bytes, as far as a range
// read can know
class Renamed final : public gfs::ICodec{
public:
	[[nodiscard]] gfs::CodecId id() const override { return gfs::CodecId::lz4; }
	[[nodiscard]] gfs::Result<gfs::Bytes> encode(gfs::ByteView in) override{
		return gfs::Bytes(in.begin(), in.end());
	}
	[[nodiscard]] gfs::Result<gfs::Bytes> decode(gfs::ByteView in, uint64_t /*max_bytes*/) override{
		return gfs::Bytes(in.begin(), in.end());
	}
};

// seals nothing, noting the threads it sealed pieces on
class Threads final : public gfs::ICipher{
public:
	[[nodiscard]] uint32_t overhead() const override { return 0; }
	[[nodiscard]] gfs::Result<gfs::SegmentKey> key_for(gfs::LayerId /*layer*/, gfs::ByteView plain,
	                                                   uint8_t /*codec*/) override{
		return gfs::SegmentKey{.key = {}, .wrapped = {}, .check = gfs::content_hash(plain)};
	}
	[[nodiscard]] gfs::Result<gfs::Bytes> unwrap(gfs::LayerId /*layer*/, gfs::ByteView /*wrapped*/) override{
		return gfs::Bytes{};
	}
	[[nodiscard]] gfs::Result<gfs::Bytes> seal(gfs::ByteView /*key*/, uint32_t /*piece*/,
	                                           gfs::ByteView plain) override{
		const std::scoped_lock lock(mutex_);
		seen_.insert(std::this_thread::get_id());
		return gfs::Bytes(plain.begin(), plain.end());
	}
	[[nodiscard]] gfs::Result<gfs::Bytes> open(gfs::ByteView /*key*/, uint32_t /*piece*/,
	                                           gfs::ByteView sealed) override{
		return gfs::Bytes(sealed.begin(), sealed.end());
	}
	[[nodiscard]] size_t seen() const { return seen_.size(); }

private:
	std::mutex mutex_;
	std::set<std::thread::id> seen_;
};

// passes calls on, counting the bytes sent through it and the calls of each frame type
class Counting final : public gfs::ITransport{
public:
	explicit Counting(gfs::ITransport &inner) : inner_(&inner) {}
	gfs::Result<gfs::Bytes> call(const gfs::Call &c) override{
		sent_ += c.payload.size();
		++calls_[c.type];
		return inner_->call(c);
	}
	void serve(gfs::Handler /*handler*/) override {}
	[[nodiscard]] uint64_t sent() const { return sent_; }
	[[nodiscard]] int calls(gfs::FrameType type) const { return calls_.contains(type) ? calls_.at(type) : 0; }
	void reset(){
		sent_ = 0;
		calls_.clear();
	}

private:
	gfs::ITransport *inner_;
	uint64_t sent_ = 0;
	std::map<gfs::FrameType, int> calls_;
};

// passes calls on, saying every peer but one is behind a relay, and noting who serves pieces
class OneDirect final : public gfs::ITransport{
public:
	explicit OneDirect(gfs::ITransport &inner) : inner_(&inner) {}
	gfs::Result<gfs::Bytes> call(const gfs::Call &c) override{
		if (c.type == gfs::FrameType::shard_get){
			served_.push_back(c.to);
		}
		return inner_->call(c);
	}
	std::optional<gfs::PeerId> relay_of(const gfs::PeerId &p) override{
		return p == direct_ ? std::optional<gfs::PeerId>{} : peer(200);
	}
	void serve(gfs::Handler /*handler*/) override {}
	void reach_directly(const gfs::PeerId &p){
		direct_ = p;
		served_.clear();
	}
	[[nodiscard]] const std::vector<gfs::PeerId> &served() const { return served_; }

private:
	gfs::ITransport *inner_;
	gfs::PeerId direct_;
	std::vector<gfs::PeerId> served_;
};

// passes calls on, reaching every peer directly but one, which it reaches through a relay, and
// noting the holders of each chained put and the peers sent a unit directly
class Relaying final : public gfs::ITransport{
public:
	explicit Relaying(gfs::ITransport &inner) : inner_(&inner) {}
	gfs::Result<gfs::Bytes> call(const gfs::Call &c) override{
		if (c.type == gfs::FrameType::shard_put_chain){
			chains_.push_back(gfs::decode_chain_put(c.payload).value().holders);
		}
		if (c.type == gfs::FrameType::shard_put){
			sent_.push_back(c.to);
		}
		return inner_->call(c);
	}
	std::optional<gfs::PeerId> relay_of(const gfs::PeerId &p) override{
		return p == behind_ ? std::optional(relay_) : std::nullopt;
	}
	void serve(gfs::Handler /*handler*/) override {}
	void behind(const gfs::PeerId &p, const gfs::PeerId &relay){
		behind_ = p;
		relay_ = relay;
	}
	void reset(){
		chains_.clear();
		sent_.clear();
	}
	[[nodiscard]] const std::vector<std::vector<gfs::PeerId>> &chains() const { return chains_; }
	[[nodiscard]] std::multiset<gfs::PeerId> sent() const { return {sent_.begin(), sent_.end()}; }

private:
	gfs::ITransport *inner_;
	gfs::PeerId behind_;
	gfs::PeerId relay_;
	std::vector<std::vector<gfs::PeerId>> chains_;
	std::vector<gfs::PeerId> sent_;
};

// makes peer `i` answer through `handler` instead of its node
void serve(gfs::test::Network &net, size_t i, gfs::Handler handler){
	net.peers[i].transport->serve(std::move(handler));
}

// peer `i`'s node, but every fetched piece has its first byte flipped
void corrupt_pieces(gfs::test::Network &net, size_t i){
	serve(net, i,
	      [node = net.peers[i].node.get()](const gfs::Credential &from, gfs::FrameType type,
	                                       gfs::ByteView payload){
			  gfs::Result<gfs::Bytes> r = node->handle(from, type, payload);
			  if (type == gfs::FrameType::shard_get && r.ok() && !r.value().empty()){
				  r.value()[0] ^= std::byte{1};
			  }
			  return r;
		  });
}

}  // namespace

TEST_CASE("replicas share one id, are stored once per holder, and read back identically"){
	gfs::test::Network net(3);
	Pipeline pipe(3);
	const gfs::Bytes data = gfs::test::pattern(10'000);
	const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible,
	                                       write_of(data, gfs::StorageClass::archive));
	REQUIRE(stored.ok());
	CHECK(stored.value().holders.size() == 3);
	CHECK(stored.value().stored_bytes == data.size());
	CHECK(stored.value().plain_bytes == data.size());
	CHECK(stored.value().plaintext_hash == gfs::content_hash(data));
	CHECK(stored.value().key.empty());
	CHECK(stored.value().unit_ids == std::vector<gfs::UnitId>(3, gfs::unit_id(data)));
	for (const auto &p : net.peers){
		CHECK(p.storage->free_bytes() == gfs::MiB - data.size());
	}
	const auto back = gfs::read_segment(pipe.services(net.client), read_of(stored.value()));
	REQUIRE(back.ok());
	CHECK(back.value() == data);
	// the same bytes again land on the same peers, which already hold them
	const auto again = gfs::write_segment(pipe.services(net.client), net.eligible,
	                                      write_of(data, gfs::StorageClass::archive));
	REQUIRE(again.ok());
	CHECK(again.value().holders == stored.value().holders);
	CHECK(net.peers[0].storage->free_bytes() == gfs::MiB - data.size());
}

TEST_CASE("with piece_threads 1, a segment's pieces are sealed on one thread"){
	gfs::test::Network net(1);
	Pipeline pipe(1);
	Threads cipher;
	gfs::Services s = pipe.services(net.client);
	s.cipher = &cipher;
	s.tuning.piece_threads = 1;
	const gfs::Bytes data = gfs::test::pattern(8 * gfs::PIECE_SIZE);
	const auto prepared = gfs::prepare_segment(s, write_of(data));
	REQUIRE(prepared.ok());
	CHECK(prepared.value().encoded.ids.front() == gfs::unit_id(data));
	CHECK(cipher.seen() == 1);
}

TEST_CASE("a range of a segment reads only its pieces, from every holder at once"){
	gfs::test::Network net(3, 16 * gfs::MiB);
	Pipeline pipe(3);
	const gfs::Bytes data = gfs::test::pattern(gfs::PIECE_SIZE * 9 + 123);
	const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible, write_of(data));
	REQUIRE(stored.ok());
	for (const auto &range :
	     std::vector<std::pair<uint64_t, uint64_t>>{{0, 10},
	                                                {gfs::PIECE_SIZE - 5, 10},
	                                                {3 * gfs::PIECE_SIZE, 6 * gfs::PIECE_SIZE + 1},
	                                                {data.size() - 7, 100},
	                                                {data.size(), 5}}){
		const uint64_t offset = range.first;
		const uint64_t size = range.second;
		CAPTURE(offset);
		const auto part = gfs::read_segment(pipe.services(net.client), read_of(stored.value(), offset, size));
		REQUIRE(part.ok());
		const uint64_t end = std::min<uint64_t>(data.size(), offset + size);
		CHECK(part.value() == gfs::Bytes(data.begin() + static_cast<std::ptrdiff_t>(offset),
		                                 data.begin() + static_cast<std::ptrdiff_t>(end)));
	}
	// a whole read spreads its calls over the holders: with one of them dead, the rest still serve
	gfs::SegmentRecord one_dead = stored.value();
	one_dead.holders[1] = peer(200);
	const auto back = gfs::read_segment(pipe.services(net.client), read_of(one_dead));
	REQUIRE(back.ok());
	CHECK(back.value() == data);
	// under a codec that changes the bytes, a range is cut from a whole read
	Renamed renamed;
	gfs::Services coded = pipe.services(net.client);
	coded.codec = &renamed;
	const auto stored_coded = gfs::write_segment(coded, net.eligible, write_of(data));
	REQUIRE(stored_coded.ok());
	CHECK(gfs::read_segment(coded, read_of(stored_coded.value(), 5, 3)).value() ==
	      gfs::Bytes(data.begin() + 5, data.begin() + 8));
	const gfs::SegmentRecord all_dead = held_by(stored.value(), {peer(200), peer(201), peer(202)});
	CHECK_FALSE(gfs::read_segment(pipe.services(net.client), read_of(all_dead, 10, 10)).ok());
}

TEST_CASE("sealed segments read back whole and by range, and dedupe within their layer"){
	gfs::test::Network net(3, 16 * gfs::MiB);
	Pipeline pipe(2);
	gfs::AeadCipher sealing(gfs::Aead::xchacha, std::map<gfs::LayerId, gfs::Secret>{{LAYER, gfs::Secret{1}}});
	gfs::Services s = pipe.services(net.client);
	s.cipher = &sealing;
	const gfs::Bytes data = gfs::test::pattern(gfs::PIECE_SIZE * 2 + 99);
	const auto stored = gfs::write_segment(s, net.eligible, write_of(data));
	REQUIRE(stored.ok());
	CHECK(stored.value().stored_bytes == data.size() + 3 * gfs::AEAD_TAG_SIZE);
	CHECK(gfs::write_segment(s, net.eligible, write_of(data)).value().unit_ids == stored.value().unit_ids);
	CHECK(gfs::read_segment(s, read_of(stored.value())).value() == data);
	const uint64_t at = gfs::PIECE_SIZE - 3;
	CHECK(gfs::read_segment(s, read_of(stored.value(), at, 10)).value() ==
	      gfs::Bytes(data.begin() + static_cast<std::ptrdiff_t>(at),
	                 data.begin() + static_cast<std::ptrdiff_t>(at + 10)));
}

TEST_CASE("a replicated unit larger than a part leaves the writer once, part after part"){
	gfs::test::Network net(3, 16 * gfs::MiB, true);
	Pipeline pipe(3);
	Counting counted(net.client);
	gfs::Services s = pipe.services(counted);
	const gfs::KeyPair writer = gfs::test::Network::writer();
	const gfs::Signer signer{.key = &writer, .proof = {}};
	s.signer = &signer;
	const gfs::Bytes data = gfs::test::pattern(2 * gfs::CHAIN_PART_BYTES + 12'345, 9);
	const auto stored = gfs::write_segment(s, net.eligible, write_of(data, gfs::StorageClass::archive));
	REQUIRE(stored.ok());
	CHECK(stored.value().holders.size() == 3);
	CHECK(counted.sent() < 2 * data.size());
	CHECK(counted.calls(gfs::FrameType::shard_put_chain) == 3);
	CHECK(counted.calls(gfs::FrameType::shard_put) == 0);
	for (const auto &p : net.peers){
		CHECK(p.storage->free_bytes() == 16 * gfs::MiB - data.size());
	}
	CHECK(gfs::read_segment(s, read_of(stored.value())).value() == data);
}

TEST_CASE("a replicated unit leaves the writer once and is forwarded along its holders"){
	gfs::test::Network net(3, gfs::MiB, true);
	Pipeline pipe(3);
	Counting counted(net.client);
	gfs::Services s = pipe.services(counted);
	const gfs::KeyPair writer = gfs::test::Network::writer();
	const gfs::Signer signer{.key = &writer, .proof = {}};
	s.signer = &signer;
	const gfs::Bytes data = gfs::test::pattern(4000);
	const auto stored = gfs::write_segment(s, net.eligible, write_of(data));
	REQUIRE(stored.ok());
	CHECK(counted.sent() < 2 * data.size());
	// one call in all: the holders' acknowledgements come back in its answer
	CHECK(counted.calls(gfs::FrameType::shard_put_chain) == 1);
	CHECK(counted.calls(gfs::FrameType::shard_pieces) == 0);
	CHECK(counted.calls(gfs::FrameType::shard_put) == 0);
	for (const auto &p : net.peers){
		CHECK(p.storage->free_bytes() == gfs::MiB - data.size());
	}
	CHECK(gfs::read_segment(s, read_of(stored.value())).value() == data);
	// a writer the holders do not grant WRITE is refused at the first holder, then the writer sends
	// each replica itself, under its session's credential
	const gfs::KeyPair stranger = gfs::test::keys(201);
	const gfs::Signer other{.key = &stranger, .proof = {}};
	s.signer = &other;
	counted.reset();
	REQUIRE(gfs::write_segment(s, net.eligible, write_of(gfs::test::pattern(4000, 1))).ok());
	CHECK(counted.sent() >= 3 * 4000);
}

TEST_CASE("a read prefers the holder reached directly over equal ones behind a relay"){
	gfs::test::Network net(3);
	Pipeline pipe(3);
	OneDirect transport(net.client);
	gfs::Services s = pipe.services(transport);
	const gfs::Bytes data = gfs::test::pattern(4000);
	const auto stored = gfs::write_segment(s, net.eligible, write_of(data));
	REQUIRE(stored.ok());
	// whichever holder is the direct one, however the ids would break a tie
	for (const gfs::PeerId &holder : stored.value().holders){
		gfs::Por por;
		s.router = &por;
		transport.reach_directly(holder);
		CHECK(gfs::read_segment(s, read_of(stored.value())).value() == data);
		REQUIRE(transport.served().size() == 1);
		CHECK(transport.served()[0] == holder);
	}
}

// whether every peer of `net` holds the one unit of `record`
bool all_hold(const gfs::test::Network &net, const gfs::SegmentRecord &record){
	return std::ranges::all_of(net.peers, [&record](const gfs::test::StoragePeer &p){
		return p.storage->pieces({.layer = LAYER, .id = record.unit_ids.front()}).ok();
	});
}

TEST_CASE("a holder whose acknowledgement is missing or not its own is sent its unit directly"){
	gfs::test::Network net(3, gfs::MiB, true);
	Pipeline pipe(3);
	gfs::Services s = pipe.services(net.client);
	const gfs::KeyPair writer = gfs::test::Network::writer();
	const gfs::Signer signer{.key = &writer, .proof = {}};
	s.signer = &signer;
	// every holder answers a chained put with `answer`, without storing or forwarding it
	std::function<gfs::Bytes(const gfs::UnitRef &)> answer;
	for (auto &p : net.peers){
		p.transport->serve([node = p.node.get(), &answer](const gfs::Credential &who, gfs::FrameType type,
		                                                  gfs::ByteView payload){
			return type == gfs::FrameType::shard_put_chain
			           ? gfs::Result<gfs::Bytes>(answer(gfs::decode_chain_put(payload).value().ref))
			           : node->handle(who, type, payload);
		});
	}
	// signed by a stranger, by a holder for another unit, a forged signature, a short one, none
	const std::vector<std::function<gfs::Bytes(const gfs::UnitRef &)>> answers{
		[](const gfs::UnitRef &ref) { return gfs::chain_ack(gfs::test::keys(201), ref); },
		[](const gfs::UnitRef &ref){
			return gfs::chain_ack(gfs::test::keys(1), {.layer = ref.layer, .id = gfs::test::unit(1)});
		},
		[](const gfs::UnitRef &) { return gfs::Bytes(3 * gfs::SIGNATURE_SIZE, std::byte{1}); },
		[](const gfs::UnitRef &) { return gfs::Bytes(gfs::SIGNATURE_SIZE - 1); },
		[](const gfs::UnitRef &) { return gfs::Bytes{}; }};
	uint8_t seed = 7;
	for (const auto &a : answers){
		answer = a;
		const gfs::Bytes data = gfs::test::pattern(4000, seed++);
		const auto stored = gfs::write_segment(s, net.eligible, write_of(data));
		REQUIRE(stored.ok());
		CHECK(all_hold(net, stored.value()));
		CHECK(gfs::read_segment(s, read_of(stored.value())).value() == data);
	}
	// without a signer or its key, units go directly, and so do units that differ, signer or not
	s.signer = nullptr;
	CHECK(gfs::write_segment(s, net.eligible, write_of(gfs::test::pattern(4000, 20))).ok());
	const gfs::Signer keyless{.key = nullptr, .proof = {}};
	s.signer = &keyless;
	CHECK(gfs::write_segment(s, net.eligible, write_of(gfs::test::pattern(4000, 21))).ok());
	const gfs::ErasureScheme coded(2, 1);
	s.redundancy = &coded;
	s.signer = &signer;
	CHECK(gfs::write_segment(s, net.eligible, write_of(gfs::test::pattern(4000, 22))).ok());
}

TEST_CASE("a chain broken in the middle: the holders from the break on are sent the unit"){
	gfs::test::Network net(3, gfs::MiB, true);
	Pipeline pipe(3);
	Counting counted(net.client);
	gfs::Services s = pipe.services(counted);
	const gfs::KeyPair writer = gfs::test::Network::writer();
	const gfs::Signer signer{.key = &writer, .proof = {}};
	s.signer = &signer;
	// the second peer refuses chained puts and stores what it is sent directly
	serve(net, 1,
	      [node = net.peers[1].node.get()](const gfs::Credential &who, gfs::FrameType type,
	                                       gfs::ByteView payload){
			  return type == gfs::FrameType::shard_put_chain
		                 ? gfs::Result<gfs::Bytes>(gfs::Error{"disk full"})
		                 : node->handle(who, type, payload);
		  });
	bool in_middle = false;
	for (uint8_t seed = 30; seed < 36; ++seed){
		counted.reset();
		const gfs::Bytes data = gfs::test::pattern(4000, seed);
		const auto stored = gfs::write_segment(s, net.eligible, write_of(data));
		REQUIRE(stored.ok());
		CHECK(all_hold(net, stored.value()));
		const auto at = std::ranges::find(stored.value().holders, net.eligible.peers[1].id);
		const auto broken = static_cast<int>(at - stored.value().holders.begin());
		in_middle = in_middle || broken == 1;
		// the holders before the break acknowledged; the others are sent the unit themselves
		CHECK(counted.calls(gfs::FrameType::shard_put) == 3 - broken);
	}
	CHECK(in_middle);
}

// a keyed network of three peers whose client signs chained puts and calls through `transport`
struct ChainSetup{
	ChainSetup() { s.signer = &signer; }
	gfs::test::Network net{3, gfs::MiB, true};
	Pipeline pipe{3};
	Relaying transport{net.client};
	gfs::Services s = pipe.services(transport);
	gfs::KeyPair writer = gfs::test::Network::writer();
	gfs::Signer signer{.key = &writer, .proof = {}};
	[[nodiscard]] gfs::PeerId id(size_t i) const { return net.eligible.peers[i].id; }
	[[nodiscard]] gfs::Result<gfs::SegmentRecord> write(uint8_t seed) const{
		return gfs::write_segment(s, net.eligible, write_of(gfs::test::pattern(4000, seed)));
	}
};

TEST_CASE("a chained put goes to the direct targets, then a relay, then the peer behind it"){
	ChainSetup c;
	std::set<std::vector<gfs::PeerId>> placed;
	// nothing known: placement's order
	for (uint8_t seed = 40; seed < 46; ++seed){
		const auto stored = c.write(seed);
		REQUIRE(stored.ok());
		CHECK(c.transport.chains().back() == stored.value().holders);
	}
	// behind a relay that is no target: last
	c.transport.behind(c.id(2), peer(99));
	for (uint8_t seed = 46; seed < 50; ++seed){
		REQUIRE(c.write(seed).ok());
		CHECK(c.transport.chains().back().back() == c.id(2));
	}
	c.transport.behind(c.id(2), c.id(1));
	for (uint8_t seed = 50; seed < 62; ++seed){
		c.transport.reset();
		const auto stored = c.write(seed);
		REQUIRE(stored.ok());
		CHECK(all_hold(c.net, stored.value()));
		CHECK(c.transport.sent().empty());
		REQUIRE(c.transport.chains().size() == 1);
		CHECK(c.transport.chains()[0] == std::vector{c.id(0), c.id(1), c.id(2)});
		// the manifest keeps placement's order, which tried every rotation
		placed.insert(stored.value().holders);
	}
	CHECK(placed.size() == 3);
}

TEST_CASE("a chained put goes to the measured targets nearest first; the others keep their place"){
	ChainSetup c;
	c.pipe.router.observe({.peer = c.id(0), .bytes = 1, .duration_ns = 50'000, .ok = true});
	c.pipe.router.observe({.peer = c.id(2), .bytes = 1, .duration_ns = 10'000, .ok = true});
	for (uint8_t seed = 60; seed < 66; ++seed){
		const auto stored = c.write(seed);
		REQUIRE(stored.ok());
		std::vector<gfs::PeerId> expected = stored.value().holders;
		const auto far = std::ranges::find(expected, c.id(0));
		const auto near = std::ranges::find(expected, c.id(2));
		*std::min(far, near) = c.id(2);
		*std::max(far, near) = c.id(0);
		CHECK(c.transport.chains().back() == expected);
	}
}

TEST_CASE("a reordered chain broken at the relay: it and the peer behind it are sent the unit"){
	ChainSetup c;
	c.transport.behind(c.id(2), c.id(1));
	serve(c.net, 1,
	      [node = c.net.peers[1].node.get()](const gfs::Credential &who, gfs::FrameType type,
	                                         gfs::ByteView payload){
			  return type == gfs::FrameType::shard_put_chain
		                 ? gfs::Result<gfs::Bytes>(gfs::Error{"disk full"})
		                 : node->handle(who, type, payload);
		  });
	for (uint8_t seed = 70; seed < 76; ++seed){
		c.transport.reset();
		const auto stored = c.write(seed);
		REQUIRE(stored.ok());
		CHECK(all_hold(c.net, stored.value()));
		CHECK(c.transport.sent() == std::multiset{c.id(1), c.id(2)});
	}
}

TEST_CASE("an audit of a unit with no pieces has nothing to check"){
	gfs::test::Network net(1);
	Pipeline pipe(1);
	const gfs::Services s = pipe.services(net.client);
	const gfs::UnitRef empty{.layer = LAYER, .id = gfs::unit_id(gfs::ByteView{})};
	REQUIRE(net.peers[0].storage->put(empty, {}).ok());
	CHECK(gfs::audit_unit(s, empty, peer(1), 0).ok());
}

TEST_CASE("an erasure-coded segment reads with a unit lost, and a repair restores only that one"){
	gfs::test::Network net(4, 16 * gfs::MiB);
	Pipeline pipe(1);
	const gfs::ErasureScheme coded(2, 1);
	gfs::Services s = pipe.services(net.client);
	s.redundancy = &coded;
	const gfs::Bytes data = gfs::test::pattern(3 * gfs::PIECE_SIZE + 17);
	const auto stored = gfs::write_segment(s, net.eligible, write_of(data, gfs::StorageClass::archive));
	REQUIRE(stored.ok());
	REQUIRE(stored.value().unit_ids.size() == 3);
	gfs::SegmentRecord lost =
		held_by(stored.value(), {stored.value().holders[0], peer(200), stored.value().holders[2]});
	CHECK(gfs::read_segment(s, read_of(lost)).value() == data);
	CHECK(gfs::read_segment(s, read_of(lost, 5, 9)).value() ==
	      gfs::Bytes(data.begin() + 5, data.begin() + 14));
	const auto repaired = gfs::repair_segment(
		s, net.eligible,
		{.layer = LAYER,
	     .storage_class = gfs::StorageClass::archive,
	     .record = &lost,
	     .held = [&](uint32_t u, const gfs::PeerId &target) { return target == lost.holders[u]; }});
	REQUIRE(repaired.ok());
	// the two units still held stay where they are; the lost one goes to a peer that held none
	CHECK(repaired.value().holders[0] == lost.holders[0]);
	CHECK(repaired.value().holders[2] == lost.holders[2]);
	CHECK(std::ranges::count(lost.holders, repaired.value().holders[1]) == 0);
	// whichever holder is gone, and however placement orders the peers left, the units of the two
	// others stay where they are: a unit moved between live holders would be found by no reader
	for (size_t gone = 0; gone < 3; ++gone){
		gfs::Topology left = net.eligible;
		std::ranges::find(left.peers, stored.value().holders[gone], &gfs::PeerDescriptor::id)->alive = false;
		const auto moved = gfs::repair_segment(s, left,
		                                       {.layer = LAYER,
		                                        .storage_class = gfs::StorageClass::archive,
		                                        .record = &stored.value(),
		                                        .held = [&](uint32_t u, const gfs::PeerId &target){
													return u != gone && target == stored.value().holders[u];
												}});
		REQUIRE(moved.ok());
		for (size_t u = 0; u < 3; ++u){
			CHECK((moved.value().holders[u] == stored.value().holders[u]) == (u != gone));
		}
		CHECK(std::ranges::count(stored.value().holders, moved.value().holders[gone]) == 0);
	}
	CHECK(repaired.value().unit_ids == stored.value().unit_ids);
	CHECK(gfs::read_segment(s, read_of(repaired.value())).value() == data);
	// zeros make data units of one content, so one id: each still counts as a unit
	const gfs::Bytes zeros(2 * gfs::PIECE_SIZE);
	const auto same = gfs::write_segment(s, net.eligible, write_of(zeros, gfs::StorageClass::archive));
	REQUIRE(same.ok());
	CHECK(same.value().unit_ids[0] == same.value().unit_ids[1]);
	CHECK(gfs::read_segment(s, read_of(same.value())).value() == zeros);
	// a coded segment has no one unit that is all of it, to cache
	CHECK(gfs::cache_segment(s, read_of(stored.value()), peer(4)).error().message.find("replicas") !=
	      std::string::npos);
}

TEST_CASE("a range of a coded segment reads only the pieces that cover it, from the units that hold them"){
	gfs::test::Network net(6, 16 * gfs::MiB);
	Pipeline pipe(1);
	const gfs::ErasureScheme erasure(4, 2);
	gfs::Services services = pipe.services(net.client);
	services.redundancy = &erasure;
	const gfs::Bytes data = gfs::test::pattern(gfs::PIECE_SIZE * 9 + 123);
	const auto stored = gfs::write_segment(services, net.eligible, write_of(data));
	REQUIRE(stored.ok());
	const auto part = [&](uint64_t offset, uint64_t size){
		return gfs::Bytes(
			data.begin() + static_cast<std::ptrdiff_t>(offset),
			data.begin() + static_cast<std::ptrdiff_t>(std::min<uint64_t>(data.size(), offset + size)));
	};
	// inside one data unit, across two, across all four, and the segment's last bytes
	for (const auto &range :
	     std::vector<std::pair<uint64_t, uint64_t>>{{0, 10},
	                                                {2 * gfs::PIECE_SIZE, gfs::PIECE_SIZE},
	                                                {gfs::PIECE_SIZE - 5, 8 * gfs::PIECE_SIZE},
	                                                {data.size() - 7, 100}}){
		CAPTURE(range.first);
		const auto got = gfs::read_segment(services, read_of(stored.value(), range.first, range.second));
		REQUIRE(got.ok());
		CHECK(got.value() == part(range.first, range.second));
	}
	// with three units gone the segment cannot be decoded, yet a range the first unit holds is read
	gfs::SegmentRecord lost = stored.value();
	lost.holders[1] = lost.holders[2] = lost.holders[3] = peer(200);
	CHECK_FALSE(gfs::read_segment(services, read_of(lost)).ok());
	CHECK(gfs::read_segment(services, read_of(lost, 100, 1000)).value() == part(100, 1000));
	// a range whose data unit is gone is decoded from the other units
	lost = stored.value();
	lost.holders[0] = peer(200);
	CHECK(gfs::read_segment(services, read_of(lost, 100, 1000)).value() == part(100, 1000));
	// and a whole read fetches a parity unit for the data unit it lost
	CHECK(gfs::read_segment(services, read_of(lost)).value() == data);
	// a record that claims more stored bytes than its units hold is refused, not read past
	gfs::SegmentRecord longer = stored.value();
	longer.stored_bytes *= 2;
	longer.plain_bytes *= 2;
	CHECK_FALSE(gfs::read_segment(services, read_of(longer, data.size() - 10, 100)).ok());
	// units of equal content share an id: one fetch fills each of their slots
	const gfs::Bytes zeros(3 * gfs::PIECE_SIZE);
	const auto blank = gfs::write_segment(services, net.eligible, write_of(zeros));
	REQUIRE(blank.ok());
	CHECK(blank.value().unit_ids[0] == blank.value().unit_ids[1]);
	CHECK(gfs::read_segment(services, read_of(blank.value())).value() == zeros);
	// over a transport that takes calls at once, the units are fetched on a thread each
	services.parallel = true;
	CHECK(gfs::read_segment(services, read_of(stored.value())).value() == data);
	CHECK(gfs::read_segment(services, read_of(stored.value(), gfs::PIECE_SIZE - 5, 8 * gfs::PIECE_SIZE))
	          .value() == part(gfs::PIECE_SIZE - 5, 8 * gfs::PIECE_SIZE));
}

TEST_CASE("units that differ get their own ids, and a range is read from the unit that holds it"){
	gfs::test::Network net(2);
	Pipeline pipe(2);
	Halves halves;
	gfs::Services services = pipe.services(net.client);
	services.redundancy = &halves;
	const gfs::Bytes data = gfs::test::pattern(1001);
	const auto stored = gfs::write_segment(services, net.eligible, write_of(data));
	REQUIRE(stored.ok());
	CHECK(stored.value().unit_ids[0] != stored.value().unit_ids[1]);
	CHECK(gfs::read_segment(services, read_of(stored.value())).value() == data);
	CHECK(gfs::read_segment(services, read_of(stored.value(), 500, 10)).value() ==
	      gfs::Bytes(data.begin() + 500, data.begin() + 510));
	// a record that claims more bytes than its units hold is refused, not read past
	gfs::SegmentRecord longer = stored.value();
	longer.plain_bytes += 10;
	CHECK(mentions(gfs::read_segment(services, read_of(longer, 1000, 11)).error(),
	               "shorter than its record says"));
	longer = held_by(longer, {longer.holders[0], peer(200)});
	CHECK(mentions(gfs::read_segment(services, read_of(longer)).error(), "1 of 2 required units"));
	// the one piece of so small a segment lies in both halves, so any range needs both
	CHECK(mentions(gfs::read_segment(services, read_of(longer, 10, 10)).error(), "1 of 2 required units"));
}

TEST_CASE("a piece that does not match its hash is fetched again from another holder"){
	gfs::test::Network net(2, 4 * gfs::MiB);
	Pipeline pipe(2);
	const gfs::Bytes data = gfs::test::pattern(2 * gfs::PIECE_SIZE + 9);
	const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible, write_of(data));
	REQUIRE(stored.ok());
	corrupt_pieces(net, 0);
	const auto back = gfs::read_segment(pipe.services(net.client), read_of(stored.value()));
	REQUIRE(back.ok());
	CHECK(back.value() == data);
	corrupt_pieces(net, 1);
	const auto none = gfs::read_segment(pipe.services(net.client), read_of(stored.value()));
	REQUIRE_FALSE(none.ok());
	CHECK(mentions(none.error(), "a piece does not match its hash"));
}

TEST_CASE("under fetch dynamic, a read does not wait for two holders that stopped answering"){
	gfs::test::Network net(3, 16 * gfs::MiB);
	Pipeline pipe(3);
	const gfs::DynamicScheduler dynamic;  // joins the reads' losers before the network goes
	const gfs::Bytes data = gfs::test::pattern(gfs::PIECE_SIZE * 9 + 123);
	const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible, write_of(data));
	REQUIRE(stored.ok());
	for (size_t i = 0; i < net.peers.size(); ++i){
		if (peer(static_cast<uint8_t>(i + 1)) != stored.value().holders.back()){
			serve(net, i, [](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
				std::this_thread::sleep_for(std::chrono::milliseconds(1500));
				return gfs::Result<gfs::Bytes>(gfs::Error{"silent"});
			});
		}
	}
	gfs::Services s = pipe.services(net.client);
	s.fetch = &dynamic;
	s.parallel = true;
	const auto start = std::chrono::steady_clock::now();
	const auto back = gfs::read_segment(s, read_of(stored.value()));
	CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
	REQUIRE(back.ok());
	CHECK(back.value() == data);
}

TEST_CASE("a holder that lies about a unit's pieces is passed over"){
	gfs::test::Network net(2);
	Pipeline pipe(2);
	const gfs::Bytes data = gfs::test::pattern(700);
	const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible, write_of(data));
	REQUIRE(stored.ok());
	serve(net, 0, [](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		return gfs::Result<gfs::Bytes>(gfs::test::text("\x05junk"));
	});
	const auto back = gfs::read_segment(pipe.services(net.client), read_of(stored.value()));
	REQUIRE(back.ok());
	CHECK(back.value() == data);
	serve(net, 1, [](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		return gfs::Result<gfs::Bytes>(gfs::Bytes{});
	});
	const auto none = gfs::read_segment(pipe.services(net.client), read_of(stored.value()));
	REQUIRE_FALSE(none.ok());
	CHECK(mentions(none.error(), "no holder lists its pieces"));
}

TEST_CASE("a read with no reachable holder fails naming the units it reached"){
	gfs::test::Network net(2);
	Pipeline pipe(2);
	const std::vector<gfs::PeerId> gone{peer(200), peer(201)};
	const gfs::SegmentRecord record = held_by(unwritten(2), gone);
	const auto back = gfs::read_segment(pipe.services(net.client), read_of(record));
	REQUIRE_FALSE(back.ok());
	CHECK(mentions(back.error(), "0 of 1 required units"));
	CHECK(mentions(back.error(), "unreachable"));
	CHECK_FALSE(gfs::read_segment(pipe.services(net.client), read_of(record, 0, 1)).ok());
}

TEST_CASE("a write fails when placement cannot find enough peers"){
	gfs::test::Network net(2);
	Pipeline pipe(3);
	const auto stored =
		gfs::write_segment(pipe.services(net.client), net.eligible, write_of(gfs::test::pattern(10)));
	REQUIRE_FALSE(stored.ok());
	CHECK(mentions(stored.error(), "needs 3 peers"));
}

TEST_CASE("a write fails, naming the unit and peer, when a peer refuses it"){
	gfs::test::Network net(1, 100);
	Pipeline pipe(1);
	gfs::Topology stale = net.eligible;
	stale.peers[0].free_bytes = gfs::MiB;
	REQUIRE(gfs::write_segment(pipe.services(net.client), stale, write_of(gfs::test::pattern(50))).ok());
	const gfs::Bytes larger = gfs::test::pattern(60, 1);
	const auto full = gfs::write_segment(pipe.services(net.client), stale, write_of(larger));
	REQUIRE_FALSE(full.ok());
	CHECK(mentions(full.error(), gfs::describe({.layer = LAYER, .id = gfs::unit_id(larger)}) + " to peer " +
	                                 gfs::short_hex(peer(1))));
}

TEST_CASE("a write passes on a redundancy scheme's, codec's or cipher's refusal, storing nothing"){
	gfs::test::Network net(1);
	Pipeline pipe(1);
	gfs::test::RefusingRedundancy redundancy;
	gfs::test::RefusingCodec codec(true);
	gfs::test::RefusingCipher cipher(true);
	gfs::Services services = pipe.services(net.client);
	services.redundancy = &redundancy;
	CHECK(mentions(gfs::write_segment(services, net.eligible, write_of(gfs::test::pattern(8))).error(),
	               "refusing redundancy: encode"));
	services = pipe.services(net.client);
	services.codec = &codec;
	CHECK(mentions(gfs::write_segment(services, net.eligible, write_of(gfs::test::pattern(8))).error(),
	               "refusing codec: encode"));
	services = pipe.services(net.client);
	services.cipher = &cipher;
	CHECK(mentions(gfs::write_segment(services, net.eligible, write_of(gfs::test::pattern(8))).error(),
	               "refusing cipher: seal"));
	CHECK(net.peers[0].storage->free_bytes() == gfs::MiB);
}

TEST_CASE("a read passes on a failure to reconstruct, decode or open the segment"){
	gfs::test::Network net(1);
	Pipeline pipe(1);
	const gfs::Bytes data = gfs::test::pattern(64);
	const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible, write_of(data));
	REQUIRE(stored.ok());
	const gfs::SegmentRead read = read_of(stored.value());
	gfs::test::RefusingRedundancy redundancy;
	gfs::test::RefusingCodec codec(false);
	gfs::test::RefusingCipher cipher(false);
	gfs::Services services = pipe.services(net.client);
	services.redundancy = &redundancy;
	CHECK(mentions(gfs::read_segment(services, read).error(), "refusing redundancy: decode"));
	services = pipe.services(net.client);
	services.codec = &codec;
	CHECK(mentions(gfs::read_segment(services, read).error(), "refusing codec: decode"));
	services = pipe.services(net.client);
	services.cipher = &cipher;
	CHECK(mentions(gfs::read_segment(services, read).error(), "refusing cipher: open"));
	CHECK(mentions(gfs::read_segment(services, read_of(stored.value(), 1, 2)).error(),
	               "refusing cipher: open"));
}

TEST_CASE("a read passes on a router's refusal"){
	gfs::test::Network net(1);
	Pipeline pipe(1);
	gfs::test::RefusingRouter refusing;
	gfs::Services services = pipe.services(net.client);
	services.router = &refusing;
	const std::vector<gfs::PeerId> holders{peer(1)};
	const gfs::SegmentRecord record = held_by(unwritten(1), holders);
	const auto r = gfs::read_segment(services, read_of(record));
	REQUIRE_FALSE(r.ok());
	CHECK(mentions(r.error(), "refusing router: choose"));
	// a router that measures nothing says so: the interface's own answer
	CHECK_FALSE(refusing.measured(peer(1)).bytes_per_s.has_value());
}

TEST_CASE("a read with a holder list of the wrong length is refused"){
	gfs::test::Network net(3);
	Pipeline pipe(3);
	const std::vector<gfs::PeerId> holders{peer(1)};
	const gfs::SegmentRecord record = held_by(unwritten(3), holders);
	const auto r = gfs::read_segment(pipe.services(net.client), read_of(record));
	REQUIRE_FALSE(r.ok());
	CHECK(mentions(r.error(), "1 holders and 3 unit ids for 3 units"));
	const std::vector<gfs::PeerId> three{peer(1), peer(2), peer(3)};
	gfs::SegmentRecord short_record = held_by(unwritten(3), three);
	short_record.unit_ids.pop_back();
	const auto r2 = gfs::read_segment(pipe.services(net.client), read_of(short_record));
	REQUIRE_FALSE(r2.ok());
	CHECK(mentions(r2.error(), "3 holders and 2 unit ids for 3 units"));
}

TEST_CASE("a segment that decodes to other bytes fails its plaintext hash"){
	gfs::test::Network net(1);
	Pipeline pipe(1);
	const gfs::Bytes data = gfs::test::pattern(64);
	const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible, write_of(data));
	REQUIRE(stored.ok());
	gfs::test::LyingCodec lying;
	gfs::Services services = pipe.services(net.client);
	services.codec = &lying;
	const auto r = gfs::read_segment(services, read_of(stored.value()));
	REQUIRE_FALSE(r.ok());
	CHECK(mentions(r.error(), "plaintext hash mismatch"));
}

TEST_CASE("a write replaces a refusing target with a spare, in every class, unless it asks for none"){
	gfs::test::Network net(4);
	Pipeline pipe(2);
	// peer 2 is full: whichever unit placement gives it must move to a spare
	net.peers[1].storage = std::make_unique<gfs::InMemoryStorage>(0);
	net.peers[1].node = std::make_unique<gfs::Node>(net.identity, *net.peers[1].storage);
	serve(net, 1,
	      [node = net.peers[1].node.get()](const gfs::Credential &from, gfs::FrameType type,
	                                       gfs::ByteView payload){
			  return node->handle(from, type, payload);
		  });
	int spared = 0;
	int default_failures = 0;
	int unspared_failures = 0;  // durable writes with write_spares 0
	gfs::Services unspared = pipe.services(net.client);
	unspared.tuning.write_spares = 0;
	for (uint8_t segment = 0; segment < 20; ++segment){
		const gfs::Bytes data = gfs::test::pattern(300, segment);
		const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible,
		                                       write_of(data, gfs::StorageClass::archive));
		REQUIRE(stored.ok());
		CHECK(std::ranges::find(stored.value().holders, peer(2)) == stored.value().holders.end());
		const auto back = gfs::read_segment(pipe.services(net.client), read_of(stored.value()));
		REQUIRE(back.ok());
		CHECK(back.value() == data);
		const auto placed =
			gfs::RoundRobin().place(net.eligible, {.seed = gfs::unit_id(data),
		                                           .units = 2,
		                                           .unit_bytes = 300,
		                                           .storage_class = gfs::StorageClass::swarm});
		spared += std::ranges::find(placed.value(), peer(2)) != placed.value().end() ? 1 : 0;
		default_failures +=
			gfs::write_segment(pipe.services(net.client), net.eligible, write_of(data)).ok() ? 0 : 1;
		const auto durable = write_of(data, gfs::StorageClass::archive);
		unspared_failures += gfs::write_segment(unspared, net.eligible, durable).ok() ? 0 : 1;
	}
	CHECK(spared > 0);
	CHECK(default_failures == 0);
	CHECK(unspared_failures == spared);
}

// declustered repair: a repairer that sends from its own copy loads no other holder's uplink
TEST_CASE("a repair reads the repairer's own replica, and the other holders when it fails"){
	gfs::test::Network net(4);
	Pipeline pipe(3);
	OneDirect spy(net.client);
	const gfs::Bytes data = gfs::test::pattern(400);
	const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible,
	                                       write_of(data, gfs::StorageClass::archive));
	REQUIRE(stored.ok());
	const gfs::PeerId reader = std::ranges::max(stored.value().holders);  // the router's last choice
	const gfs::SegmentRepair repair{.layer = LAYER,
	                                .storage_class = gfs::StorageClass::archive,
	                                .record = &stored.value(),
	                                .held = {},
	                                .reader = reader};
	spy.reach_directly(reader);
	REQUIRE(gfs::repair_segment(pipe.services(spy), net.eligible, repair).ok());
	CHECK(spy.served() == std::vector{reader});
	const size_t at = static_cast<size_t>(reader.bytes[0]) - 1;
	serve(net, at, [](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		return gfs::Result<gfs::Bytes>(gfs::Bytes{});
	});
	spy.reach_directly(reader);
	REQUIRE(gfs::repair_segment(pipe.services(spy), net.eligible, repair).ok());
	CHECK_FALSE(spy.served().empty());
	CHECK(std::ranges::find(spy.served(), reader) == spy.served().end());
}

TEST_CASE("a repair stores units again from stored bytes, sending none to a target that holds it"){
	gfs::test::Network net(4);
	Pipeline pipe(2);
	const gfs::Bytes data = gfs::test::pattern(400);
	const auto stored = gfs::write_segment(pipe.services(net.client), net.eligible,
	                                       write_of(data, gfs::StorageClass::archive));
	REQUIRE(stored.ok());
	// the first holder is gone: the repair places over the others and keeps the second holder
	gfs::Topology live = net.eligible;
	const gfs::PeerId lost = stored.value().holders[0];
	std::ranges::find(live.peers, lost, &gfs::PeerDescriptor::id)->alive = false;
	const auto repaired = gfs::repair_segment(
		pipe.services(net.client), live,
		{.layer = LAYER,
	     .storage_class = gfs::StorageClass::archive,
	     .record = &stored.value(),
	     .held = [&](uint32_t, const gfs::PeerId &target) { return target == stored.value().holders[1]; }});
	REQUIRE(repaired.ok());
	CHECK(std::ranges::find(repaired.value().holders, lost) == repaired.value().holders.end());
	CHECK(std::ranges::find(repaired.value().holders, stored.value().holders[1]) !=
	      repaired.value().holders.end());
	CHECK(repaired.value().unit_ids == stored.value().unit_ids);
	CHECK(gfs::read_segment(pipe.services(net.client), read_of(repaired.value())).value() == data);
	// units that no longer match the record are refused before anything is sent
	gfs::SegmentRecord lying = stored.value();
	lying.unit_ids[1] = gfs::UnitId{};
	const auto refused = gfs::repair_segment(
		pipe.services(net.client), live,
		{.layer = LAYER, .storage_class = gfs::StorageClass::archive, .record = &lying, .held = {}});
	REQUIRE_FALSE(refused.ok());
	CHECK(mentions(refused.error(), "encode again to different ids"));
	lying.stored_bytes = data.size() - 1;
	CHECK_FALSE(
		gfs::repair_segment(
			pipe.services(net.client), live,
			{.layer = LAYER, .storage_class = gfs::StorageClass::archive, .record = &lying, .held = {}})
			.ok());
	// with no test for what a target holds, every target is sent its unit
	CHECK(gfs::repair_segment(pipe.services(net.client), live,
	                          {.layer = LAYER,
	                           .storage_class = gfs::StorageClass::archive,
	                           .record = &stored.value(),
	                           .held = {}})
	          .ok());
	gfs::SegmentRecord misshapen = stored.value();
	misshapen.holders.pop_back();
	CHECK_FALSE(
		gfs::repair_segment(
			pipe.services(net.client), live,
			{.layer = LAYER, .storage_class = gfs::StorageClass::archive, .record = &misshapen, .held = {}})
			.ok());
}
