#include <doctest/doctest.h>

#include <algorithm>

#include "common/clock.hpp"
#include "engine/standard/segment_io.hpp"
#include "support/network.hpp"
#include "wire/bytes.hpp"
#include "wire/unit_ref.hpp"

using gfs::test::peer;

namespace{

const gfs::Bytes BODY = gfs::test::text("unit bytes");
const gfs::UnitRef REF{.layer = {0}, .id = gfs::unit_id(BODY)};

gfs::Bytes ref_then(const gfs::UnitRef &ref, const gfs::Bytes &body){
	gfs::Bytes out;
	gfs::encode_unit_ref(ref, out);
	out.insert(out.end(), body.begin(), body.end());
	return out;
}

gfs::Bytes fetch_payload(const gfs::UnitRef &ref, uint32_t first, uint32_t count){
	gfs::Bytes out;
	gfs::encode_unit_ref(ref, out);
	gfs::Writer w(out);
	w.u32(first);
	w.u32(count);
	return out;
}

gfs::Bytes remove_payload(const gfs::UnitRef &ref, uint64_t before){
	gfs::Bytes out;
	gfs::encode_unit_ref(ref, out);
	gfs::Writer(out).u64(before);
	return out;
}

gfs::Bytes ref_only(const gfs::UnitRef &ref) { return ref_then(ref, {}); }

const gfs::Credential WRITER{.subject = peer(0), .proof = {}};
const gfs::Credential STRANGER{.subject = peer(9), .proof = {}};

}  // namespace

TEST_CASE("node stores a unit for a writer and returns its pieces and their hashes to a reader"){
	gfs::test::Network net(1);
	gfs::Node &node = *net.peers[0].node;
	REQUIRE(node.handle(WRITER, gfs::FrameType::shard_put, ref_then(REF, BODY)).ok());
	const auto got = node.handle(WRITER, gfs::FrameType::shard_get, fetch_payload(REF, 0, 1));
	REQUIRE(got.ok());
	CHECK(got.value() == BODY);
	const auto pieces = node.handle(WRITER, gfs::FrameType::shard_pieces, ref_only(REF));
	REQUIRE(pieces.ok());
	CHECK(gfs::decode_pieces(pieces.value(), REF.id).value().size == BODY.size());
	// bytes that are not the id's are refused
	CHECK_FALSE(node.handle(WRITER, gfs::FrameType::shard_put, ref_then(REF, gfs::test::text("x"))).ok());
}

TEST_CASE("node refuses callers without the capability, naming them"){
	gfs::test::Network net(1);
	gfs::Node &node = *net.peers[0].node;
	const auto put = node.handle(STRANGER, gfs::FrameType::shard_put, ref_then(REF, BODY));
	REQUIRE_FALSE(put.ok());
	CHECK(put.error().message.find(gfs::short_hex(peer(9))) != std::string::npos);
	CHECK_FALSE(node.handle(STRANGER, gfs::FrameType::shard_get, fetch_payload(REF, 0, 1)).ok());
	CHECK_FALSE(node.handle(STRANGER, gfs::FrameType::shard_pieces, ref_only(REF)).ok());
	CHECK(net.peers[0].storage->free_bytes() == gfs::MiB);
	// freeing a unit takes DELETE: refused to a stranger, granted to the writer, and an error when the
	// unit is not there
	REQUIRE(node.handle(WRITER, gfs::FrameType::shard_put, ref_then(REF, BODY)).ok());
	const uint64_t later = gfs::wall_us() + 1'000'000;
	CHECK_FALSE(node.handle(STRANGER, gfs::FrameType::shard_remove, remove_payload(REF, later)).ok());
	// a unit stored within PURGE_WRITE_WINDOW of the holder's clock is kept, whatever the cutoff
	const auto refused = node.handle(WRITER, gfs::FrameType::shard_remove, remove_payload(REF, UINT64_MAX));
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find(gfs::STORED_AGAIN) != std::string::npos);
	net.node_clock = [] { return gfs::wall_us() + gfs::to_us(gfs::PURGE_WRITE_WINDOW); };
	CHECK(node.handle(WRITER, gfs::FrameType::shard_remove, remove_payload(REF, later)).ok());
	CHECK(net.peers[0].storage->free_bytes() == gfs::MiB);
	CHECK_FALSE(node.handle(WRITER, gfs::FrameType::shard_remove, remove_payload(REF, later)).ok());
	// shorter than a unit reference: refused before anything past it is read
	const gfs::Bytes shorter = gfs::test::text("x");
	CHECK_FALSE(node.handle(WRITER, gfs::FrameType::shard_remove, shorter).ok());
	CHECK_FALSE(node.handle(WRITER, gfs::FrameType::probe_request, ref_only(REF)).ok());
}

