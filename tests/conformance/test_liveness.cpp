// ILiveness conformance (Architecture §3, §13.3): every implementation is listed in
// implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "liveness/api.hpp"
#include "liveness/heartbeat/heartbeat.hpp"
#include "liveness/swim/swim.hpp"
#include "support/network.hpp"

namespace{

struct Clock{
	std::chrono::steady_clock::time_point now{std::chrono::hours(1)};
	gfs::MonoClock fn(){
		return [this] { return now; };
	}
};

using Make = std::function<std::unique_ptr<gfs::ILiveness>(gfs::CallPeer, const gfs::PeerId &,
                                                           std::vector<gfs::PeerId>, gfs::MonoClock)>;

struct Implementation{
	std::string_view name;
	Make make;
};

std::vector<Implementation> implementations(){
	return {{"swim",
	         [](gfs::CallPeer call, const gfs::PeerId &self, std::vector<gfs::PeerId> members,
	            gfs::MonoClock clock){
				 return std::make_unique<gfs::Swim>(std::move(call), self, std::move(members),
		                                            std::move(clock));
			 }},
	        {"heartbeat", [](gfs::CallPeer call, const gfs::PeerId &self, std::vector<gfs::PeerId> members,
	                         gfs::MonoClock clock){
				 return std::make_unique<gfs::Heartbeat>(std::move(call), self, std::move(members),
		                                                 std::move(clock));
			 }}};
}

std::vector<gfs::PeerId> ids(uint8_t n){
	std::vector<gfs::PeerId> out;
	for (uint8_t i = 0; i <= n; ++i){
		out.push_back(gfs::test::peer(i));  // self, peer 0, among them
	}
	return out;
}

void serve(gfs::test::StoragePeer &p, bool down){
	p.transport->serve(
		[node = p.node.get(), down](const gfs::Credential &who, gfs::FrameType type, gfs::ByteView payload){
			return down ? gfs::Result<gfs::Bytes>(gfs::Error{"down"}) : node->handle(who, type, payload);
		});
}

}  // namespace

TEST_CASE("liveness conformance: a silent member is suspected, then dead, cleared once it answers"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		gfs::test::Network net(4);
		Clock clock;
		const auto call = [&net](const gfs::Call &c) { return net.client.call(c); };
		const auto live = impl.make(call, gfs::test::peer(0), ids(4), clock.fn());
		serve(net.peers[1], true);  // peer 2
		for (int i = 0; i < 4; ++i){
			live->round();
		}
		CHECK(live->suspected_since(gfs::test::peer(2)).has_value());
		CHECK_FALSE(live->suspected_since(gfs::test::peer(1)).has_value());
		CHECK_FALSE(live->suspected_since(gfs::test::peer(0)).has_value());
		CHECK_FALSE(live->dead(gfs::test::peer(2)));
		clock.now += gfs::DEAD_TIMEOUT;
		CHECK(live->dead(gfs::test::peer(2)));
		CHECK_FALSE(live->dead(gfs::test::peer(1)));
		serve(net.peers[1], false);
		for (int i = 0; i < 4; ++i){
			live->round();
		}
		CHECK_FALSE(live->suspected_since(gfs::test::peer(2)).has_value());
		CHECK_FALSE(live->dead(gfs::test::peer(2)));
	}
}

TEST_CASE("liveness conformance: alone, a round probes nobody; a malformed frame is refused"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		int calls = 0;
		const auto count = [&calls](const gfs::Call &){
			++calls;
			return gfs::Result<gfs::Bytes>(gfs::Bytes{});
		};
		Clock clock;
		const auto alone = impl.make(count, gfs::test::peer(0), {gfs::test::peer(0)}, clock.fn());
		alone->round();
		CHECK(calls == 0);
		CHECK_FALSE(alone->handle(gfs::FrameType::ping, gfs::test::text("short")).ok());
	}
}
