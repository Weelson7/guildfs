#include <doctest/doctest.h>

#include <string>

#include "manifest/version_vector.hpp"
#include "support/fixtures.hpp"
#include "wire/bytes.hpp"

using gfs::test::peer;

namespace{

// one more write by `writer`
gfs::Result<void> increment(gfs::VersionVector &v, const gfs::PeerId &writer){
	return v.raise(writer, v.counter(writer) + 1);
}

}  // namespace

TEST_CASE("a merged vector holds every writer's counter"){
	gfs::VersionVector a;
	gfs::VersionVector b;
	REQUIRE(increment(a, peer(1)).ok());
	b = a;
	REQUIRE(increment(b, peer(2)).ok());
	REQUIRE(increment(a, peer(3)).ok());
	gfs::VersionVector merged = a;
	REQUIRE(merged.merge(b).ok());
	CHECK(merged.counter(peer(1)) == 1);
	CHECK(merged.counter(peer(9)) == 0);
}

TEST_CASE("merge takes the maximum of each counter and is commutative"){
	gfs::VersionVector a;
	gfs::VersionVector b;
	REQUIRE(increment(a, peer(1)).ok());
	REQUIRE(increment(a, peer(1)).ok());
	REQUIRE(increment(b, peer(1)).ok());
	REQUIRE(increment(b, peer(2)).ok());
	gfs::VersionVector ab = a;
	gfs::VersionVector ba = b;
	REQUIRE(ab.merge(b).ok());
	REQUIRE(ba.merge(a).ok());
	CHECK(ab == ba);
	CHECK(ab.counter(peer(1)) == 2);
	CHECK(ab.counter(peer(2)) == 1);
}

TEST_CASE("a merge past MAX_VECTOR_ENTRIES is refused and changes nothing"){
	gfs::VersionVector big;
	gfs::VersionVector other;
	for (size_t i = 0; i < gfs::MAX_VECTOR_ENTRIES; ++i){
		gfs::PeerId id = peer(1);
		id.bytes[1] = static_cast<uint8_t>(i);
		id.bytes[2] = static_cast<uint8_t>(i >> 8U);
		REQUIRE(increment(big, id).ok());
	}
	REQUIRE(increment(other, peer(200)).ok());
	const gfs::VersionVector before = big;
	const auto r = big.merge(other);
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("more than 256") != std::string::npos);
	CHECK(big == before);
	gfs::VersionVector same_writers = before;
	REQUIRE(same_writers.merge(before).ok());
}

TEST_CASE("version vectors round-trip and reject non-canonical encodings"){
	gfs::VersionVector v;
	REQUIRE(increment(v, peer(2)).ok());
	REQUIRE(increment(v, peer(1)).ok());
	REQUIRE(increment(v, peer(1)).ok());
	const gfs::Bytes encoded = v.encode();
	const auto decoded = gfs::VersionVector::decode(encoded);
	REQUIRE(decoded.ok());
	CHECK(decoded.value() == v);

	auto entries = [](std::initializer_list<std::pair<gfs::PeerId, uint64_t>> list, uint64_t n){
		gfs::Bytes out;
		gfs::Writer w(out);
		w.varint(n);
		for (const auto &[writer, count] : list){
			w.fixed(std::as_bytes(std::span(writer.bytes)));
			w.varint(count);
		}
		return out;
	};
	gfs::Bytes trailing = encoded;
	trailing.push_back(std::byte{0});
	for (const gfs::Bytes &bad :
	     {entries({{peer(2), 1}, {peer(1), 1}}, 2), entries({{peer(1), 1}, {peer(1), 2}}, 2),
	      entries({{peer(1), 0}}, 1), entries({}, gfs::MAX_VECTOR_ENTRIES + 1), entries({{peer(1), 1}}, 2),
	      trailing}){
		const auto r = gfs::VersionVector::decode(bad);
		REQUIRE_FALSE(r.ok());
		CHECK(r.error().message.find("version vector malformed") != std::string::npos);
	}
}

TEST_CASE("a vector holding a maximal counter does not decode"){
	const gfs::PeerId one = peer(1);
	gfs::Bytes at_max;
	gfs::Writer m(at_max);
	m.varint(1);
	m.fixed(std::as_bytes(std::span(one.bytes)));
	m.varint(UINT64_MAX);
	CHECK_FALSE(gfs::VersionVector::decode(at_max).ok());
}

TEST_CASE("raise only moves a counter up, and refuses a full vector and the maximum"){
	gfs::VersionVector v;
	REQUIRE(v.raise(peer(1), 5).ok());
	REQUIRE(v.raise(peer(1), 3).ok());
	CHECK(v.counter(peer(1)) == 5);
	CHECK(v.raise(peer(1), UINT64_MAX).error().message.find("maximal") != std::string::npos);
	for (size_t i = 1; i < gfs::MAX_VECTOR_ENTRIES; ++i){
		gfs::PeerId id = peer(2);
		id.bytes[1] = static_cast<uint8_t>(i);
		REQUIRE(v.raise(id, 1).ok());
	}
	CHECK(v.raise(peer(3), 1).error().message.find("cannot join") != std::string::npos);
	CHECK(v.raise(peer(1), 6).ok());
}