TEST_CASE("node lists the units of a layer stored before the write window, in order, to a keeper"){
	gfs::test::Network net(1);
	gfs::Node &node = *net.peers[0].node;
	std::vector<gfs::UnitId> stored;
	for (const char *bytes : {"one", "two", "three"}){
		const gfs::Bytes body = gfs::test::text(bytes);
		const gfs::UnitRef ref{.layer = REF.layer, .id = gfs::unit_id(body)};
		REQUIRE(node.handle(WRITER, gfs::FrameType::shard_put, ref_then(ref, body)).ok());
		stored.push_back(ref.id);
	}
	const gfs::Bytes other = gfs::test::text("another layer's");
	const gfs::UnitRef elsewhere{.layer = {REF.layer.value + 1}, .id = gfs::unit_id(other)};
	REQUIRE(net.peers[0].storage->put(elsewhere, other).ok());
	std::ranges::sort(stored);
	const gfs::UnitRef start{.layer = REF.layer, .id = {}};
	// within the window nothing is listed, whatever the cutoff; a stranger is refused
	CHECK(node.handle(WRITER, gfs::FrameType::shard_list, remove_payload(start, UINT64_MAX)).value().empty());
	CHECK_FALSE(node.handle(STRANGER, gfs::FrameType::shard_list, remove_payload(start, UINT64_MAX)).ok());
	net.node_clock = [] { return gfs::wall_us() + gfs::to_us(gfs::PURGE_WRITE_WINDOW) + 1'000'000; };
	const gfs::Bytes all =
		node.handle(WRITER, gfs::FrameType::shard_list, remove_payload(start, UINT64_MAX)).value();
	REQUIRE(all.size() == 3 * gfs::ID_SIZE);
	for (size_t i = 0; i < 3; ++i){
		CHECK(std::ranges::equal(gfs::ByteView(all).subspan(i * gfs::ID_SIZE, gfs::ID_SIZE),
		                         gfs::view(stored[i].bytes)));
	}
	// from a unit on, only those after it
	const gfs::UnitRef first{.layer = REF.layer, .id = stored[0]};
	CHECK(node.handle(WRITER, gfs::FrameType::shard_list, remove_payload(first, UINT64_MAX)).value().size() ==
	      2 * gfs::ID_SIZE);
	CHECK(node.handle(WRITER, gfs::FrameType::shard_list, remove_payload(start, 0)).value().empty());
}

TEST_CASE("node: a chained put in parts goes down the chain as its parts arrive, in any order"){
	gfs::test::Network net(3, 16 * gfs::MiB, true);
	const gfs::KeyPair writer = gfs::test::Network::writer();
	const gfs::Bytes unit = gfs::test::pattern(2 * gfs::CHAIN_PART_BYTES + 1000, 5);
	const gfs::UnitRef ref{.layer = REF.layer, .id = gfs::unit_id(unit)};
	std::vector<gfs::PeerId> holders;
	for (uint8_t i = 1; i <= 3; ++i){
		holders.push_back(gfs::test::keys(i).public_key);
	}
	gfs::ChainPut put{.ref = ref,
	                  .writer = {.subject = writer.public_key, .proof = {}},
	                  .signature = gfs::sign(writer, gfs::CHAIN_DOMAIN, gfs::chain_message(ref, holders)),
	                  .holders = holders,
	                  .size = unit.size(),
	                  .bytes = {}};
	const auto part = [&](uint64_t offset){
		put.offset = offset;
		put.bytes =
			gfs::ByteView(unit).subspan(offset, std::min(gfs::CHAIN_PART_BYTES, unit.size() - offset));
		return net.client.call({.to = holders[0],
		                        .type = gfs::FrameType::shard_put_chain,
		                        .payload = gfs::encode_chain_put(put),
		                        .timeout = std::chrono::seconds(5)});
	};
	// the last part first, and one sent twice: each is answered at once, and nothing is whole yet
	CHECK(part(2 * gfs::CHAIN_PART_BYTES).value().empty());
	CHECK(part(0).value().empty());
	CHECK(part(0).value().empty());
	CHECK_FALSE(net.peers[0].storage->pieces(ref).ok());
	// a part that says the unit has another size belongs to no put under way
	put.size = unit.size() + 1;
	CHECK_FALSE(part(gfs::CHAIN_PART_BYTES).ok());
	put.size = unit.size();
	// the part that makes the unit whole is answered by every holder, in order
	const gfs::Bytes acks = part(gfs::CHAIN_PART_BYTES).value();
	REQUIRE(acks.size() == 3 * gfs::SIGNATURE_SIZE);
	for (size_t i = 0; i < 3; ++i){
		CHECK(gfs::ack_valid(ref, holders[i],
		                     gfs::ByteView(acks).subspan(i * gfs::SIGNATURE_SIZE, gfs::SIGNATURE_SIZE)));
		CHECK(net.peers[i].storage->read(ref, 0, UINT64_MAX).value() == unit);
	}
	// a holder that was stopped refuses a first part
	const auto store = [&](gfs::ByteView frame){
		return net.peers[0].node->handle(WRITER, gfs::FrameType::shard_put_chain, frame);
	};
	put.offset = 0;
	put.bytes = gfs::ByteView(unit).first(gfs::CHAIN_PART_BYTES);
	gfs::Chains stopped(*net.peers[0].transport, gfs::test::keys(1));
	CHECK(stopped.part(gfs::encode_chain_put(put), store).value().empty());
	stopped.stop();
	CHECK_FALSE(stopped.part(gfs::encode_chain_put(put), store).ok());
}

