// ITransport conformance (Architecture §3, §12): every implementation is listed in
// implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string_view>
#include <vector>

#include "discovery/static_address_book/static_address_book.hpp"
#include "support/fixtures.hpp"
#include "transport/api.hpp"
#include "transport/in_process/in_process.hpp"
#include "transport/tcp_direct/tcp_direct.hpp"

using gfs::test::peer;

namespace{

// a set of connected endpoints, each implementation provides its own
class Network{
public:
	Network() = default;
	Network(const Network &) = delete;
	Network &operator=(const Network &) = delete;
	Network(Network &&) = delete;
	Network &operator=(Network &&) = delete;
	virtual ~Network() = default;
	// the identity of endpoint n, and that endpoint, created on first use
	virtual gfs::PeerId id(uint8_t n) = 0;
	virtual gfs::ITransport &endpoint(uint8_t n) = 0;
};

class InProcessNetwork final : public Network{
public:
	gfs::PeerId id(uint8_t n) override { return peer(n); }
	gfs::ITransport &endpoint(uint8_t n) override{
		auto &slot = endpoints_[n];
		if (!slot){
			slot = std::make_unique<gfs::InProcessTransport>(hub_,
			                                                 gfs::Credential{.subject = id(n), .proof = {}});
		}
		return *slot;
	}

private:
	gfs::InProcessHub hub_;
	std::map<uint8_t, std::unique_ptr<gfs::InProcessTransport>> endpoints_;
};

// endpoints on loopback with real keys, found through one shared address book
class TcpNetwork final : public Network{
public:
	gfs::PeerId id(uint8_t n) override { return gfs::test::keys(n).public_key; }
	gfs::ITransport &endpoint(uint8_t n) override{
		auto &slot = endpoints_[n];
		if (!slot){
			const gfs::KeyPair keys = gfs::test::keys(n);
			slot = gfs::TcpDirect::open({.self = keys,
			                             .credential = {.subject = keys.public_key, .proof = {}},
			                             .host = "127.0.0.1",
			                             .port = 0},
			                            [this](const gfs::PeerId &peer) { return book_.addresses(peer); })
			           .value();
			book_.learn(
				keys.public_key,
				{.kind = gfs::PathKind::direct, .host = "127.0.0.1", .port = slot->port(), .relay = {}});
		}
		return *slot;
	}

private:
	gfs::StaticAddressBook book_;  // before the endpoints, which read it until they close
	std::map<uint8_t, std::unique_ptr<gfs::TcpDirect>> endpoints_;
};

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<Network>()> make;
};

std::vector<Implementation> implementations(){
	return {{"in_process", [] { return std::make_unique<InProcessNetwork>(); }},
	        {"tcp_direct", [] { return std::make_unique<TcpNetwork>(); }}};
}

gfs::Call call_to(const gfs::PeerId &to, gfs::ByteView payload){
	return gfs::Call{.to = to,
	                 .type = gfs::FrameType::shard_get,
	                 .payload = payload,
	                 .timeout = std::chrono::milliseconds{500}};
}

}  // namespace

TEST_CASE("transport conformance: a call reaches the served handler with the caller's identity"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto net = impl.make();
		gfs::PeerId seen_from;
		net->endpoint(2).serve(
			[&seen_from](const gfs::Credential &from, gfs::FrameType type, gfs::ByteView payload){
				seen_from = from.subject;
				gfs::Bytes answer(payload.begin(), payload.end());
				answer.push_back(static_cast<std::byte>(type));
				return gfs::Result<gfs::Bytes>(answer);
			});
		const gfs::Bytes question = gfs::test::text("ping");
		const auto answer = net->endpoint(1).call(call_to(net->id(2), question));
		REQUIRE(answer.ok());
		CHECK(seen_from == net->id(1));
		gfs::Bytes expected = question;
		expected.push_back(static_cast<std::byte>(gfs::FrameType::shard_get));
		CHECK(answer.value() == expected);
	}
}

TEST_CASE("transport conformance: handler errors and unreachable peers come back as errors"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto net = impl.make();
		net->endpoint(2).serve([](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
			return gfs::Result<gfs::Bytes>(gfs::Error{"refused by handler"});
		});
		const auto refused = net->endpoint(1).call(call_to(net->id(2), {}));
		REQUIRE_FALSE(refused.ok());
		CHECK(refused.error().message.find("refused by handler") != std::string::npos);
		const auto missing = net->endpoint(1).call(call_to(net->id(9), {}));
		REQUIRE_FALSE(missing.ok());
		CHECK(missing.error().message.find(gfs::short_hex(net->id(9))) != std::string::npos);
	}
}
