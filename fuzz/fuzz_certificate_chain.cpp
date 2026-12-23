// fuzzes certificate chains (Roadmap P1), two properties:
// 1. any input fails to decode or re-encodes to exactly its bytes
// 2. XORed into a valid, an expired, a revoked or a forged chain, the input never makes
//    DelegationChain accept anything but the untouched valid chain
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "common/assert.hpp"
#include "identity/delegation_chain/delegation_chain.hpp"
#include "support/certificates.hpp"

namespace{

using gfs::test::certificate_for;
using gfs::test::delegate;

constexpr gfs::LayerId LAYER{1};
constexpr uint64_t REVOKED_SERIAL = 21;
constexpr uint64_t HEADER_BYTES = 3;  // which chain, then a 16-bit offset for the mask

struct Base{
	gfs::Bytes encoded;
	bool valid = false;
};

struct Fixture{
	gfs::KeyPair root = gfs::test::keys(1);
	gfs::KeyPair admin = gfs::test::keys(2);
	gfs::PeerId member = gfs::test::keys(3).public_key;
	gfs::RevocationSet revocations;
	gfs::DelegationChain backend{gfs::test::roots(root.public_key), revocations,
	                             [] { return gfs::test::NOW; }};
	std::array<Base, 4> bases;

	Fixture(){
		GFS_ASSERT(revocations.add(gfs::revoke(admin, REVOKED_SERIAL)).ok(), "revocation refused");
		const gfs::Certificate top = gfs::test::root_certificate(root, {LAYER});
		const gfs::Certificate middle = delegate(
			root, certificate_for(
					  admin.public_key, root.public_key,
					  {{.layer = LAYER, .capabilities = gfs::test::ALL_CAPABILITIES, .max_depth = 1}}, 10));
		gfs::Certificate leaf =
			certificate_for(member, root.public_key, {{.layer = LAYER, .capabilities = gfs::test::READ}}, 20);
		gfs::Certificate expired = leaf;
		expired.not_after_us = gfs::test::NOW - 1;
		gfs::Certificate revoked = leaf;
		revoked.serial = REVOKED_SERIAL;
		gfs::Certificate forged = middle;
		gfs::issue(forged, gfs::test::keys(9));
		forged.issuer = root.public_key;
		leaf = delegate(admin, leaf);
		bases = {Base{gfs::encode_chain(std::vector{leaf, middle, top}), true},
		         Base{gfs::encode_chain(std::vector{delegate(admin, expired), middle, top}), false},
		         Base{gfs::encode_chain(std::vector{delegate(admin, revoked), middle, top}), false},
		         Base{gfs::encode_chain(std::vector{leaf, forged, top}), false}};
	}
};

void check_canonical(gfs::ByteView in){
	const auto chain = gfs::decode_chain(in);
	if (!chain.ok()){
		return;
	}
	const gfs::Bytes out = gfs::encode_chain(chain.value());
	GFS_ASSERT(out.size() == in.size(), "decode then encode changed the length");
	for (size_t i = 0; i < out.size(); ++i){
		GFS_ASSERT(out[i] == in[i], "decode then encode changed a byte");
	}
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	check_canonical(in);
	if (size < HEADER_BYTES){
		return 0;
	}
	static const Fixture fixture;
	const Base &base = fixture.bases[data[0] % fixture.bases.size()];
	gfs::Bytes masked = base.encoded;
	const size_t offset = (data[1] | size_t{data[2]} << 8U) % masked.size();
	for (size_t i = HEADER_BYTES; i < size && offset + i - HEADER_BYTES < masked.size(); ++i){
		masked[offset + i - HEADER_BYTES] ^= in[i];
	}
	const bool granted =
		fixture.backend.authorize({.subject = fixture.member, .proof = masked}, LAYER, gfs::Capability::read)
			.ok();
	GFS_ASSERT(!granted || (base.valid && masked == base.encoded),
	           "an altered, expired, revoked or forged chain was accepted");
	return 0;
}
