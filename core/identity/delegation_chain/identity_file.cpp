#include "identity/delegation_chain/identity_file.hpp"

#include <algorithm>
#include <array>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/clock.hpp"
#include "common/config.hpp"
#include "file/api.hpp"
#include "identity/delegation_chain/certificate.hpp"
#include "wire/bytes.hpp"

namespace gfs{

// a member's certificate has a serial of its own (identity_file.hpp)
uint64_t serial_of(const PeerId &root, const PeerId &subject){
	const uint64_t serial = Reader(std::as_bytes(std::span(subject.bytes))).u64() | 1U;
	return subject == root ? 0 : serial;
}

namespace{

// who signs a certificate, and the guild it is for
struct Issuer{
	KeyPair key;
	Hash guild;
};

Certificate issued(const Issuer &by, const PeerId &subject, Grant grant, uint64_t now){
	Certificate c{.subject = subject,
	              .guild = by.guild,
	              .not_before_us = now - std::min(now, to_us(CERTIFICATE_SKEW)),
	              .not_after_us = now + to_us(CERTIFICATE_LIFETIME),
	              .serial = serial_of(by.key.public_key, subject),
	              .grants = {grant}};
	issue(c, by.key);
	return c;
}

// a founder's own certificate: every capability in CLIENT_LAYER, at the deepest delegation
Certificate root_certificate(const Issuer &founder, uint64_t now){
	return issued(founder, founder.key.public_key,
	              Grant{.layer = CLIENT_LAYER,
	                    .capabilities = UINT16_MAX,
	                    .max_depth = static_cast<uint8_t>(MAX_DELEGATION_DEPTH)},
	              now);
}

// format 1, which had no layer secret, no longer loads
constexpr uint8_t IDENTITY_FORMAT = 3;  // 3: ends with the hash of what is before it

// what each role is granted (Architecture §6.1), by the name `guildfs invite` takes
constexpr auto INVITE = static_cast<uint16_t>(Capability::admin);
// the roles that are votes: a founder gives them, and the guild file names who holds them
constexpr auto VOTES = static_cast<uint16_t>(static_cast<uint16_t>(Capability::keeper) |
                                             static_cast<uint16_t>(Capability::approve_critical_delete));

// a member holds every right a person exercises alone: read, write, invite, store
std::optional<uint16_t> role_capabilities(std::string_view role){
	const auto approve = static_cast<uint16_t>(Capability::approve_critical_delete);
	if (role == "peer" || role == "keeper" || role == "relay"){
		return peer_capabilities(role == "keeper", role != "peer");
	}
	if (role == "user" || role == "approver"){
		return static_cast<uint16_t>(CLIENT_CAPABILITIES | (role == "approver" ? approve : 0U));
	}
	if (role == "member"){
		return static_cast<uint16_t>(CLIENT_CAPABILITIES | INVITE | peer_capabilities(false, true));
	}
	return std::nullopt;
}

// why the holder of `held` may not invite a member holding `wanted`, or null
const char *cannot_invite(const Grant &held, bool founder, uint16_t wanted){
	if ((held.capabilities & INVITE) == 0 || held.max_depth == 0){
		return "the inviter holds no right to invite";
	}
	if ((wanted & ~held.capabilities) != 0){
		return "nobody gives a right they do not hold";
	}
	return (wanted & VOTES) != 0 && !founder ? "only a founder makes a keeper or an approver" : nullptr;
}

// a founder's certificate is its own: the charter, not this, is what makes the key count
Identity new_founder(const Identity &inviter, const Hash &guild, const KeyPair &key, uint64_t now){
	const std::array<Certificate, 1> self{root_certificate({.key = key, .guild = guild}, now)};
	return Identity{.key = key, .chain = encode_chain(self), .layer_secret = inviter.layer_secret};
}

}  // namespace

// the chain the root issues a member: its certificate, then the root's own
Bytes member_chain(const KeyPair &root, const PeerId &member, uint16_t capabilities, uint64_t now){
	const Issuer by{.key = root, .guild = guild_of(root.public_key)};
	const std::array<Certificate, 2> chain{
		issued(by, member, Grant{.layer = CLIENT_LAYER, .capabilities = capabilities, .max_depth = 0}, now),
		root_certificate(by, now)};
	return encode_chain(chain);
}

Revocation revocation_of(const KeyPair &root, const PeerId &subject, uint64_t since_us){
	return revoke(root, serial_of(root.public_key, subject), since_us);
}

KeyPair new_key(){
	std::array<uint8_t, SEED_SIZE> seed{};
	random_bytes(seed);
	return key_pair_from_seed(seed);
}

Bytes root_chain(const KeyPair &founder, const PeerId &root, uint64_t now_us){
	const std::array<Certificate, 1> chain{
		root_certificate({.key = founder, .guild = guild_of(root)}, now_us)};
	return encode_chain(chain);
}

Identity new_root(uint64_t now_us){
	const KeyPair root = new_key();
	Secret secret{};
	random_bytes(secret);
	return Identity{.key = root, .chain = root_chain(root, root.public_key, now_us), .layer_secret = secret};
}

Result<Identity> invite(const Identity &inviter, std::string_view role, const KeyPair &key, uint64_t now_us){
	const std::optional<uint16_t> wanted =
		role == "founder" ? std::optional<uint16_t>(UINT16_MAX) : role_capabilities(role);
	if (!wanted){
		return Error{"invite: role '" + std::string(role) +
		             "' is none of member, user, peer, relay, keeper, approver and founder"};
	}
	Result<std::vector<Certificate>> read = decode_chain(inviter.chain);
	if (!read.ok() || key.public_key == inviter.key.public_key){
		return Error{read.ok() ? "invite: nobody invites their own key"
		                       : "invite: the inviter's identity holds no chain"};
	}
	std::vector<Certificate> chain = std::move(read).value();
	const Certificate own = chain.front();
	const bool founder = own.issuer == own.subject;
	if (role == "founder"){
		return founder ? Result<Identity>(new_founder(inviter, own.guild, key, now_us))
		               : Error{"invite: only a founder makes a founder"};
	}
	const auto mine = std::ranges::find(own.grants, CLIENT_LAYER, &Grant::layer);
	const Grant held = mine != own.grants.end() ? *mine : Grant{};
	// a line of invitations ends by itself: each link holds one delegation less than the one before
	if (const char *why = cannot_invite(held, founder, *wanted)){
		return Error{std::string("invite: ") + why};
	}
	const Issuer by{.key = inviter.key, .guild = own.guild};
	if (founder){
		chain = {root_certificate(by, now_us)};  // issued afresh, so a founder's never expires
	}
	// one who may invite passes on one delegation less than they hold
	const auto depth = static_cast<uint8_t>((*wanted & INVITE) != 0 ? held.max_depth - 1 : 0);
	const Grant grant{.layer = CLIENT_LAYER, .capabilities = *wanted, .max_depth = depth};
	const bool reads = role == "member" || role == "user" || role == "approver";
	chain.insert(chain.begin(), issued(by, key.public_key, grant, now_us));
	return Identity{.key = key,
	                .chain = encode_chain(chain),
	                .layer_secret = reads ? inviter.layer_secret : std::nullopt};
}

// a format byte, the key's 32-byte seed, the chain as a blob, then a byte saying if the layer
// secret follows
Result<void> save_identity(const std::filesystem::path &file, const Identity &id){
	Bytes out;
	Writer w(out);
	w.u8(IDENTITY_FORMAT);
	w.fixed(std::as_bytes(std::span(id.key.secret_key).first(SEED_SIZE)));
	w.blob(id.chain);
	w.u8(id.layer_secret.has_value() ? 1 : 0);
	if (id.layer_secret.has_value()){
		w.fixed(std::as_bytes(std::span(*id.layer_secret)));
	}
	// nothing else tells a damaged layer secret: its owner would write what nobody else opens
	const Hash sum = hash_bytes(out);
	w.fixed(std::as_bytes(std::span(sum.bytes)));
	const Result<void> written = replace_file(file, std::array<ByteView, 1>{out}, SECRET_FILE_MODE);
	return written.ok() ? sync_directory(file.parent_path()) : written;
}

Result<Identity> load_identity(const std::filesystem::path &file){
	const Result<Bytes> saved = read_file(file);
	GFS_TRY(saved);
	const size_t body = saved.value().size() - std::min(saved.value().size(), sizeof(Hash));
	Reader r(ByteView(saved.value()).first(body));
	std::array<uint8_t, SEED_SIZE> seed{};
	const Hash sum = hash_bytes(ByteView(saved.value()).first(body));
	const bool whole =
		std::ranges::equal(std::as_bytes(std::span(sum.bytes)), ByteView(saved.value()).subspan(body));
	const bool known = r.u8() == IDENTITY_FORMAT && whole;
	r.fill(seed);
	const ByteView chain = r.blob(MAX_CHAIN_BYTES);
	const uint8_t has_secret = r.u8();
	std::optional<Secret> secret;
	if (has_secret == 1){
		r.fill(secret.emplace());
	}
	const Result<std::vector<Certificate>> certificates =
		known && has_secret <= 1 && r.at_end() ? decode_chain(chain) : Error{"not an identity file"};
	const KeyPair key = key_pair_from_seed(seed);
	if (!certificates.ok() || certificates.value().front().subject != key.public_key){
		return Error{file.string() + ": " +
		             (certificates.ok() ? "its chain is for another key" : certificates.error().message)};
	}
	return Identity{.key = key, .chain = Bytes(chain.begin(), chain.end()), .layer_secret = secret};
}

}  // namespace gfs
