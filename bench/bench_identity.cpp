// Roadmap P1 gate: DelegationChain::authorize on a chain of MAX_DELEGATION_DEPTH delegations;
// "cold" is a chain's first request, a full verification, "warm" every later one, from the chain
// cache; prints one JSON line per case with the median over RUNS timed calls
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string_view>
#include <vector>

#include "common/clock.hpp"
#include "identity/delegation_chain/delegation_chain.hpp"
#include "support/certificates.hpp"

namespace{

constexpr int RUNS = 2001;
constexpr gfs::LayerId LAYER{1};

std::vector<gfs::Certificate> deepest_chain(const gfs::KeyPair &root){
	std::vector<gfs::Certificate> chain{gfs::test::root_certificate(root, {LAYER})};
	gfs::KeyPair issuer = root;
	for (uint32_t n = 1; n <= gfs::MAX_DELEGATION_DEPTH; ++n){
		const gfs::KeyPair subject = gfs::test::keys(static_cast<uint8_t>(n + 1));
		const auto depth = static_cast<uint8_t>(gfs::MAX_DELEGATION_DEPTH - n);
		chain.insert(
			chain.begin(),
			gfs::test::delegate(
				issuer,
				gfs::test::certificate_for(
					subject.public_key, root.public_key,
					{{.layer = LAYER, .capabilities = gfs::test::ALL_CAPABILITIES, .max_depth = depth}}, n)));
		issuer = subject;
	}
	return chain;
}

struct Setup{
	gfs::KeyPair root = gfs::test::keys(1);
	gfs::Credential who;
	gfs::RevocationSet revocations;

	[[nodiscard]] std::unique_ptr<gfs::DelegationChain> backend() const{
		return std::make_unique<gfs::DelegationChain>(gfs::test::roots(root.public_key), revocations,
		                                              [] { return gfs::test::NOW; });
	}
};

// median nanoseconds of one authorize call, or 0 if the chain was refused
uint64_t median_ns(const Setup &setup, bool cold){
	std::unique_ptr<gfs::DelegationChain> backend = setup.backend();
	std::vector<uint64_t> samples;
	for (int i = 0; i < RUNS; ++i){
		if (cold){
			backend = setup.backend();
		}
		const uint64_t start = gfs::mono_ns();
		const bool ok = backend->authorize(setup.who, LAYER, gfs::Capability::read).ok();
		samples.push_back(gfs::mono_ns() - start);
		if (!ok){
			return 0;
		}
	}
	std::ranges::nth_element(samples, samples.begin() + RUNS / 2);
	return samples[RUNS / 2];
}

}  // namespace

int main(){
	Setup setup;
	const std::vector<gfs::Certificate> chain = deepest_chain(setup.root);
	setup.who = gfs::test::credential(chain.front().subject, chain);
	for (const bool cold : {false, true}){
		const uint64_t ns = median_ns(setup, cold);
		if (ns == 0){
			std::cerr << "error: the benchmark chain was refused\n";
			return 1;
		}
		const std::string_view name = cold ? "cold" : "warm";
		std::cout << R"({"bench": "chain_verify_depth_)" << gfs::MAX_DELEGATION_DEPTH << "_" << name
				  << R"(", "median_ns": )" << ns << R"(, "runs": )" << RUNS << "}\n";
	}
	return 0;
}
