#include <doctest/doctest.h>

#include <cstdint>
#include <thread>
#include <vector>

#include "identity/delegation_chain/certificate.hpp"
#include "identity/delegation_chain/revocations.hpp"
#include "support/certificates.hpp"
#include "support/fixtures.hpp"

using gfs::test::keys;

namespace{

std::vector<gfs::Certificate> sample_chain(){
	const gfs::KeyPair root = keys(1);
	const gfs::KeyPair admin = keys(2);
	return {
		gfs::test::delegate(admin, gfs::test::certificate_for(
									   gfs::test::peer(9), root.public_key,
									   {{.layer = {3}, .capabilities = gfs::test::READ, .max_depth = 0}}, 7)),
		gfs::test::delegate(root,
	                        gfs::test::certificate_for(
								admin.public_key, root.public_key,
								{{.layer = {3}, .capabilities = gfs::test::ALL_CAPABILITIES, .max_depth = 4},
	                             {.layer = {4}, .capabilities = gfs::test::WRITE, .max_depth = 1}},
								6)),
		gfs::test::root_certificate(root, {gfs::LayerId{3}, gfs::LayerId{4}})};
}

bool same(const gfs::Certificate &a, const gfs::Certificate &b){
	if (a.grants.size() != b.grants.size()){
		return false;
	}
	for (size_t i = 0; i < a.grants.size(); ++i){
		const gfs::Grant &x = a.grants[i];
		const gfs::Grant &y = b.grants[i];
		if (x.layer != y.layer || x.capabilities != y.capabilities || x.max_depth != y.max_depth){
			return false;
		}
	}
	return a.subject == b.subject && a.issuer == b.issuer && a.guild == b.guild &&
	       a.not_before_us == b.not_before_us && a.not_after_us == b.not_after_us && a.serial == b.serial &&
	       a.signature == b.signature;
}

}  // namespace

TEST_CASE("a chain decodes to the certificates it encoded, signatures intact"){
	const std::vector<gfs::Certificate> chain = sample_chain();
	const gfs::Bytes encoded = gfs::encode_chain(chain);
	const auto decoded = gfs::decode_chain(encoded);
	REQUIRE(decoded.ok());
	REQUIRE(decoded.value().size() == chain.size());
	for (size_t i = 0; i < chain.size(); ++i){
		CHECK(same(decoded.value()[i], chain[i]));
		CHECK(gfs::signed_by_issuer(decoded.value()[i]));
	}
	CHECK(gfs::encode_chain(decoded.value()) == encoded);
}

TEST_CASE("changing any signed field invalidates the signature"){
	const gfs::Certificate original = sample_chain()[1];
	std::vector<gfs::Certificate> changed(7, original);
	changed[0].subject = gfs::test::peer(1);
	changed[1].guild = gfs::guild_of(keys(2).public_key);
	changed[2].not_after_us += 1;
	changed[3].serial += 1;
	changed[4].grants[0].capabilities = gfs::test::ADMIN;
	changed[5].grants[1].max_depth = 3;
	changed[6].issuer = keys(3).public_key;
	CHECK(gfs::signed_by_issuer(original));
	for (const gfs::Certificate &c : changed){
		CHECK_FALSE(gfs::signed_by_issuer(c));
	}
}

TEST_CASE("the guild is the hash of its root key"){
	CHECK(gfs::guild_of(keys(1).public_key) == gfs::guild_of(keys(1).public_key));
	CHECK(gfs::guild_of(keys(1).public_key) != gfs::guild_of(keys(2).public_key));
}

TEST_CASE("malformed chains are rejected with the reason"){
	const gfs::Bytes good = gfs::encode_chain(sample_chain());
	auto with = [&](size_t offset, uint8_t value){
		gfs::Bytes b = good;
		b[offset] = std::byte{value};
		return b;
	};
	const gfs::Bytes truncated(good.begin(), good.end() - 1);
	gfs::Bytes trailing = good;
	trailing.push_back(std::byte{0});
	// byte 1 is the first certificate's format, its grant count follows 3 ids and 3 u64s
	constexpr size_t grant_count = 2 + 3 * gfs::ID_SIZE + 3 * sizeof(uint64_t);
	constexpr size_t first_capabilities = grant_count + 1 + sizeof(uint32_t) + 2;
	for (const gfs::Bytes &bad :
	     {gfs::Bytes{}, with(0, 0), with(0, gfs::MAX_CHAIN_CERTIFICATES + 1), with(1, 2),
	      with(grant_count, gfs::MAX_GRANTS + 1), with(first_capabilities, 1), truncated, trailing}){
		CHECK_FALSE(gfs::decode_chain(bad).ok());
	}
	CHECK(gfs::decode_chain(with(0, 0)).error().message.find("expected 1 to 9") != std::string::npos);
	CHECK(gfs::decode_chain(trailing).error().message.find("malformed at byte") != std::string::npos);
}

// every entry of `from` added to `into`, as two members that read each other's set
bool join(gfs::RevocationSet &into, const gfs::RevocationSet &from){
	bool all = true;
	for (const gfs::Revocation &r : from.entries()){
		all = into.add(r).ok() && all;
	}
	return all;
}

