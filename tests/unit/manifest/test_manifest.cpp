#include <doctest/doctest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "manifest/manifest.hpp"
#include "support/fixtures.hpp"
#include "wire/bytes.hpp"

using gfs::test::keys;

namespace{

// manifests are equal when their encodings are: the encoding covers every field
bool same(const gfs::Manifest &a, const gfs::Manifest &b){
	return gfs::encode_manifest(a) == gfs::encode_manifest(b);
}

// signs as keys(author), with a stand-in chain: this module only carries chains
void sign(gfs::Manifest &m, uint8_t author){
	const gfs::KeyPair key = keys(author);
	gfs::sign_manifest(m, {.key = &key, .proof = gfs::test::text("chain " + std::to_string(author))});
}

// approves as keys(approver), at `at_us`, with no chain
gfs::Result<void> approve(gfs::Manifest &m, uint8_t approver, uint64_t at_us = 7){
	const gfs::KeyPair key = keys(approver);
	return gfs::approve(m, {.key = &key, .proof = {}}, at_us);
}

// every approver with a valid signature counts
gfs::Result<void> check(const gfs::Manifest &m, uint32_t required){
	return gfs::check_approvals(m, required, [](const gfs::Approval &) { return gfs::Result<void>{}; });
}

// `encoded` with its chain `chain` one byte longer, length prefix included (two varint bytes)
gfs::Bytes longer_chain(const gfs::Bytes &encoded, const gfs::Bytes &chain){
	const auto at = std::search(encoded.begin(), encoded.end(), chain.begin(), chain.end());
	gfs::Bytes out(encoded.begin(), at - 2);
	gfs::Writer(out).varint(chain.size() + 1);
	out.push_back(std::byte{1});
	out.insert(out.end(), at, encoded.end());
	return out;
}

// the bytes of one approval with no chain: key, time, chain length, signature
constexpr size_t ONE_APPROVAL = gfs::ID_SIZE + sizeof(uint64_t) + 1 + gfs::SIGNATURE_SIZE;

}  // namespace

namespace{

gfs::Manifest sample_file(){
	gfs::Manifest m;
	m.path = "photos/2026/lake.jpg";
	m.version = 3;
	m.storage_class = gfs::StorageClass::archive;
	m.redundancy = {.kind = gfs::RedundancyKind::replication, .data_units = 3, .parity_units = 0};
	m.codec_id = 0;
	for (uint8_t s = 0; s < 2; ++s){
		gfs::SegmentRecord record{.plain_bytes = 300U + s,
		                          .stored_bytes = 300U + s,
		                          .plaintext_hash = gfs::hash_bytes(gfs::test::pattern(300U + s)),
		                          .key = s == 0 ? gfs::Bytes{} : gfs::test::text("wrapped key"),
		                          .unit_ids = {},
		                          .holders = {}};
		for (uint8_t u = 0; u < 3; ++u){
			record.unit_ids.push_back(gfs::unit_id(gfs::test::pattern(10, u)));
			record.holders.push_back(gfs::test::peer(static_cast<uint8_t>(u + 1)));
		}
		m.segments.push_back(record);
	}
	m.timestamp_us = 1'700'000'000'000'000;
	sign(m, 1);
	return m;
}

gfs::Manifest sample_tombstone(){
	gfs::Manifest m;
	m.kind = gfs::ManifestKind::tombstone;
	m.path = "vault/keys.txt";
	m.version = 9;
	m.storage_class = gfs::StorageClass::critical;
	m.retention_s = 90ULL * 24 * 3600;
	m.timestamp_us = 5;
	sign(m, 1);
	return m;
}

}  // namespace

TEST_CASE("manifests and tombstones round-trip byte for byte"){
	gfs::Manifest tombstone = sample_tombstone();
	REQUIRE(approve(tombstone, 2).ok());
	REQUIRE(approve(tombstone, 3).ok());
	for (const gfs::Manifest &m : {sample_file(), tombstone}){
		const gfs::Bytes encoded = gfs::encode_manifest(m);
		const auto decoded = gfs::decode_manifest(encoded);
		REQUIRE(decoded.ok());
		CHECK(same(decoded.value(), m));
		CHECK(gfs::encode_manifest(decoded.value()) == encoded);
		CHECK(gfs::signed_by_author(decoded.value()));
	}
}