TEST_CASE("node rejects malformed payloads, oversized fetches and unknown frames"){
	gfs::test::Network net(1);
	gfs::Node &node = *net.peers[0].node;
	const gfs::Bytes short_ref(gfs::UNIT_REF_SIZE - 1);
	CHECK_FALSE(node.handle(WRITER, gfs::FrameType::shard_put, short_ref).ok());
	CHECK_FALSE(node.handle(WRITER, gfs::FrameType::shard_get, short_ref).ok());
	CHECK_FALSE(node.handle(WRITER, gfs::FrameType::shard_get, ref_only(REF)).ok());
	REQUIRE(node.handle(WRITER, gfs::FrameType::shard_put, ref_then(REF, BODY)).ok());
	CHECK_FALSE(node.handle(WRITER, gfs::FrameType::shard_get, fetch_payload(REF, 0, 0)).ok());
	CHECK_FALSE(
		node.handle(WRITER, gfs::FrameType::shard_get, fetch_payload(REF, 0, gfs::PIECES_PER_CALL + 1)).ok());
	// a hostile peer's frame type byte need not name an enumerator
	// NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange)
	CHECK_FALSE(node.handle(WRITER, static_cast<gfs::FrameType>(99), ref_only(REF)).ok());
}

TEST_CASE("node stores a chained put only as its writer signed it, for a writer with WRITE"){
	gfs::test::Network net(2, gfs::MiB, true);
	gfs::Node &node = *net.peers[0].node;
	const gfs::KeyPair writer = gfs::test::Network::writer();
	const gfs::KeyPair one = gfs::test::keys(1);
	const gfs::KeyPair two = gfs::test::keys(2);
	const std::vector<gfs::PeerId> holders{one.public_key, two.public_key};
	gfs::ChainPut put{.ref = REF,
	                  .writer = {.subject = writer.public_key, .proof = {}},
	                  .signature = gfs::sign(writer, gfs::CHAIN_DOMAIN, gfs::chain_message(REF, holders)),
	                  .holders = holders,
	                  .bytes = BODY};
	const gfs::Credential forwarder{.subject = peer(9), .proof = {}};
	CHECK(node.handle(forwarder, gfs::FrameType::shard_put_chain, gfs::encode_chain_put(put)).ok());
	CHECK(net.peers[0].storage->pieces(REF).ok());
	// what holder `n` (from 0) runs to store `payload` while it forwards it
	const auto store_on = [&](size_t n){
		return [&net, n, &forwarder](gfs::ByteView frame){
			return net.peers[n].node->handle(forwarder, gfs::FrameType::shard_put_chain, frame);
		};
	};
	const auto forward = [&](size_t n, const gfs::Bytes &payload){
		return gfs::Chains(*net.peers[n].transport, gfs::test::keys(static_cast<uint8_t>(n + 1)))
		    .part(payload, store_on(n));
	};
	// forwarded by the last holder: nothing after it, so it acknowledges for itself alone
	const gfs::Bytes ack_one = gfs::chain_ack(one, REF);
	const gfs::Bytes ack_two = gfs::chain_ack(two, REF);
	CHECK(forward(1, gfs::encode_chain_put(put)).value() == ack_two);
	// the first holder stores while the second does: both acknowledge, in the holders' order
	gfs::Bytes both = ack_one;
	both.insert(both.end(), ack_two.begin(), ack_two.end());
	CHECK(forward(0, gfs::encode_chain_put(put)).value() == both);
	// an acknowledgement holds for its holder and unit only
	CHECK(gfs::ack_valid(REF, one.public_key, ack_one));
	CHECK_FALSE(gfs::ack_valid(REF, two.public_key, ack_one));
	CHECK_FALSE(gfs::ack_valid({.layer = {0}, .id = gfs::test::unit(5)}, one.public_key, ack_one));
	CHECK_FALSE(gfs::ack_valid(REF, one.public_key, gfs::ByteView(ack_one).first(10)));
	// another holder list than the one signed, a stranger, a malformed frame: refused
	put.holders = {two.public_key};
	CHECK(node.handle(forwarder, gfs::FrameType::shard_put_chain, gfs::encode_chain_put(put))
	          .error()
	          .message.find("not signed by its writer") != std::string::npos);
	const gfs::KeyPair stranger = gfs::test::keys(201);
	put.writer.subject = stranger.public_key;
	put.signature = gfs::sign(stranger, gfs::CHAIN_DOMAIN, gfs::chain_message(REF, put.holders));
	CHECK_FALSE(node.handle(forwarder, gfs::FrameType::shard_put_chain, gfs::encode_chain_put(put)).ok());
	CHECK_FALSE(node.handle(forwarder, gfs::FrameType::shard_put_chain, ref_only(REF)).ok());
	CHECK_FALSE(forward(1, {}).ok());
	// a put its writer did not sign is not passed on: the next holder never hears of it
	int heard = 0;
	net.peers[1].transport->serve([&heard](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		++heard;
		return gfs::Result<gfs::Bytes>(gfs::Bytes{std::byte{1}});
	});
	const gfs::Bytes unsigned_put = gfs::encode_chain_put(
		{.ref = REF, .writer = put.writer, .signature = {}, .holders = holders, .bytes = BODY});
	CHECK_FALSE(forward(0, unsigned_put).ok());
	CHECK(heard == 0);
	// a holder that cannot store answers why, whatever the holders after it did
	put.writer.subject = writer.public_key;
	put.holders = holders;
	put.signature = gfs::sign(writer, gfs::CHAIN_DOMAIN, gfs::chain_message(REF, put.holders));
	const gfs::Bytes signed_put = gfs::encode_chain_put(put);
	const auto refused = [](gfs::ByteView) { return gfs::Result<gfs::Bytes>(gfs::Error{"disk full"}); };
	CHECK(gfs::Chains(*net.peers[0].transport, one).part(signed_put, refused).error().message == "disk full");
	CHECK(heard == 1);
	// a holder named twice could bounce the frame between holders: refused
	put.holders = {peer(1), peer(2), peer(1)};
	CHECK_FALSE(gfs::decode_chain_put(gfs::encode_chain_put(put)).ok());
	CHECK_FALSE(
		gfs::decode_chain_put(
			gfs::encode_chain_put({.ref = REF, .writer = {}, .signature = {}, .holders = {}, .bytes = BODY}))
			.ok());
	// a part that starts past its unit's end, or holds more than the unit has left: refused
	put.offset = BODY.size() + 1;
	put.size = BODY.size();
	put.bytes = {};
	CHECK_FALSE(gfs::decode_chain_put(gfs::encode_chain_put(put)).ok());
	gfs::Bytes long_part = gfs::encode_chain_put({.ref = REF,
	                                              .writer = put.writer,
	                                              .signature = put.signature,
	                                              .holders = holders,
	                                              .size = BODY.size(),
	                                              .bytes = BODY});
	long_part.push_back(std::byte{0});
	CHECK_FALSE(gfs::decode_chain_put(long_part).ok());
	put.offset = 0;
	put.size = 0;
	put.bytes = BODY;
	// more holders than any class replicates: refused
	put.holders.clear();
	for (uint8_t i = 1; i <= gfs::MAX_REPLICAS + 1; ++i){
		put.holders.push_back(peer(i));
	}
	CHECK_FALSE(gfs::decode_chain_put(gfs::encode_chain_put(put)).ok());
	// a forwarder not on the list, or whose next holder is unreachable, acknowledges for itself
	put.holders = {one.public_key, peer(7)};
	put.signature = gfs::sign(writer, gfs::CHAIN_DOMAIN, gfs::chain_message(REF, put.holders));
	const gfs::Bytes to_seven = gfs::encode_chain_put(put);
	CHECK(gfs::Chains(*net.peers[0].transport, gfs::test::keys(5)).part(to_seven, store_on(0)).value() ==
	      gfs::chain_ack(gfs::test::keys(5), REF));
	CHECK(forward(0, to_seven).value() == ack_one);
	// what the next holder answers is passed on as it is: the writer checks it
	net.peers[1].transport->serve([](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
		return gfs::Result<gfs::Bytes>(gfs::Bytes{std::byte{7}});
	});
	gfs::Bytes forged = ack_one;
	forged.push_back(std::byte{7});
	CHECK(forward(0, signed_put).value() == forged);
}

TEST_CASE("node answers a ping from anyone the session authenticated"){
	gfs::test::Network net(1);
	const auto pong = net.peers[0].node->handle(STRANGER, gfs::FrameType::ping, {});
	REQUIRE(pong.ok());
	CHECK(pong.value().empty());
}
