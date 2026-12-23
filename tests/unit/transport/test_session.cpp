#include <doctest/doctest.h>

#include <string>

#include "support/fixtures.hpp"
#include "transport/tcp_direct/session.hpp"
#include "wire/bytes.hpp"

TEST_CASE("session messages round-trip"){
	gfs::Hello hello{.key = gfs::test::keys(1).public_key, .nonce = {}, .exchange = {}};
	hello.nonce[0] = 7;
	hello.exchange[1] = 8;
	const auto h = gfs::decode_hello(gfs::encode_hello(hello));
	REQUIRE(h.ok());
	CHECK(h.value().key == hello.key);
	CHECK(h.value().nonce == hello.nonce);
	CHECK(h.value().exchange == hello.exchange);

	gfs::Auth auth{.signature = {}, .proof = gfs::test::text("chain")};
	auth.signature[3] = 9;
	const auto a = gfs::decode_auth(gfs::encode_auth(auth));
	REQUIRE(a.ok());
	CHECK(a.value().signature == auth.signature);
	CHECK(a.value().proof == auth.proof);

	const gfs::Request request{.type = gfs::FrameType::shard_put, .payload = gfs::test::pattern(9)};
	const auto q = gfs::decode_request(gfs::encode_request(request.type, request.payload));
	REQUIRE(q.ok());
	CHECK(q.value().type == request.type);
	CHECK(q.value().payload == request.payload);

	for (const gfs::Response &response :
	     {gfs::Response{.ok = true, .payload = gfs::test::pattern(5), .error = {}},
	      gfs::Response{.ok = false, .payload = {}, .error = "refused"}}){
		const auto r = gfs::decode_response(gfs::encode_response(response));
		REQUIRE(r.ok());
		CHECK(r.value().ok == response.ok);
		CHECK(r.value().payload == response.payload);
		CHECK(r.value().error == response.error);
	}
}

TEST_CASE("the transcript binds the signer's side and both hellos, in the signer's order"){
	const gfs::Hello a{.key = gfs::test::keys(1).public_key, .nonce = {}, .exchange = {}};
	gfs::Hello b{.key = gfs::test::keys(2).public_key, .nonce = {}, .exchange = {}};
	b.nonce[0] = 1;
	using gfs::Side;
	CHECK(gfs::transcript(Side::initiator, a, b) != gfs::transcript(Side::initiator, b, a));
	CHECK(gfs::transcript(Side::initiator, a, b) != gfs::transcript(Side::responder, a, b));
	CHECK(gfs::transcript(Side::initiator, a, b).size() == 1 + 2 * gfs::encode_hello(a).size());
}

TEST_CASE("a channel opens what the other end sealed, in order, and nothing else"){
	const gfs::KxPair a = gfs::kx_pair();
	const gfs::KxPair b = gfs::kx_pair();
	gfs::Channel initiator{.keys = gfs::session_keys(a, b.public_key, true).value_or(gfs::SessionKeys{}),
	                       .sent = 0,
	                       .received = 0};
	gfs::Channel responder{.keys = gfs::session_keys(b, a.public_key, false).value_or(gfs::SessionKeys{}),
	                       .sent = 0,
	                       .received = 0};
	const gfs::Bytes first = initiator.seal(gfs::test::text("first"));
	const gfs::Bytes second = initiator.seal(gfs::test::text("second"));
	CHECK(first.size() == 5 + gfs::AEGIS_TAG_SIZE);
	CHECK(responder.open(first).value() == gfs::test::text("first"));
	CHECK(responder.open(second).value() == gfs::test::text("second"));
	CHECK(initiator.open(responder.seal(gfs::test::text("back"))).value() == gfs::test::text("back"));
	// replayed, or sealed for the other direction: neither opens
	CHECK(responder.open(second).error().message.find("does not open") != std::string::npos);
	CHECK_FALSE(initiator.open(initiator.seal(gfs::test::text("own"))).ok());
	// a frame of several records opens whole, one with a record changed, dropped or moved does not
	const gfs::Bytes large = gfs::test::pattern(2 * gfs::SESSION_RECORD_BYTES + 5, 3);
	CHECK(responder.open(initiator.seal(large)).value() == large);
	CHECK(responder.open(initiator.seal(gfs::Bytes{})).value().empty());
	gfs::Bytes changed = initiator.seal(large);
	changed[gfs::SESSION_RECORD_BYTES + 1] ^= std::byte{1};
	CHECK_FALSE(responder.open(changed).ok());
	gfs::Bytes dropped = initiator.seal(large);
	const auto record = static_cast<std::ptrdiff_t>(gfs::SESSION_RECORD_BYTES);
	dropped.erase(dropped.begin() + 2 * record, dropped.begin() + 2 * record + 5);
	dropped.resize(dropped.size() - gfs::AEGIS_TAG_SIZE);
	CHECK_FALSE(responder.open(dropped).ok());
	gfs::Bytes swapped = initiator.seal(large);
	std::swap_ranges(swapped.begin(), swapped.begin() + record, swapped.begin() + record);
	CHECK_FALSE(responder.open(swapped).ok());
	CHECK_FALSE(responder.open(gfs::Bytes(gfs::AEGIS_TAG_SIZE - 1)).ok());
	CHECK_FALSE(responder.open(gfs::Bytes{}).ok());
	// a key that is no point gives no session keys
	CHECK_FALSE(gfs::session_keys(a, {}, true).has_value());
}

