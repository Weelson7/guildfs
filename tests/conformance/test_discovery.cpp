// IPeerDiscovery conformance (Architecture §3, §12.3): StaticAddressBook arrives in P3 and the mesh
// implementations in P5, the suite holds each of them from its first commit
#include <doctest/doctest.h>

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "discovery/api.hpp"
#include "discovery/rendezvous/rendezvous.hpp"
#include "discovery/static_address_book/static_address_book.hpp"
#include "support/fixtures.hpp"

using gfs::test::peer;

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::IPeerDiscovery>()> make;
};

std::vector<Implementation> implementations(){
	return {{"static_address_book", [] { return std::make_unique<gfs::StaticAddressBook>(); }},
	        {"rendezvous", []{
				 return std::make_unique<gfs::Rendezvous>(std::make_unique<gfs::StaticAddressBook>(),
		                                                  gfs::LayerId{0});
			 }}};
}

gfs::PeerAddress at(gfs::PathKind kind, uint16_t port){
	return gfs::PeerAddress{.kind = kind, .host = "10.0.0.1", .port = port, .relay = {}};
}

}  // namespace

TEST_CASE("discovery conformance: nothing is known about a peer never learned"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		CHECK(impl.make()->addresses(peer(1)).empty());
	}
}

TEST_CASE("discovery conformance: learned addresses come back once, best path first"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto discovery = impl.make();
		const gfs::PeerAddress relayed{
			.kind = gfs::PathKind::relayed, .host = "relay", .port = 7, .relay = peer(9)};
		discovery->learn(peer(1), relayed);
		discovery->learn(peer(1), at(gfs::PathKind::direct, 5));
		discovery->learn(peer(1), at(gfs::PathKind::lan, 6));
		discovery->learn(peer(1), at(gfs::PathKind::direct, 5));
		discovery->learn(peer(2), at(gfs::PathKind::direct, 8));
		const auto got = discovery->addresses(peer(1));
		REQUIRE(got.size() == 3);
		CHECK(got[0] == at(gfs::PathKind::lan, 6));
		CHECK(got[1] == at(gfs::PathKind::direct, 5));
		CHECK(got[2] == relayed);
		CHECK(discovery->addresses(peer(2)).size() == 1);
	}
}

TEST_CASE("static address book: configured addresses are sorted and deduplicated too"){
	const gfs::StaticAddressBook book({{peer(1),
	                                    {at(gfs::PathKind::direct, 2), at(gfs::PathKind::lan, 3),
	                                     at(gfs::PathKind::direct, 2), at(gfs::PathKind::direct, 1)}}});
	CHECK(book.addresses(peer(1)) == std::vector<gfs::PeerAddress>{at(gfs::PathKind::lan, 3),
	                                                               at(gfs::PathKind::direct, 2),
	                                                               at(gfs::PathKind::direct, 1)});
}