TEST_CASE("a revocation counts from its time, and of two for one certificate the earlier stays"){
	const gfs::PeerId issuer = keys(1).public_key;
	gfs::RevocationSet set;
	CHECK(set.since(issuer, 42) == gfs::NOT_REVOKED);
	REQUIRE(set.add(gfs::revoke(keys(1), 42, 500)).ok());
	CHECK(set.since(issuer, 42) == 500);
	REQUIRE(set.add(gfs::revoke(keys(1), 42, 900)).ok());  // a later time loosens nothing
	CHECK(set.since(issuer, 42) == 500);
	CHECK(set.generation() == 1);
	gfs::Revocation forged = gfs::revoke(keys(1), 42, 300);
	forged.since_us = 100;  // an earlier time than its issuer signed
	CHECK(set.add(forged).error().message.find("invalid signature") != std::string::npos);
	REQUIRE(set.add(gfs::revoke(keys(1), 42, 300)).ok());
	CHECK(set.since(issuer, 42) == 300);
	CHECK(set.entries().size() == 1);
	CHECK(set.generation() == 2);
	// whatever order they come in, two sets end with the same entry
	gfs::RevocationSet other;
	REQUIRE(other.add(gfs::revoke(keys(1), 42, 300)).ok());
	REQUIRE(other.add(gfs::revoke(keys(1), 42, 500)).ok());
	REQUIRE(other.entries().size() == 1);
	CHECK(gfs::encode_revocation(other.entries()[0]) == gfs::encode_revocation(set.entries()[0]));
	CHECK(gfs::decode_revocation(gfs::encode_revocation(set.entries()[0])).value().since_us == 300);
}

TEST_CASE("a revocation enters the set only with its issuer's signature"){
	gfs::RevocationSet set;
	const gfs::Revocation r = gfs::revoke(keys(1), 42);
	REQUIRE(set.add(r).ok());
	CHECK(set.since(keys(1).public_key, 42) == 0);
	CHECK(set.since(keys(1).public_key, 43) == gfs::NOT_REVOKED);
	CHECK(set.since(keys(2).public_key, 42) == gfs::NOT_REVOKED);

	gfs::Revocation forged = gfs::revoke(keys(2), 42);
	forged.issuer = keys(1).public_key;
	forged.serial = 99;
	const auto refused = set.add(forged);
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("invalid signature") != std::string::npos);
	CHECK(set.entries().size() == 1);
}

TEST_CASE("revocation sets join by union and converge in any order"){
	gfs::RevocationSet a;
	gfs::RevocationSet b;
	REQUIRE(a.add(gfs::revoke(keys(1), 1)).ok());
	REQUIRE(a.add(gfs::revoke(keys(1), 2)).ok());
	REQUIRE(b.add(gfs::revoke(keys(1), 2)).ok());
	REQUIRE(b.add(gfs::revoke(keys(2), 1)).ok());
	gfs::RevocationSet ab;
	gfs::RevocationSet ba;
	REQUIRE(join(ab, a));
	REQUIRE(join(ba, b));
	REQUIRE(join(ab, b));
	REQUIRE(join(ba, a));
	CHECK(ab.entries().size() == 3);
	CHECK(ba.entries().size() == 3);
	for (const auto &[n, serial] : {std::pair{1, 1}, std::pair{1, 2}, std::pair{2, 1}}){
		const gfs::PeerId issuer = keys(static_cast<uint8_t>(n)).public_key;
		CHECK(ab.since(issuer, static_cast<uint64_t>(serial)) == 0);
		CHECK(ba.since(issuer, static_cast<uint64_t>(serial)) == 0);
	}
}

TEST_CASE("a full revocation set refuses new entries, its own or another set's"){
	gfs::RevocationSet full({}, 2);
	REQUIRE(full.add(gfs::revoke(keys(1), 1)).ok());
	REQUIRE(full.add(gfs::revoke(keys(1), 2)).ok());
	CHECK(full.add(gfs::revoke(keys(1), 1)).ok());
	const auto refused = full.add(gfs::revoke(keys(1), 3));
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("limit of 2") != std::string::npos);

	gfs::RevocationSet other;
	REQUIRE(other.add(gfs::revoke(keys(2), 1)).ok());
	REQUIRE_FALSE(join(full, other));
	CHECK(full.entries().size() == 2);
	CHECK(full.since(keys(2).public_key, 1) == gfs::NOT_REVOKED);
}

TEST_CASE("a revocation set's generation grows exactly when the set does"){
	gfs::RevocationSet set;
	CHECK(set.generation() == 0);
	REQUIRE(set.add(gfs::revoke(keys(1), 1)).ok());
	CHECK(set.generation() == 1);
	REQUIRE(set.add(gfs::revoke(keys(1), 1)).ok());
	CHECK(set.generation() == 1);
	gfs::RevocationSet same;
	REQUIRE(join(same, set));
	REQUIRE(join(set, same));
	CHECK(set.generation() == 1);
	gfs::RevocationSet more;
	REQUIRE(more.add(gfs::revoke(keys(2), 1)).ok());
	REQUIRE(join(set, more));
	CHECK(set.generation() == 2);
}

