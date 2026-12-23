// IUnitWriter conformance (Architecture §3, §11.2): every implementation is listed in
// implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "cipher/plain/plain.hpp"
#include "codec/raw/raw.hpp"
#include "engine/standard/segment_io.hpp"
#include "fetch/static/static.hpp"
#include "placement/round_robin/round_robin.hpp"
#include "redundancy/replication/replication.hpp"
#include "routing/greedy_nearest/greedy_nearest.hpp"
#include "support/network.hpp"
#include "write/api.hpp"
#include "write/chain/chain.hpp"
#include "write/direct/direct.hpp"

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::IUnitWriter>()> make;
};

std::vector<Implementation> implementations(){
	return {{"chain", [] { return std::make_unique<gfs::ChainWriter>(); }},
	        {"direct", [] { return std::make_unique<gfs::DirectWriter>(); }}};
}

const std::vector<gfs::PeerId> TARGETS{gfs::test::peer(1), gfs::test::peer(2), gfs::test::peer(3)};

}  // namespace

TEST_CASE("write conformance: a writer that sent counts every good acknowledgement, none past"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto writer = impl.make();
		// the answer holds more acknowledgements than targets, only the first two are good
		const auto acked = [](const gfs::PeerId &p, gfs::ByteView) { return p != gfs::test::peer(3); };
		int calls = 0;
		const size_t stored =
			writer->send({.targets = TARGETS,
		                  .call =
		                      [&calls](const gfs::Call &){
								  ++calls;
								  return gfs::Result<gfs::Bytes>(gfs::Bytes(5 * gfs::SIGNATURE_SIZE));
							  },
		                  .size = 4,
		                  .chained = [](uint64_t) { return gfs::test::text("unit"); },
		                  .acked = acked});
		// a writer that sends nothing leaves every target to the engine; one that sent must count
		// the two targets that said they stored the unit, or the engine sends it to them again
		const size_t must = calls > 0 ? 2 : 0;
		CHECK(stored == must);
	}
}

TEST_CASE("write conformance: a writer that cannot sign makes no call of its own"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto writer = impl.make();
		int calls = 0;
		const size_t stored =
			writer->send({.targets = TARGETS,
		                  .call =
		                      [&calls](const gfs::Call &){
								  ++calls;
								  return gfs::Result<gfs::Bytes>(gfs::Bytes{});
							  },
		                  .size = 4,
		                  .chained = [](uint64_t) { return gfs::Bytes{}; },
		                  .acked = [](const gfs::PeerId &, gfs::ByteView) { return true; }});
		CHECK(stored == 0);
		CHECK(calls == 0);
	}
}

TEST_CASE("write conformance: through the engine, every target holds the unit"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		gfs::test::Network net(3, gfs::MiB, true);
		const auto writer = impl.make();
		gfs::RoundRobin placement;
		gfs::GreedyNearest router;
		gfs::ReplicationScheme redundancy(3);
		gfs::RawCodec codec;
		gfs::PlainCipher cipher;
		gfs::StaticScheduler fetch;
		const gfs::KeyPair key = gfs::test::Network::writer();
		const gfs::Signer signer{.key = &key, .proof = {}};
		const gfs::Services s{.placement = &placement,
		                      .router = &router,
		                      .redundancy = &redundancy,
		                      .codec = &codec,
		                      .cipher = &cipher,
		                      .transport = &net.client,
		                      .writer = writer.get(),
		                      .fetch = &fetch,
		                      .signer = &signer};
		const gfs::Bytes data = gfs::test::pattern(4000);
		const auto stored = gfs::write_segment(
			s, net.eligible,
			{.layer = gfs::LayerId{0}, .storage_class = gfs::StorageClass::archive, .data = data});
		REQUIRE(stored.ok());
		for (const auto &p : net.peers){
			CHECK(p.storage->free_bytes() == gfs::MiB - data.size());
		}
		CHECK(gfs::read_segment(s, {.layer = gfs::LayerId{0}, .record = &stored.value()}).value() == data);
	}
}
