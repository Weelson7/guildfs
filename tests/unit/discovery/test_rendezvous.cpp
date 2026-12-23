// Rendezvous beyond the discovery conformance suite: signed member records in a control plane,
// what a refresh keeps, and how records that lie or do not decode are left out
#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <vector>

#include "control/local_store/local_store.hpp"
#include "discovery/rendezvous/rendezvous.hpp"
#include "discovery/static_address_book/static_address_book.hpp"
#include "identity/flat_acl/flat_acl.hpp"
#include "support/fixtures.hpp"
#include "support/refusing.hpp"
#include "wire/bytes.hpp"

namespace{

constexpr gfs::LayerId LAYER{0};

uint16_t caps(std::initializer_list<gfs::Capability> list){
	uint16_t out = 0;
	for (const gfs::Capability c : list){
		out = static_cast<uint16_t>(out | static_cast<uint16_t>(c));
	}
	return out;
}

// keys(1) stores, keys(2) keeps, keys(3) only reads
const gfs::FlatAcl ACL(std::vector<gfs::AclEntry>{
	{.subject = gfs::test::keys(1).public_key,
     .layer = LAYER,
     .capabilities = caps({gfs::Capability::store_plaintext})},
	{.subject = gfs::test::keys(2).public_key,
     .layer = LAYER,
     .capabilities = caps({gfs::Capability::store_plaintext, gfs::Capability::keeper})},
	{.subject = gfs::test::keys(3).public_key,
     .layer = LAYER,
     .capabilities = caps({gfs::Capability::read})}});

gfs::Announcement member(uint16_t port, bool keeper, uint64_t at){
	return gfs::Announcement{
		.id = {},
		.domains = {1, 2, 3},
		.capacity_bytes = 1000,
		.keeper = keeper,
		.addresses = {{.kind = gfs::PathKind::direct, .host = "10.0.0.1", .port = port, .relay = {}}},
		.timestamp_us = at,
		.proof = {},
		.signature = {}};
}

// the member records in `control`, checked by `identity`, as the app hands them to rendezvous
gfs::MemberRecords records(gfs::IControlPlaneBackend &control, const gfs::IIdentityBackend &identity = ACL){
	return {.read = [&control](gfs::ByteView prefix) -> gfs::Result<std::vector<gfs::Bytes>>{
				const auto got = control.scan({.prefix = prefix});
				GFS_TRY(got);
				std::vector<gfs::Bytes> values;
				for (const gfs::Scanned &at : got.value().records){
					values.insert(values.end(), at.record.siblings.begin(), at.record.siblings.end());
				}
				return values;
			},
	        .write = [&control](gfs::ByteView key, gfs::ByteView value) -> gfs::Result<void>{
				const auto old = control.get(key);
				return old.ok() ? control.put(key, value, old.value().context) : old.error();
			},
	        .authorize =
	            [&identity](const gfs::Credential &who, gfs::LayerId layer, gfs::Capability capability){
					return identity.authorize(who, layer, capability);
				}};
}

}  // namespace

TEST_CASE("rendezvous: a signed record of a member with the rights it claims is learned"){
	gfs::LocalStore control;
	gfs::Rendezvous r(std::make_unique<gfs::StaticAddressBook>(), LAYER);
	REQUIRE(gfs::Rendezvous::announce(records(control),
	                                  gfs::signed_by(member(7001, false, 1), gfs::test::keys(1)))
	            .ok());
	REQUIRE(
		gfs::Rendezvous::announce(records(control), gfs::signed_by(member(7002, true, 1), gfs::test::keys(2)))
			.ok());
	// a member that claims to keep without the grant, one with no storage right, a forgery
	REQUIRE(
		gfs::Rendezvous::announce(records(control), gfs::signed_by(member(7003, true, 1), gfs::test::keys(1)))
			.ok());
	REQUIRE(gfs::Rendezvous::announce(records(control),
	                                  gfs::signed_by(member(7004, false, 1), gfs::test::keys(3)))
	            .ok());
	gfs::Announcement forged = gfs::signed_by(member(7005, false, 9), gfs::test::keys(1));
	forged.capacity_bytes = 1;
	REQUIRE(control.put(gfs::text_bytes("member/x"), gfs::encode_announcement(forged), {}).ok());
	REQUIRE(control.put(gfs::text_bytes("member/y"), gfs::test::text("junk"), {}).ok());
	const auto members = r.refresh(records(control));
	REQUIRE(members.ok());
	REQUIRE(members.value().size() == 1);  // keys(1)'s second record replaced its first
	CHECK(members.value()[0].id == gfs::test::keys(2).public_key);
	CHECK(r.addresses(gfs::test::keys(2).public_key).at(0).port == 7002);
	CHECK(r.addresses(gfs::test::keys(1).public_key).empty());
}

