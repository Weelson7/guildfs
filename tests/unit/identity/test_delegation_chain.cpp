// directed rejections for DelegationChain (Roadmap P1): every way a chain can be wrong is refused,
// and the refusal says which certificate failed and why
#include <doctest/doctest.h>

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "identity/delegation_chain/delegation_chain.hpp"
#include "support/certificates.hpp"
#include "support/fixtures.hpp"

using gfs::test::ADMIN;
using gfs::test::ALL_CAPABILITIES;
using gfs::test::certificate_for;
using gfs::test::delegate;
using gfs::test::keys;
using gfs::test::READ;
using gfs::test::WRITE;

namespace{

constexpr gfs::LayerId LAYER{1};

// a guild rooted at keys(1) with layers 1 and 2: keys(2) administers layer 1 and delegates
// READ | WRITE to keys(3)
struct Guild{
	gfs::KeyPair root = keys(1);
	gfs::KeyPair admin = keys(2);
	gfs::KeyPair member = keys(3);
	gfs::RevocationSet revocations;
	uint64_t now = gfs::test::NOW;
	gfs::DelegationChain backend{gfs::test::roots(root.public_key), revocations, [this] { return now; }};

	gfs::Certificate root_certificate() const{
		return gfs::test::root_certificate(root, {LAYER, gfs::LayerId{2}});
	}
	gfs::Certificate admin_certificate(uint16_t capabilities = ALL_CAPABILITIES, uint8_t depth = 2) const{
		return delegate(
			root, certificate_for(admin.public_key, root.public_key,
		                          {{.layer = LAYER, .capabilities = capabilities, .max_depth = depth}}, 10));
	}
	gfs::Certificate member_certificate(uint16_t capabilities = READ | WRITE) const{
		return delegate(
			admin, certificate_for(member.public_key, root.public_key,
		                           {{.layer = LAYER, .capabilities = capabilities, .max_depth = 0}}, 20));
	}
	std::vector<gfs::Certificate> chain() const{
		return {member_certificate(), admin_certificate(), root_certificate()};
	}

	gfs::Result<void> ask(const std::vector<gfs::Certificate> &certificates,
	                      gfs::Capability capability = gfs::Capability::write,
	                      gfs::LayerId layer = LAYER) const{
		return backend.authorize(gfs::test::credential(certificates.front().subject, certificates), layer,
		                         capability);
	}
};

// `r` must be a refusal that names `reason`
void refused(const gfs::Result<void> &r, const std::string &reason){
	REQUIRE_FALSE(r.ok());
	CAPTURE(r.error().message);
	CHECK(r.error().message.find(reason) != std::string::npos);
	CHECK(r.error().message.find("delegation_chain: peer ") == 0);
}

}  // namespace

TEST_CASE("a valid chain grants exactly what its leaf holds"){
	const Guild g;
	CHECK(g.ask(g.chain()).ok());
	CHECK(g.ask(g.chain(), gfs::Capability::read).ok());
	refused(g.ask(g.chain(), gfs::Capability::remove), "certificate 20 from peer");
	refused(g.ask(g.chain(), gfs::Capability::read, gfs::LayerId{2}), "does not grant it");
	CHECK(g.ask({g.root_certificate()}, gfs::Capability::admin, gfs::LayerId{2}).ok());
}

TEST_CASE("certificates are valid only between not_before and not_after"){
	Guild g;
	g.now = gfs::test::VALID_UNTIL;
	CHECK(g.ask(g.chain()).ok());
	g.now = gfs::test::VALID_UNTIL + 1;
	refused(g.ask(g.chain()), "expired");
	std::vector<gfs::Certificate> early = g.chain();
	early[1].not_before_us = gfs::test::NOW + 1;
	gfs::issue(early[1], g.root);
	g.now = gfs::test::NOW;
	refused(g.ask(early), "certificate 10 from peer " + gfs::short_hex(g.root.public_key) + " to peer " +
	                          gfs::short_hex(g.admin.public_key) + ": not valid yet");
}

