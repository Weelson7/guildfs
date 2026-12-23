#include "identity/delegation_chain/certificate.hpp"

#include <string>

#include "common/assert.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr std::string_view DOMAIN = "guildfs certificate";

void encode_body(const Certificate &c, Writer &w){
	w.u8(CERTIFICATE_FORMAT);
	w.fixed(std::as_bytes(std::span(c.subject.bytes)));
	w.fixed(std::as_bytes(std::span(c.issuer.bytes)));
	w.fixed(std::as_bytes(std::span(c.guild.bytes)));
	w.u64(c.not_before_us);
	w.u64(c.not_after_us);
	w.u64(c.serial);
	w.u8(static_cast<uint8_t>(c.grants.size()));
	for (const Grant &g : c.grants){
		w.u32(g.layer.value);
		w.u32(g.capabilities);
		w.u8(g.max_depth);
	}
}

Bytes body(const Certificate &c){
	Bytes out;
	Writer w(out);
	encode_body(c, w);
	return out;
}

Certificate decode_one(Reader &r){
	Certificate c;
	r.fail_unless(r.u8() == CERTIFICATE_FORMAT);
	r.fill(c.subject.bytes);
	r.fill(c.issuer.bytes);
	r.fill(c.guild.bytes);
	c.not_before_us = r.u64();
	c.not_after_us = r.u64();
	c.serial = r.u64();
	const uint8_t count = r.u8();
	r.fail_unless(count <= MAX_GRANTS);  // a failed reader reads no grant
	for (uint8_t i = 0; i < count && r.ok(); ++i){
		Grant &g = c.grants.emplace_back();
		g.layer.value = r.u32();
		const uint32_t capabilities = r.u32();
		r.fail_unless(capabilities <= UINT16_MAX);
		g.capabilities = static_cast<uint16_t>(capabilities);
		g.max_depth = r.u8();
	}
	r.fill(c.signature);
	return c;
}

}  // namespace

Hash guild_of(const PeerId &root) { return hash_bytes(std::as_bytes(std::span(root.bytes))); }

void issue(Certificate &certificate, const KeyPair &issuer){
	GFS_ASSERT(certificate.grants.size() <= MAX_GRANTS, "certificate has too many grants");
	certificate.issuer = issuer.public_key;
	certificate.signature = sign(issuer, DOMAIN, body(certificate));
}

bool signed_by_issuer(const Certificate &certificate){
	return signature_valid(certificate.issuer, DOMAIN, body(certificate), certificate.signature);
}

Bytes encode_chain(std::span<const Certificate> chain){
	GFS_ASSERT(!chain.empty() && chain.size() <= MAX_CHAIN_CERTIFICATES, "chain length out of range");
	Bytes out;
	Writer w(out);
	w.u8(static_cast<uint8_t>(chain.size()));
	for (const Certificate &c : chain){
		GFS_ASSERT(c.grants.size() <= MAX_GRANTS, "certificate has too many grants");
		encode_body(c, w);
		w.fixed(std::as_bytes(std::span(c.signature)));
	}
	return out;
}

Result<std::vector<Certificate>> decode_chain(ByteView in){
	Reader r(in);
	const uint8_t count = r.u8();
	if (count == 0 || count > MAX_CHAIN_CERTIFICATES){
		return Error{"certificate chain of " + std::to_string(count) + " certificates, expected 1 to " +
		             std::to_string(MAX_CHAIN_CERTIFICATES)};
	}
	std::vector<Certificate> chain;
	for (uint8_t i = 0; i < count && r.ok(); ++i){
		chain.push_back(decode_one(r));
	}
	return r.at_end() ? Result<std::vector<Certificate>>(std::move(chain))
	                  : Result<std::vector<Certificate>>(Error{"certificate chain malformed at byte " +
	                                                           std::to_string(r.position()) + " of " +
	                                                           std::to_string(in.size())});
}

}  // namespace gfs
