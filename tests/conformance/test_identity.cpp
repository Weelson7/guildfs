// IIdentityBackend conformance (Architecture §3, §6): every implementation is listed in
// implementations() and must pass every case unmodified
#include <doctest/doctest.h>

#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "identity/api.hpp"
#include "identity/delegation_chain/delegation_chain.hpp"
#include "identity/flat_acl/flat_acl.hpp"
#include "support/certificates.hpp"
#include "support/fixtures.hpp"

using gfs::test::peer;

namespace{

struct Grant{
	gfs::PeerId subject;
	gfs::LayerId layer;
	uint16_t capabilities = 0;
};

// an implementation configured with `grants`, and the credential it expects for a peer
struct Fixture{
	std::unique_ptr<gfs::IIdentityBackend> backend;
	std::function<gfs::Credential(const gfs::PeerId &)> credential;
};

struct Implementation{
	std::string_view name;
	std::function<Fixture(std::span<const Grant>)> make;
};

Fixture make_flat_acl(std::span<const Grant> grants){
	std::vector<gfs::AclEntry> entries;
	for (const Grant &g : grants){
		entries.push_back(
			gfs::AclEntry{.subject = g.subject, .layer = g.layer, .capabilities = g.capabilities});
	}
	return Fixture{
		.backend = std::make_unique<gfs::FlatAcl>(std::move(entries)),
		.credential = [](const gfs::PeerId &id) { return gfs::Credential{.subject = id, .proof = {}}; }};
}

// the root, keys(200), holds every configured layer and issues each subject one leaf certificate
// with its grants; a subject without grants presents no chain
Fixture make_delegation_chain(std::span<const Grant> grants){
	static const gfs::RevocationSet no_revocations;
	const gfs::KeyPair root = gfs::test::keys(200);
	std::vector<gfs::LayerId> layers;
	std::map<gfs::PeerId, std::vector<gfs::Grant>> held;
	for (const Grant &g : grants){
		layers.push_back(g.layer);
		held[g.subject].push_back({.layer = g.layer, .capabilities = g.capabilities, .max_depth = 0});
	}
	std::map<gfs::PeerId, gfs::Credential> credentials;
	uint64_t serial = 1;
	for (const auto &[subject, subject_grants] : held){
		const std::vector<gfs::Certificate> chain{
			gfs::test::delegate(
				root, gfs::test::certificate_for(subject, root.public_key, subject_grants, serial++)),
			gfs::test::root_certificate(root, layers)};
		credentials[subject] = gfs::test::credential(subject, chain);
	}
	return Fixture{.backend = std::make_unique<gfs::DelegationChain>(
					   gfs::test::roots(root.public_key), no_revocations, [] { return gfs::test::NOW; }),
	               .credential = [credentials](const gfs::PeerId &id){
					   const auto it = credentials.find(id);
					   return it == credentials.end() ? gfs::Credential{.subject = id, .proof = {}}
		                                              : it->second;
				   }};
}

std::vector<Implementation> implementations(){
	return {{"flat_acl", make_flat_acl}, {"delegation_chain", make_delegation_chain}};
}

constexpr auto bit(gfs::Capability c) { return static_cast<uint16_t>(c); }

const std::vector<Grant> GRANTS{
	{.subject = peer(1), .layer = {0}, .capabilities = bit(gfs::Capability::read)},
	{.subject = peer(2),
     .layer = {1},
     .capabilities = static_cast<uint16_t>(bit(gfs::Capability::write) | bit(gfs::Capability::keeper))}};

}  // namespace

TEST_CASE("identity conformance: grants exactly what was configured"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const Fixture f = impl.make(GRANTS);
		const gfs::IIdentityBackend &id = *f.backend;
		CHECK(id.authorize(f.credential(peer(1)), {0}, gfs::Capability::read).ok());
		CHECK(id.authorize(f.credential(peer(2)), {1}, gfs::Capability::write).ok());
		CHECK(id.authorize(f.credential(peer(2)), {1}, gfs::Capability::keeper).ok());
		CHECK_FALSE(id.authorize(f.credential(peer(1)), {0}, gfs::Capability::write).ok());
		CHECK_FALSE(id.authorize(f.credential(peer(1)), {1}, gfs::Capability::read).ok());
		CHECK_FALSE(id.authorize(f.credential(peer(2)), {0}, gfs::Capability::write).ok());
		CHECK_FALSE(id.authorize(f.credential(peer(3)), {0}, gfs::Capability::read).ok());
	}
}

TEST_CASE("identity conformance: within its validity, a grant holds at any time asked about"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const Fixture f = impl.make(GRANTS);
		const gfs::IIdentityBackend &id = *f.backend;
		CHECK(id.authorize_at(f.credential(peer(1)), {0}, gfs::Capability::read, gfs::test::NOW).ok());
		CHECK_FALSE(id.authorize_at(f.credential(peer(1)), {0}, gfs::Capability::write, gfs::test::NOW).ok());
		CHECK_FALSE(id.authorize_at(f.credential(peer(3)), {0}, gfs::Capability::read, gfs::test::NOW).ok());
	}
}

TEST_CASE("identity conformance: a refusal names the subject and layer"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const Fixture f = impl.make(GRANTS);
		const auto r = f.backend->authorize(f.credential(peer(7)), {5}, gfs::Capability::admin);
		REQUIRE_FALSE(r.ok());
		CHECK(r.error().message.find(gfs::short_hex(peer(7))) != std::string::npos);
		CHECK(r.error().message.find("layer 5") != std::string::npos);
	}
}

TEST_CASE("identity conformance: an empty configuration grants nothing"){
	for (const Implementation &impl : implementations()){
		CAPTURE(impl.name);
		const Fixture f = impl.make({});
		CHECK_FALSE(f.backend->authorize(f.credential(peer(1)), {0}, gfs::Capability::read).ok());
	}
}