TEST_CASE("asked about another time, a chain is judged by its validity then, not now"){
	Guild g;
	g.now = gfs::test::VALID_UNTIL + 1;
	const gfs::Credential who = gfs::test::credential(g.member.public_key, g.chain());
	CHECK(g.backend.authorize_at(who, LAYER, gfs::Capability::write, gfs::test::NOW).ok());
	refused(g.backend.authorize_at(who, LAYER, gfs::Capability::write, gfs::test::VALID_UNTIL + 1),
	        "expired");
	REQUIRE(g.revocations.add(gfs::revoke(g.root, 10)).ok());
	refused(g.backend.authorize_at(who, LAYER, gfs::Capability::write, gfs::test::NOW), "revoked");
}

TEST_CASE("a revoked certificate, leaf or intermediate, is refused once the revocation arrives"){
	Guild g;
	CHECK(g.ask(g.chain()).ok());
	REQUIRE(g.revocations.add(gfs::revoke(g.root, 10)).ok());
	refused(g.ask(g.chain()), "certificate 10 from peer " + gfs::short_hex(g.root.public_key));
	Guild h;
	REQUIRE(h.revocations.add(gfs::revoke(h.admin, 20)).ok());
	refused(h.ask(h.chain()), "revoked");
}

TEST_CASE("a revocation counts from its time: what was signed before holds, a time ahead waits"){
	Guild g;
	const gfs::Credential who = gfs::test::credential(g.member.public_key, g.chain());
	const uint64_t at = gfs::test::NOW + 1000;
	REQUIRE(g.revocations.add(gfs::revoke(g.admin, 20, at)).ok());
	// not yet: the member is on its way out and still served, verified and then from the cache
	CHECK(g.ask(g.chain()).ok());
	CHECK(g.ask(g.chain()).ok());
	g.now = at;
	refused(g.ask(g.chain()), "revoked");
	// what it signed before still counts, what it signs from then on does not
	CHECK(g.backend.authorize_at(who, LAYER, gfs::Capability::write, at - 1).ok());
	refused(g.backend.authorize_at(who, LAYER, gfs::Capability::write, at), "revoked");
	// a cached chain learns of an earlier time
	g.now = gfs::test::NOW;
	CHECK(g.ask(g.chain()).ok());
	REQUIRE(g.revocations.add(gfs::revoke(g.admin, 20, gfs::test::NOW)).ok());
	refused(g.ask(g.chain()), "revoked");
}

TEST_CASE("a founder revokes a member whoever invited it; nobody else's entry counts"){
	Guild g;
	REQUIRE(g.revocations.add(gfs::revoke(keys(9), 20)).ok());   // a stranger's
	REQUIRE(g.revocations.add(gfs::revoke(g.member, 20)).ok());  // the member's own
	CHECK(g.ask(g.chain()).ok());
	REQUIRE(g.revocations.add(gfs::revoke(g.root, 20, gfs::test::NOW + 5)).ok());
	CHECK(g.ask(g.chain()).ok());
	g.now = gfs::test::NOW + 5;
	refused(g.ask(g.chain()), "certificate 20 from peer " + gfs::short_hex(g.admin.public_key));
	// a founder's own certificate ends the chains: an entry of its serial by another founder,
	// which names that founder itself, takes nothing from it
	Guild two;
	const gfs::KeyPair other = keys(7);
	const gfs::DelegationChain both(
		{gfs::test::roots(two.root.public_key).guild, {two.root.public_key, other.public_key}},
		two.revocations, [] { return gfs::test::NOW; });
	const gfs::Credential who = gfs::test::credential(two.member.public_key, two.chain());
	REQUIRE(two.revocations.add(gfs::revoke(other, two.root_certificate().serial)).ok());
	CHECK(both.authorize(who, LAYER, gfs::Capability::write).ok());
	REQUIRE(two.revocations.add(gfs::revoke(other, 10)).ok());  // the admin's, by the other founder
	refused(both.authorize(who, LAYER, gfs::Capability::write), "revoked");
}

