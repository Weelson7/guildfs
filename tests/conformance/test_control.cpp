// IControlPlaneBackend conformance (Architecture §3, §13), for LocalStore and for QuorumStore over
// three in-process keepers
#include <doctest/doctest.h>

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "control/api.hpp"
#include "control/local_store/local_store.hpp"
#include "support/fixtures.hpp"
#include "support/quorum.hpp"

namespace{

struct Implementation{
	std::string_view name;
	std::function<std::unique_ptr<gfs::IControlPlaneBackend>()> make;
};

std::vector<Implementation> implementations(){
	return {{"local_store", [] { return std::make_unique<gfs::LocalStore>(); }},
	        {"quorum_store", [] { return std::make_unique<gfs::test::QuorumGuild>(); }}};
}

const gfs::Bytes KEY = gfs::test::text("/guild/archive/report.pdf");

}  // namespace

TEST_CASE("control conformance: an unknown key has no siblings; a put reads back"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto store = impl.make();
		const auto empty = store->get(KEY);
		REQUIRE(empty.ok());
		CHECK(empty.value().siblings.empty());
		REQUIRE(store->put(KEY, gfs::test::text("v1"), empty.value().context).ok());
		const auto one = store->get(KEY);
		REQUIRE(one.ok());
		REQUIRE(one.value().siblings.size() == 1);
		CHECK(one.value().siblings[0] == gfs::test::text("v1"));
	}
}

TEST_CASE("control conformance: puts that did not see each other are both kept"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto store = impl.make();
		REQUIRE(store->put(KEY, gfs::test::text("base"), {}).ok());
		const auto seen = store->get(KEY);
		REQUIRE(seen.ok());
		REQUIRE(store->put(KEY, gfs::test::text("a"), seen.value().context).ok());
		REQUIRE(store->put(KEY, gfs::test::text("b"), seen.value().context).ok());
		const auto both = store->get(KEY);
		REQUIRE(both.ok());
		CHECK(both.value().siblings == std::vector<gfs::Bytes>{gfs::test::text("a"), gfs::test::text("b")});
		REQUIRE(store->put(KEY, gfs::test::text("merged"), both.value().context).ok());
		const auto merged = store->get(KEY);
		REQUIRE(merged.ok());
		CHECK(merged.value().siblings == std::vector<gfs::Bytes>{gfs::test::text("merged")});
	}
}

TEST_CASE("control conformance: a scan reads the records under a prefix, in byte order, by pages"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto store = impl.make();
		for (const char *key : {"head/0/b", "head/0/a", "head/1/a", "head/0", "version/0/a"}){
			REQUIRE(store->put(gfs::test::text(key), gfs::test::text("v"), {}).ok());
		}
		const gfs::Bytes prefix = gfs::test::text("head/0/");
		const auto under = store->scan({.prefix = prefix});
		REQUIRE(under.ok());
		REQUIRE(under.value().records.size() == 2);
		CHECK(under.value().records[0].key == gfs::test::text("head/0/a"));
		CHECK(under.value().records[1].key == gfs::test::text("head/0/b"));
		CHECK(under.value().records[1].record.siblings ==
		      store->get(under.value().records[1].key).value().siblings);
		CHECK(under.value().records[1].record.context ==
		      store->get(under.value().records[1].key).value().context);
		CHECK(under.value().complete);
		CHECK_FALSE(under.value().more);
		CHECK(store->scan({.prefix = gfs::test::text("nothing")}).value().records.empty());
		CHECK(store->scan({}).value().records.size() == 5);
		// a scan goes on from the key it is given, and says when its budget stopped it short
		const gfs::Bytes after = gfs::test::text("head/0/a");
		const auto rest = store->scan({.prefix = prefix, .after = after, .budget = 1});
		REQUIRE(rest.value().records.size() == 1);
		CHECK(rest.value().records[0].key == gfs::test::text("head/0/b"));
		CHECK_FALSE(rest.value().more);
	}
}

TEST_CASE("control conformance: a context from nowhere is refused, not trusted"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const auto store = impl.make();
		REQUIRE(store->put(KEY, gfs::test::text("v1"), {}).ok());
		const auto refused =
			store->put(KEY, gfs::test::text("v2"), gfs::Bytes{std::byte{0xFF}, std::byte{0xFF}});
		CHECK_FALSE(refused.ok());
		CHECK(store->get(KEY).value().siblings == std::vector<gfs::Bytes>{gfs::test::text("v1")});
	}
}