TEST_CASE("changing any signed field invalidates the author's signature"){
	const gfs::Manifest original = sample_file();
	std::vector<gfs::Manifest> changed(8, original);
	changed[0].path = "photos/2026/lake.png";
	changed[1].version = 4;
	changed[2].storage_class = gfs::StorageClass::critical;
	changed[3].segments[1].unit_ids[2] = gfs::unit_id(gfs::Bytes{});
	changed[4].segments[0].key = gfs::test::text("k");
	changed[5].author = keys(2).public_key;
	changed[6].author_proof = gfs::test::text("another chain");
	changed[7].layer = gfs::LayerId{1};
	for (const gfs::Manifest &m : changed){
		CHECK_FALSE(gfs::signed_by_author(m));
	}
	gfs::Manifest approved = original;
	REQUIRE(approve(approved, 2).ok());
	CHECK(gfs::signed_by_author(approved));
}

TEST_CASE("a Critical deletion needs enough distinct, valid approvals"){
	gfs::Manifest m = sample_tombstone();
	CHECK(check(m, 0).ok());
	REQUIRE(approve(m, 2).ok());
	REQUIRE(approve(m, 2).ok());  // replaces the first: one approval per approver
	CHECK(m.approvals.size() == 1);
	const auto one = check(m, 2);
	REQUIRE_FALSE(one.ok());
	CHECK(one.error().message.find("1 distinct valid approvers, 2 required") != std::string::npos);
	REQUIRE(approve(m, 3).ok());
	CHECK(check(m, 2).ok());

	// a junk approval added by a relay is ignored, not allowed to block the deletion
	gfs::Manifest padded = m;
	REQUIRE(approve(padded, 4).ok());
	padded.approvals.back().signature[0] ^= 1U;
	CHECK(check(padded, 2).ok());
	CHECK(check(padded, 3).error().message.find("invalid signature") != std::string::npos);

	gfs::Manifest other_version = m;
	other_version.version += 1;
	CHECK_FALSE(check(other_version, 1).ok());

	// an approval's time is signed, who is entitled is the caller's answer
	gfs::Manifest moved = m;
	moved.approvals[0].timestamp_us += 1;
	CHECK_FALSE(check(moved, 2).ok());
	gfs::Manifest swapped = m;  // an approval's chain is signed with it
	swapped.approvals[0].proof = gfs::test::text("another chain");
	CHECK_FALSE(check(swapped, 2).ok());
	const gfs::PeerId three = keys(3).public_key;
	const auto only_three = [&](const gfs::Approval &a){
		return a.approver == three ? gfs::Result<void>{} : gfs::Error{"not an approver"};
	};
	CHECK(gfs::check_approvals(m, 1, only_three).ok());
	CHECK(gfs::count_approvals(m, only_three) == 1);
	const auto refused = gfs::check_approvals(m, 2, only_three);
	REQUIRE_FALSE(refused.ok());
	CHECK(refused.error().message.find("not an approver") != std::string::npos);
}

TEST_CASE("chains travel with the author and each approver, bounded in size"){
	gfs::Manifest m = sample_tombstone();
	const gfs::KeyPair approver = keys(2);
	REQUIRE(gfs::approve(m, {.key = &approver, .proof = gfs::test::text("approver chain")}, 9).ok());
	const auto decoded = gfs::decode_manifest(gfs::encode_manifest(m));
	REQUIRE(decoded.ok());
	CHECK(decoded.value().author_proof == gfs::test::text("chain 1"));
	CHECK(decoded.value().approvals[0].proof == gfs::test::text("approver chain"));
	CHECK(decoded.value().approvals[0].timestamp_us == 9);
	// a chain of MAX_CHAIN_BYTES is the longest that decodes, whichever signer carries it
	const gfs::Bytes longest(gfs::MAX_CHAIN_BYTES, std::byte{1});
	const gfs::KeyPair author = keys(1);
	gfs::Manifest long_author = sample_file();
	gfs::sign_manifest(long_author, {.key = &author, .proof = longest});
	gfs::Manifest long_approval = sample_tombstone();
	REQUIRE(gfs::approve(long_approval, {.key = &approver, .proof = longest}, 9).ok());
	for (const gfs::Manifest &signed_long : {long_author, long_approval}){
		const gfs::Bytes good = gfs::encode_manifest(signed_long);
		CHECK(gfs::decode_manifest(good).ok());
		CHECK_FALSE(gfs::decode_manifest(longer_chain(good, longest)).ok());
	}
}