TEST_CASE("forged and tampered certificates are refused"){
	const Guild g;
	std::vector<gfs::Certificate> forged = g.chain();
	forged[1] = g.admin_certificate();
	gfs::issue(forged[1], keys(9));
	forged[1].issuer = g.root.public_key;
	refused(g.ask(forged), "invalid signature");

	std::vector<gfs::Certificate> tampered = g.chain();
	tampered[0].grants[0].capabilities = static_cast<uint16_t>(READ | WRITE | gfs::test::ADMIN);
	refused(g.ask(tampered), "invalid signature");

	std::vector<gfs::Certificate> fake_root = g.chain();
	fake_root[2].grants.push_back({.layer = {5}, .capabilities = READ, .max_depth = 1});
	refused(g.ask(fake_root, gfs::Capability::read, gfs::LayerId{1}), "invalid signature");
}

TEST_CASE("a chain from another guild's root is refused"){
	const Guild g;
	const gfs::KeyPair other = keys(8);
	const std::vector<gfs::Certificate> foreign{
		delegate(other, certificate_for(g.member.public_key, other.public_key,
	                                    {{.layer = LAYER, .capabilities = WRITE, .max_depth = 0}}, 1)),
		gfs::test::root_certificate(other, {LAYER})};
	refused(g.ask(foreign), "belongs to another guild");
}

TEST_CASE("the credential must carry a well-formed chain whose leaf is its subject"){
	const Guild g;
	refused(g.backend.authorize({.subject = g.member.public_key, .proof = {}}, LAYER, gfs::Capability::read),
	        "no certificate chain");
	refused(
		g.backend.authorize({.subject = g.member.public_key, .proof = gfs::Bytes{std::byte{1}, std::byte{1}}},
	                        LAYER, gfs::Capability::read),
		"malformed");
	refused(g.backend.authorize(gfs::test::credential(keys(7).public_key, g.chain()), LAYER,
	                            gfs::Capability::read),
	        "the chain's leaf names peer " + gfs::short_hex(g.member.public_key));
}

TEST_CASE("a chain missing a link is refused"){
	const Guild g;
	refused(g.ask({g.member_certificate(), g.root_certificate()}), "the issuer's certificate is missing");
	refused(g.ask({g.member_certificate(), g.admin_certificate()}), "the issuer's certificate is missing");
}

TEST_CASE("a link granting more than its issuer may delegate is refused"){
	const Guild g;
	const uint16_t read_write = READ | WRITE;
	// the admin holds READ | WRITE | ADMIN only, and delegates REMOVE too
	refused(g.ask({g.member_certificate(static_cast<uint16_t>(read_write | 4U)),
	               g.admin_certificate(static_cast<uint16_t>(read_write | ADMIN)), g.root_certificate()}),
	        "grants more than its issuer may delegate");
	// without ADMIN the admin may not delegate at all
	refused(g.ask({g.member_certificate(), g.admin_certificate(read_write), g.root_certificate()}),
	        "certificate 20 from peer " + gfs::short_hex(g.admin.public_key) + " to peer " +
	            gfs::short_hex(g.member.public_key) + ": grants more");
	// with max_depth 0, nor may it
	refused(g.ask({g.member_certificate(), g.admin_certificate(ALL_CAPABILITIES, 0), g.root_certificate()}),
	        "grants more than its issuer may delegate");
	// a grant in a layer the issuer holds nothing in
	const gfs::Certificate other_layer =
		delegate(g.admin, certificate_for(g.member.public_key, g.root.public_key,
	                                      {{.layer = LAYER, .capabilities = READ, .max_depth = 0},
	                                       {.layer = {2}, .capabilities = READ, .max_depth = 0}},
	                                      21));
	refused(g.ask({other_layer, g.admin_certificate(), g.root_certificate()}, gfs::Capability::read),
	        "grants more than its issuer may delegate");
	// a depth equal to the issuer's
	const gfs::Certificate deep =
		delegate(g.admin, certificate_for(g.member.public_key, g.root.public_key,
	                                      {{.layer = LAYER, .capabilities = READ, .max_depth = 2}}, 22));
	refused(g.ask({deep, g.admin_certificate(), g.root_certificate()}, gfs::Capability::read),
	        "grants more than its issuer may delegate");
}

