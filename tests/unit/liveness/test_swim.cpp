// SWIM's indirect probes (Architecture §13.3), on an in-process network with a clock the test moves
#include <doctest/doctest.h>

#include <chrono>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "liveness/swim/swim.hpp"
#include "support/network.hpp"

namespace{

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

gfs::CallPeer through(gfs::ITransport &transport){
	return [&transport](const gfs::Call &call) { return transport.call(call); };
}

}  // namespace

TEST_CASE("swim: a broken link is bridged by an indirect probe; requests are checked"){
	gfs::test::Network net(3);
	Clock clock;
	// every peer answers probe requests with a view of its own
	std::vector<std::unique_ptr<gfs::Swim>> views;
	for (uint8_t i = 1; i <= 3; ++i){
		views.push_back(std::make_unique<gfs::Swim>(through(*net.peers[i - 1].transport), gfs::test::peer(i),
		                                            ids(3), clock.fn()));
		gfs::Swim *view = views.back().get();
		gfs::Node *node = net.peers[i - 1].node.get();
		net.peers[i - 1].transport->serve(
			[view, node, i](const gfs::Credential &who, gfs::FrameType type, gfs::ByteView payload){
				if (i == 3 && who.subject == gfs::test::peer(0)){
					return gfs::Result<gfs::Bytes>(gfs::Error{"broken link"});
				}
				return type == gfs::FrameType::probe_request ? view->handle(type, payload)
			                                                 : node->handle(who, type, payload);
			});
	}
	gfs::Swim live(through(net.client), gfs::test::peer(0), ids(3), clock.fn());
	for (int i = 0; i < 3; ++i){
		live.round();
	}
	CHECK_FALSE(live.suspected_since(gfs::test::peer(3)).has_value());
	CHECK_FALSE(views[0]->handle(gfs::FrameType::probe_request, gfs::test::text("short")).ok());
	const gfs::PeerId self = gfs::test::peer(1);
	CHECK_FALSE(views[0]->handle(gfs::FrameType::probe_request, std::as_bytes(std::span(self.bytes))).ok());
	const gfs::PeerId other = gfs::test::peer(2);
	CHECK_FALSE(views[0]->handle(gfs::FrameType::ping, std::as_bytes(std::span(other.bytes))).ok());
	const gfs::PeerId nobody = gfs::test::peer(9);
	CHECK(views[0]
	          ->handle(gfs::FrameType::probe_request, std::as_bytes(std::span(nobody.bytes)))
	          .error()
	          .message.find("did not answer") != std::string::npos);
}