TEST_CASE("approvals out of key order, and oversized segments, are malformed"){
	gfs::Manifest m = sample_tombstone();
	REQUIRE(approve(m, 2).ok());
	REQUIRE(approve(m, 3).ok());
	std::swap(m.approvals[0], m.approvals[1]);
	CHECK_FALSE(gfs::decode_manifest(gfs::encode_manifest(m)).ok());
	gfs::Manifest big = sample_file();
	big.segments[0].plain_bytes = gfs::SEGMENT_SIZE + 1;
	CHECK_FALSE(gfs::decode_manifest(gfs::encode_manifest(big)).ok());
	big = sample_file();
	big.segments[0].stored_bytes = gfs::MAX_FRAME_BYTES + 1;
	CHECK_FALSE(gfs::decode_manifest(gfs::encode_manifest(big)).ok());
}

TEST_CASE("malformed manifests are rejected"){
	const gfs::Bytes good = gfs::encode_manifest(sample_file());
	auto with = [&](size_t offset, uint8_t value){
		gfs::Bytes b = good;
		b[offset] = std::byte{value};
		return b;
	};
	const gfs::Bytes truncated(good.begin(), good.end() - 1);
	gfs::Bytes trailing = good;
	trailing.push_back(std::byte{0});
	// offsets: format, kind, layer (4 bytes), path length (1 byte) and path, version (1 byte), then
	// the class bytes
	const size_t after_path = 7 + sample_file().path.size();
	const size_t storage_class = after_path + 1;
	const size_t units = storage_class + 2;
	const size_t parity = units + 1;
	const size_t segment_count = parity + 2;  // after the codec
	const size_t first_index = segment_count + 1;
	for (const gfs::Bytes &bad :
	     {gfs::Bytes{}, with(0, uint8_t{gfs::MANIFEST_FORMAT - 1}),
	      with(0, uint8_t{gfs::MANIFEST_FORMAT + 1}), with(1, 2), with(storage_class, 3),
	      with(storage_class + 1, 2), with(units, 0), with(units, 2), with(parity, 1),
	      with(segment_count, 0xFF), with(first_index, 1), truncated, trailing}){
		CHECK_FALSE(gfs::decode_manifest(bad).ok());
	}
	CHECK(gfs::decode_manifest(trailing).error().message.find("malformed at byte") != std::string::npos);
}

TEST_CASE("a tombstone has a retention period and no segments; a file has neither"){
	gfs::Manifest file_with_retention = sample_file();
	file_with_retention.retention_s = 1;
	gfs::Manifest tombstone_without = sample_tombstone();
	tombstone_without.retention_s = 0;
	gfs::Manifest tombstone_with_segments = sample_tombstone();
	tombstone_with_segments.segments = sample_file().segments;
	tombstone_with_segments.redundancy.data_units = 3;
	gfs::Manifest too_many_approvals = sample_tombstone();
	for (uint8_t a = 0; a < gfs::MAX_APPROVALS; ++a){
		REQUIRE(approve(too_many_approvals, a).ok());
	}
	gfs::Bytes over = gfs::encode_manifest(too_many_approvals);
	const size_t count_at = over.size() - (gfs::MAX_APPROVALS * ONE_APPROVAL) - 1;
	over[count_at] = static_cast<std::byte>(gfs::MAX_APPROVALS + 1);
	for (const gfs::Manifest &m : {file_with_retention, tombstone_without, tombstone_with_segments}){
		CHECK_FALSE(gfs::decode_manifest(gfs::encode_manifest(m)).ok());
	}
	CHECK(gfs::decode_manifest(gfs::encode_manifest(too_many_approvals)).ok());
	CHECK_FALSE(gfs::decode_manifest(over).ok());
	// a full list refuses a new approver, but an approver already there may sign again
	CHECK(approve(too_many_approvals, 200).error().message.find("already carries") != std::string::npos);
	CHECK(approve(too_many_approvals, 0).ok());
	gfs::Manifest last = sample_file();
	last.version = UINT64_MAX;
	sign(last, 1);
	CHECK_FALSE(gfs::decode_manifest(gfs::encode_manifest(last)).ok());
}