TEST_CASE("a chain of MAX_DELEGATION_DEPTH delegations is accepted"){
	const Guild g;
	std::vector<gfs::Certificate> chain{g.root_certificate()};
	gfs::KeyPair issuer = g.root;
	for (uint8_t n = 1; n <= gfs::MAX_DELEGATION_DEPTH; ++n){
		const gfs::KeyPair subject = keys(static_cast<uint8_t>(100 + n));
		const auto depth = static_cast<uint8_t>(gfs::MAX_DELEGATION_DEPTH - n);
		chain.insert(
			chain.begin(),
			delegate(issuer,
		             certificate_for(subject.public_key, g.root.public_key,
		                             {{.layer = LAYER, .capabilities = ALL_CAPABILITIES, .max_depth = depth}},
		                             n)));
		issuer = subject;
	}
	REQUIRE(chain.size() == gfs::MAX_CHAIN_CERTIFICATES);
	CHECK(g.ask(chain, gfs::Capability::relay).ok());
}

TEST_CASE("concurrent requests share the signature cache safely"){
	const Guild g;
	const std::vector<gfs::Certificate> chain = g.chain();
	std::atomic<int> granted{0};
	std::vector<std::thread> threads;
	threads.reserve(4);
	for (int t = 0; t < 4; ++t){
		threads.emplace_back([&]{
			for (int i = 0; i < 50; ++i){
				granted += g.ask(chain).ok() ? 1 : 0;
			}
		});
	}
	for (std::thread &t : threads){
		t.join();
	}
	CHECK(granted == 200);
}

TEST_CASE("a cached chain still answers each request on its own grants"){
	const Guild g;
	const std::vector<gfs::Certificate> chain = g.chain();
	REQUIRE(g.ask(chain).ok());
	CHECK(g.ask(chain).ok());
	CHECK(g.ask(chain, gfs::Capability::read).ok());
	refused(g.ask(chain, gfs::Capability::remove), "does not grant it");
	refused(g.ask(chain, gfs::Capability::read, gfs::LayerId{2}), "does not grant it");
	refused(
		g.backend.authorize(gfs::test::credential(keys(7).public_key, chain), LAYER, gfs::Capability::read),
		"the chain's leaf names peer " + gfs::short_hex(g.member.public_key));
}

TEST_CASE("a cached chain does not outlive its certificates' validity or revocation"){
	Guild g;
	REQUIRE(g.ask(g.chain()).ok());
	g.now = gfs::test::VALID_UNTIL + 1;
	refused(g.ask(g.chain()), "expired");
	g.now = gfs::test::NOW;
	REQUIRE(g.revocations.add(gfs::revoke(keys(9), 1)).ok());
	CHECK(g.ask(g.chain()).ok());
	REQUIRE(g.revocations.add(gfs::revoke(g.admin, 20)).ok());
	refused(g.ask(g.chain()), "revoked");

	Guild h;
	std::vector<gfs::Certificate> early = h.chain();
	early[1].not_before_us = gfs::test::NOW;
	gfs::issue(early[1], h.root);
	REQUIRE(h.ask(early).ok());
	h.now = gfs::test::NOW - 1;
	refused(h.ask(early), "not valid yet");
}