TEST_CASE("rendezvous: the newest record counts, and a refresh forgets what it no longer says"){
	gfs::LocalStore control;
	gfs::Rendezvous r(std::make_unique<gfs::StaticAddressBook>(), LAYER);
	REQUIRE(gfs::Rendezvous::announce(records(control),
	                                  gfs::signed_by(member(7001, false, 5), gfs::test::keys(1)))
	            .ok());
	REQUIRE(r.refresh(records(control)).ok());
	CHECK(r.addresses(gfs::test::keys(1).public_key).at(0).port == 7001);
	// two concurrent records of one key: the later one counts
	REQUIRE(control
	            .put(gfs::text_bytes("member/z"),
	                 gfs::encode_announcement(gfs::signed_by(member(7009, false, 9), gfs::test::keys(1))), {})
	            .ok());
	REQUIRE(control
	            .put(gfs::text_bytes("member/z"),
	                 gfs::encode_announcement(gfs::signed_by(member(7008, false, 8), gfs::test::keys(1))), {})
	            .ok());
	REQUIRE(r.refresh(records(control)).ok());
	const auto at = r.addresses(gfs::test::keys(1).public_key);
	REQUIRE(at.size() == 1);
	CHECK(at[0].port == 7009);
	// addresses learned otherwise stay, best kind first
	r.learn(gfs::test::keys(1).public_key,
	        {.kind = gfs::PathKind::lan, .host = "192.168.0.9", .port = 1, .relay = {}});
	CHECK(r.addresses(gfs::test::keys(1).public_key).front().kind == gfs::PathKind::lan);
}

TEST_CASE("rendezvous: records round-trip, and a bad address kind or a cut record does not"){
	gfs::Announcement settled = member(7001, true, 3);
	settled.settings = 0x1234'5678'9abc;
	const gfs::Announcement a = gfs::signed_by(settled, gfs::test::keys(2));
	const gfs::Bytes encoded = gfs::encode_announcement(a);
	const auto back = gfs::decode_announcement(encoded);
	REQUIRE(back.ok());
	CHECK(back.value().addresses == a.addresses);
	CHECK(back.value().settings == a.settings);
	CHECK(back.value().signature == a.signature);
	CHECK_FALSE(gfs::decode_announcement(gfs::ByteView(encoded).first(encoded.size() - 1)).ok());
	gfs::Announcement bad = a;
	bad.addresses[0].kind = static_cast<gfs::PathKind>(9);  // NOLINT(*EnumCastOutOfRange): on purpose
	CHECK_FALSE(gfs::decode_announcement(gfs::encode_announcement(bad)).ok());
}

TEST_CASE("rendezvous: a port past 65535, an unreadable store, or one address twice"){
	const gfs::Announcement a = gfs::signed_by(member(7001, false, 3), gfs::test::keys(1));
	gfs::Bytes encoded = gfs::encode_announcement(a);
	gfs::Bytes port;
	gfs::Writer(port).u32(7001);
	const auto at = std::search(encoded.begin(), encoded.end(), port.begin(), port.end());
	REQUIRE(at != encoded.end());
	gfs::Bytes wide;
	gfs::Writer(wide).u32(70'001);
	std::copy(wide.begin(), wide.end(), at);
	CHECK_FALSE(gfs::decode_announcement(encoded).ok());
	// records that cannot be listed or read are an error
	gfs::test::FlakyControl control;
	gfs::Rendezvous r(std::make_unique<gfs::StaticAddressBook>(), LAYER);
	REQUIRE(gfs::Rendezvous::announce(records(control), a).ok());
	control.fail_scan = true;
	CHECK_FALSE(r.refresh(records(control)).ok());
	control.fail_scan = false;
	control.fail_get = true;
	CHECK_FALSE(gfs::Rendezvous::announce(records(control), a).ok());
	CHECK_FALSE(r.refresh(records(control)).ok());
	control.fail_get = false;
	REQUIRE(r.refresh(records(control)).value().size() == 1);
	// an address both configured and announced is listed once
	r.learn(gfs::test::keys(1).public_key, a.addresses[0]);
	CHECK(r.addresses(gfs::test::keys(1).public_key).size() == 1);
}