TEST_CASE("erasure specs carry parity units"){
	gfs::Manifest m = sample_file();
	m.redundancy = {.kind = gfs::RedundancyKind::erasure, .data_units = 4, .parity_units = 2};
	CHECK(gfs::unit_count(m.redundancy) == 6);
	for (gfs::SegmentRecord &s : m.segments){
		s.unit_ids.resize(6);
		s.holders.resize(6);
	}
	sign(m, 1);
	const auto decoded = gfs::decode_manifest(gfs::encode_manifest(m));
	REQUIRE(decoded.ok());
	CHECK(same(decoded.value(), m));
}

TEST_CASE("well-laid-out but inconsistent manifests are rejected"){
	gfs::Manifest no_data = sample_file();
	no_data.redundancy.data_units = 0;
	for (gfs::SegmentRecord &s : no_data.segments){
		s.unit_ids.clear();
		s.holders.clear();
	}
	gfs::Manifest replicated_parity = sample_file();
	replicated_parity.redundancy = {
		.kind = gfs::RedundancyKind::replication, .data_units = 2, .parity_units = 1};
	gfs::Manifest erasure_without_parity = sample_file();
	erasure_without_parity.redundancy = {
		.kind = gfs::RedundancyKind::erasure, .data_units = 3, .parity_units = 0};
	CHECK_FALSE(gfs::decode_manifest(gfs::encode_manifest(no_data)).ok());
	CHECK_FALSE(gfs::decode_manifest(gfs::encode_manifest(replicated_parity)).ok());
	gfs::Manifest too_many_units = sample_tombstone();  // no segments, so no unit hashes to carry
	too_many_units.redundancy = {
		.kind = gfs::RedundancyKind::erasure, .data_units = 200, .parity_units = 100};
	CHECK_FALSE(gfs::decode_manifest(gfs::encode_manifest(too_many_units)).ok());
	// replicas whose segments would not fit in memory together are refused, the most that fit are not
	gfs::Manifest replicas = sample_tombstone();
	replicas.redundancy = {.kind = gfs::RedundancyKind::replication,
	                       .data_units = static_cast<uint8_t>(gfs::MAX_REPLICAS),
	                       .parity_units = 0};
	CHECK(gfs::decode_manifest(gfs::encode_manifest(replicas)).ok());
	replicas.redundancy.data_units += 1;
	CHECK(gfs::decode_manifest(gfs::encode_manifest(replicas)).error().message.find("breaks a rule") !=
	      std::string::npos);
	CHECK(gfs::decode_manifest(gfs::encode_manifest(erasure_without_parity)).ok());
}

TEST_CASE("segment counts beyond the limit or the input are rejected before allocating"){
	const gfs::Manifest m = sample_file();
	const gfs::Bytes good = gfs::encode_manifest(m);
	const size_t count_at = 7 + m.path.size() + 6;  // as in the case above
	for (const uint64_t count : {uint64_t{100}, uint64_t{gfs::MAX_SEGMENTS + 1}}){
		gfs::Bytes bad(good.begin(), good.begin() + static_cast<std::ptrdiff_t>(count_at));
		gfs::Writer w(bad);
		w.varint(count);
		bad.insert(bad.end(), good.begin() + static_cast<std::ptrdiff_t>(count_at + 1), good.end());
		CHECK_FALSE(gfs::decode_manifest(bad).ok());
	}
	gfs::Manifest tombstone = sample_tombstone();
	REQUIRE(approve(tombstone, 2).ok());
	REQUIRE(approve(tombstone, 3).ok());
	const gfs::Bytes approved = gfs::encode_manifest(tombstone);
	const gfs::Bytes cut(approved.begin(), approved.end() - static_cast<std::ptrdiff_t>(ONE_APPROVAL + 10));
	CHECK_FALSE(gfs::decode_manifest(cut).ok());
}