TEST_CASE("a guild with two founders admits chains from either, and from no other key"){
	const Guild g;
	const gfs::KeyPair second = keys(7);
	const gfs::RevocationSet none;
	const gfs::DelegationChain both(
		{gfs::guild_of(g.root.public_key), {g.root.public_key, second.public_key}}, none,
		[] { return gfs::test::NOW; });
	// the second founder's own certificate, in the guild the first one named
	const gfs::Certificate own =
		delegate(second, certificate_for(second.public_key, g.root.public_key,
	                                     {{.layer = LAYER,
	                                       .capabilities = ALL_CAPABILITIES,
	                                       .max_depth = static_cast<uint8_t>(gfs::MAX_DELEGATION_DEPTH)}},
	                                     0));
	const gfs::Certificate invited =
		delegate(second, certificate_for(keys(8).public_key, g.root.public_key,
	                                     {{.layer = LAYER, .capabilities = READ, .max_depth = 0}}, 30));
	const gfs::Credential who = gfs::test::credential(keys(8).public_key, {invited, own});
	CHECK(both.authorize(who, LAYER, gfs::Capability::read).ok());
	CHECK(both.authorize(gfs::test::credential(g.member.public_key, g.chain()), LAYER, gfs::Capability::write)
	          .ok());
	// to a guild that does not name it a founder, a key that signs itself is nobody
	CHECK_FALSE(g.backend.authorize(who, LAYER, gfs::Capability::read).ok());
}

TEST_CASE("a full chain cache starts over and keeps answering"){
	const Guild g;
	const gfs::DelegationChain small(
		gfs::test::roots(g.root.public_key), g.revocations, [] { return gfs::test::NOW; }, 1);
	const std::vector<gfs::Certificate> member = g.chain();
	const std::vector<gfs::Certificate> admin{g.admin_certificate(), g.root_certificate()};
	for (int round = 0; round < 3; ++round){
		for (const auto &chain : {member, admin}){
			CHECK(small
			          .authorize(gfs::test::credential(chain.front().subject, chain), LAYER,
			                     gfs::Capability::read)
			          .ok());
		}
	}
}

TEST_CASE("a chain carrying a certificate its path does not use is refused"){
	const Guild g;
	std::vector<gfs::Certificate> padded = g.chain();
	// unsigned and unrelated: never checked by the walk, so it must not be accepted alongside it
	padded.push_back(certificate_for(keys(9).public_key, g.root.public_key,
	                                 {{.layer = LAYER, .capabilities = READ, .max_depth = 0}}, 99));
	refused(g.ask(padded), "certificates its path does not use");
	CHECK(g.ask(g.chain()).ok());
}

TEST_CASE("signatures are checked from the root down"){
	const Guild g;
	// both the leaf and the admin certificate are forged, the error names the one nearest the root
	std::vector<gfs::Certificate> chain = g.chain();
	gfs::issue(chain[0], keys(9));
	chain[0].issuer = g.admin.public_key;
	gfs::issue(chain[1], keys(9));
	chain[1].issuer = g.root.public_key;
	refused(g.ask(chain), "certificate 10 from peer " + gfs::short_hex(g.root.public_key));
}

TEST_CASE("a revocation made while other threads verify the chain is applied once they are done"){
	Guild g;
	const std::vector<gfs::Certificate> chain = g.chain();
	std::vector<std::thread> verifiers;
	verifiers.reserve(4);
	std::atomic<bool> go{false};
	for (int t = 0; t < 4; ++t){
		verifiers.emplace_back([&]{
			while (!go){
				std::this_thread::yield();
			}
			for (int i = 0; i < 200; ++i){
				(void)g.ask(chain);
			}
		});
	}
	go = true;
	CHECK(g.revocations.add(gfs::revoke(g.admin, 20)).ok());  // the member's certificate
	for (std::thread &t : verifiers){
		t.join();
	}
	refused(g.ask(chain), "revoked");
}
