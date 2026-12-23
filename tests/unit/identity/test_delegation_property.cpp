// Roadmap P1 property: 10^4 random delegation chains never grant a capability, layer or depth the
// issuer did not hold itself
// each chain is built link by link from the root, a link attenuates what its issuer holds or, at
// random, oversteps it in one known way; DelegationChain must agree with the generator's record
// of whether any link overstepped
#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <random>
#include <vector>

#include "identity/delegation_chain/delegation_chain.hpp"
#include "support/certificates.hpp"
#include "support/fixtures.hpp"

namespace{

constexpr int CHAINS = 10'000;
constexpr uint32_t LAYERS = 3;            // the root holds layers 0, 1 and 2
constexpr gfs::LayerId FOREIGN_LAYER{7};  // which nobody holds
constexpr uint32_t CAPABILITY_BITS = 10;

struct Link{
	std::vector<gfs::Grant> grants;
	bool overstepped = false;
};

class Generator{
public:
	explicit Generator(uint64_t seed) : rng_(seed) {}

	bool chance(double p) { return std::bernoulli_distribution(p)(rng_); }
	uint32_t below(uint32_t n) { return std::uniform_int_distribution<uint32_t>(0, n - 1)(rng_); }

	// what `issuer` passes on: delegating from a grant without ADMIN or with no depth left oversteps,
	// and so does each injected fault
	Link next(const std::vector<gfs::Grant> &issuer){
		Link link;
		for (const gfs::Grant &p : issuer){
			if (!chance(0.8)){
				continue;
			}
			gfs::Grant g{.layer = p.layer,
			             .capabilities = static_cast<uint16_t>(p.capabilities & kept_bits()),
			             .max_depth = kept_depth(p.max_depth)};
			link.overstepped =
				link.overstepped || (p.capabilities & gfs::test::ADMIN) == 0 || p.max_depth == 0;
			if (chance(0.1)){
				link.overstepped = overstep(p, g) || link.overstepped;
			}
			link.grants.push_back(g);
		}
		return link;
	}

private:
	// each bit survives a link with probability 0.9, so long chains still grant something
	uint16_t kept_bits(){
		uint32_t bits = 0;
		for (uint32_t b = 0; b < CAPABILITY_BITS; ++b){
			bits |= chance(0.9) ? 1U << b : 0U;
		}
		return static_cast<uint16_t>(bits);
	}

	// mostly one less than the issuer's, the most a link may pass on
	uint8_t kept_depth(uint8_t issuer){
		if (issuer == 0){
			return 0;
		}
		return static_cast<uint8_t>(chance(0.8) ? issuer - 1U : below(issuer));
	}

	// one fault in `g`, which `p` issues, true if it really exceeds `p`
	bool overstep(const gfs::Grant &p, gfs::Grant &g){
		switch (below(3)){
			case 0: {
				const auto bit = static_cast<uint16_t>(1U << below(CAPABILITY_BITS));
				g.capabilities = static_cast<uint16_t>(g.capabilities | bit);
				return (p.capabilities & bit) == 0;
			}
			case 1:
				g.max_depth = static_cast<uint8_t>(p.max_depth + below(2));
				return true;
			default:
				g.layer = FOREIGN_LAYER;
				return true;
		}
	}

	std::mt19937_64 rng_;
};

struct Request{
	gfs::LayerId layer;
	gfs::Capability capability{};
};

bool holds(const std::vector<gfs::Grant> &grants, const Request &r){
	const auto bit = static_cast<uint16_t>(r.capability);
	return std::ranges::any_of(
		grants, [&](const gfs::Grant &g) { return g.layer == r.layer && (g.capabilities & bit) == bit; });
}

}  // namespace

TEST_CASE("random delegation chains never grant more than their issuers held"){
	std::vector<gfs::KeyPair> keys;
	for (uint8_t n = 0; n <= gfs::MAX_DELEGATION_DEPTH; ++n){
		keys.push_back(gfs::test::keys(static_cast<uint8_t>(50 + n)));
	}
	const gfs::KeyPair &root = keys[0];
	const gfs::Certificate root_certificate =
		gfs::test::root_certificate(root, {gfs::LayerId{0}, gfs::LayerId{1}, gfs::LayerId{2}});
	const gfs::RevocationSet revocations;
	const gfs::DelegationChain backend(gfs::test::roots(root.public_key), revocations,
	                                   [] { return gfs::test::NOW; });

	Generator gen(20261026);
	int granted = 0;
	int refused_overstep = 0;
	for (int i = 0; i < CHAINS; ++i){
		std::vector<gfs::Certificate> chain{root_certificate};
		std::vector<gfs::Grant> held = root_certificate.grants;
		bool overstepped = false;
		const uint32_t delegations = 1 + gen.below(gfs::MAX_DELEGATION_DEPTH);
		for (uint32_t d = 1; d <= delegations; ++d){
			const Link link = gen.next(held);
			overstepped = overstepped || link.overstepped;
			chain.insert(
				chain.begin(),
				gfs::test::delegate(keys[d - 1], gfs::test::certificate_for(
													 keys[d].public_key, root.public_key, link.grants, d)));
			held = link.grants;
		}
		const Request request{
			.layer = {gen.below(LAYERS + 1) == LAYERS ? FOREIGN_LAYER.value : gen.below(LAYERS)},
			.capability = static_cast<gfs::Capability>(1U << gen.below(CAPABILITY_BITS))};
		const bool expected = !overstepped && holds(held, request);
		const bool ok = backend
		                    .authorize(gfs::test::credential(chain.front().subject, chain), request.layer,
		                               request.capability)
		                    .ok();
		CAPTURE(i);
		REQUIRE(ok == expected);
		granted += ok ? 1 : 0;
		refused_overstep += overstepped && holds(held, request) ? 1 : 0;
	}
	// both outcomes occur often enough for the property to mean something
	CHECK(granted > CHAINS / 20);
	CHECK(refused_overstep > CHAINS / 20);
}