TEST_CASE("malformed session messages are rejected"){
	const gfs::Bytes hello =
		gfs::encode_hello({.key = gfs::test::keys(1).public_key, .nonce = {}, .exchange = {}});
	gfs::Bytes wrong_magic = hello;
	wrong_magic[0] ^= std::byte{1};
	gfs::Bytes wrong_version = hello;
	wrong_version[4] = std::byte{9};
	const gfs::Bytes short_hello(hello.begin(), hello.end() - 1);
	CHECK_FALSE(gfs::decode_hello(wrong_magic).ok());
	CHECK(gfs::decode_hello(wrong_version).error().message.find("version 9") != std::string::npos);
	CHECK_FALSE(gfs::decode_hello(short_hello).ok());

	gfs::Bytes long_proof;
	gfs::Writer w(long_proof);
	w.fixed(gfs::Bytes(gfs::SIGNATURE_SIZE));
	w.varint(gfs::MAX_PROOF_BYTES + 1);
	CHECK_FALSE(gfs::decode_auth(long_proof).ok());
	gfs::Bytes trailing = gfs::encode_auth({.signature = {}, .proof = {}});
	trailing.push_back(std::byte{0});
	CHECK_FALSE(gfs::decode_auth(trailing).ok());

	CHECK_FALSE(gfs::decode_request({}).ok());
	CHECK_FALSE(gfs::decode_request(gfs::Bytes{std::byte{0}}).ok());
	CHECK_FALSE(gfs::decode_request(gfs::Bytes{std::byte{99}}).ok());
	CHECK_FALSE(gfs::decode_response({}).ok());
	CHECK_FALSE(gfs::decode_response(gfs::Bytes{std::byte{2}}).ok());
}

TEST_CASE("relay requests round-trip; a hello, a bad op or a cut request is not one"){
	gfs::RelayRequest request{.op = gfs::RelayOp::standby,
	                          .peer = gfs::test::keys(4).public_key,
	                          .relay = gfs::test::keys(5).public_key,
	                          .until_us = 123,
	                          .signature = {}};
	request.signature[0] = 9;
	const auto back = gfs::decode_relay(gfs::encode_relay(request));
	REQUIRE(back.ok());
	CHECK(back.value().op == gfs::RelayOp::standby);
	CHECK(back.value().relay == request.relay);
	CHECK(back.value().until_us == 123);
	CHECK(back.value().signature == request.signature);
	CHECK(back.value().peer == request.peer);
	CHECK_FALSE(
		gfs::decode_relay(gfs::encode_hello({.key = request.peer, .nonce = {}, .exchange = {}})).ok());
	gfs::Bytes bad_op = gfs::encode_relay(request);
	bad_op[4] = std::byte{3};
	CHECK_FALSE(gfs::decode_relay(bad_op).ok());
	gfs::Bytes no_op = gfs::encode_relay(request);
	no_op[4] = std::byte{0};
	CHECK_FALSE(gfs::decode_relay(no_op).ok());
	const gfs::Bytes cut = gfs::encode_relay(request);
	CHECK_FALSE(gfs::decode_relay(gfs::ByteView(cut).first(cut.size() - 1)).ok());
	gfs::Bytes bad_magic = gfs::encode_relay(request);
	bad_magic[0] ^= std::byte{1};
	CHECK_FALSE(gfs::decode_relay(bad_magic).ok());
}