TEST_CASE("a revocation round-trips as fixed bytes; a set is shared safely between threads"){
	const gfs::Revocation r = gfs::revoke(keys(1), 42);
	const gfs::Bytes encoded = gfs::encode_revocation(r);
	const auto decoded = gfs::decode_revocation(encoded);
	REQUIRE(decoded.ok());
	CHECK(gfs::encode_revocation(decoded.value()) == encoded);
	const gfs::Bytes cut(encoded.begin(), encoded.end() - 1);
	CHECK(gfs::decode_revocation(cut).error().message.find("malformed") != std::string::npos);
	gfs::Bytes longer = encoded;
	longer.push_back(std::byte{0});
	CHECK_FALSE(gfs::decode_revocation(longer).ok());

	gfs::RevocationSet set;
	std::thread writer([&set]{
		for (uint64_t serial = 1; serial <= 50; ++serial){
			CHECK(set.add(gfs::revoke(keys(2), serial)).ok());  // REQUIRE would throw off this thread
		}
	});
	uint64_t seen = 0;
	for (int i = 0; i < 1000000 && seen < 50; ++i){  // bounded, should the writer fail
		CHECK(set.entries().size() <= 50);            // read while the set grows
		seen = set.generation();
		(void)set.since(keys(2).public_key, seen);
	}
	writer.join();
	CHECK(set.entries().size() == 50);
}

TEST_CASE("the longest chain encodes to exactly MAX_CHAIN_BYTES"){
	const std::vector<gfs::Grant> grants(gfs::MAX_GRANTS, {.layer = {1}, .capabilities = 3, .max_depth = 1});
	std::vector<gfs::Certificate> chain;
	for (size_t i = 0; i < gfs::MAX_CHAIN_CERTIFICATES; ++i){
		chain.push_back(gfs::test::certificate_for(keys(static_cast<uint8_t>(i)).public_key,
		                                           keys(100).public_key, grants, i));
	}
	CHECK(gfs::encode_chain(chain).size() == gfs::MAX_CHAIN_BYTES);
}

TEST_CASE("a revocation already held is taken again without checking its signature"){
	gfs::RevocationSet set;
	const gfs::Revocation r = gfs::revoke(keys(1), 42);
	REQUIRE(set.add(r).ok());
	gfs::Revocation copy = r;
	copy.signature[0] ^= 1U;  // re-read from the keepers: nothing new, nothing to verify
	CHECK(set.add(copy).ok());
	CHECK(set.entries().size() == 1);
	CHECK(set.generation() == 1);
}

TEST_CASE("a chain cut inside a grant list is rejected"){
	const gfs::Certificate two_grants = sample_chain()[1];
	const gfs::Bytes whole = gfs::encode_chain(std::vector{two_grants});
	// the count, then the head up to the grant count, then the first grant's layer only
	constexpr size_t cut_at = 1 + 2 + 3 * gfs::ID_SIZE + 3 * sizeof(uint64_t) + sizeof(uint32_t);
	const gfs::Bytes cut(whole.begin(), whole.begin() + cut_at);
	CHECK_FALSE(gfs::decode_chain(cut).ok());
}

TEST_CASE("the root's revocations are admitted beyond the capacity others are held to"){
	gfs::RevocationSet set({keys(1).public_key}, 2);
	REQUIRE(set.add(gfs::revoke(keys(9), 1)).ok());
	REQUIRE(set.add(gfs::revoke(keys(9), 2)).ok());
	CHECK_FALSE(set.add(gfs::revoke(keys(9), 3)).ok());
	for (uint64_t serial = 1; serial <= 5; ++serial){
		REQUIRE(set.add(gfs::revoke(keys(1), serial)).ok());
	}
	CHECK(set.entries().size() == 7);
	gfs::RevocationSet flood({}, 2);
	REQUIRE(flood.add(gfs::revoke(keys(8), 1)).ok());
	REQUIRE(flood.add(gfs::revoke(keys(1), 5)).ok());
	CHECK_FALSE(join(set, flood));  // keys(8)'s entry would be a third bounded one
	CHECK(set.entries().size() == 7);
	gfs::RevocationSet roots({}, 2);
	REQUIRE(roots.add(gfs::revoke(keys(1), 6)).ok());
	REQUIRE(roots.add(gfs::revoke(keys(1), 7)).ok());
	REQUIRE(join(set, roots));
	CHECK(set.entries().size() == 9);
	// every founder's revocations pass the capacity, not only the first one's
	gfs::RevocationSet two({keys(1).public_key, keys(2).public_key}, 1);
	for (uint64_t serial = 1; serial <= 3; ++serial){
		REQUIRE(two.add(gfs::revoke(keys(2), serial)).ok());
	}
	REQUIRE(two.add(gfs::revoke(keys(9), 1)).ok());
	CHECK_FALSE(two.add(gfs::revoke(keys(9), 2)).ok());
}
