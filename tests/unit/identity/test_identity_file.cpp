// identity files and invitations under delegation chains: what a founder and its members issue,
// and the files that keep a member's key and chain
#include <doctest/doctest.h>

#include <array>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>

#include "file/api.hpp"
#include "identity/delegation_chain/delegation_chain.hpp"
#include "identity/delegation_chain/identity_file.hpp"
#include "support/certificates.hpp"
#include "support/fixtures.hpp"
#include "support/os.hpp"
#include "support/scratch_dir.hpp"

TEST_CASE("identity file: any member with the right invites, and gives no more than they hold"){
	const uint64_t now = gfs::wall_us();
	const gfs::Identity founder = gfs::new_root(now);
	const gfs::RevocationSet none({founder.key.public_key});
	const gfs::DelegationChain chains(gfs::test::roots(founder.key.public_key), none, gfs::wall_us);
	const auto holds = [&](const gfs::Identity &who, gfs::Capability c){
		return chains.authorize({.subject = who.key.public_key, .proof = who.chain}, gfs::CLIENT_LAYER, c)
		    .ok();
	};
	const auto refusal = [&](const gfs::Identity &by, std::string_view role){
		return gfs::invite(by, role, gfs::new_key(), now).error().message;
	};
	// a member invites a member, who invites a user and enrols a device: each chain verifies
	const gfs::Identity ann = gfs::invite(founder, "member", gfs::new_key(), now).value();
	const gfs::Identity bob = gfs::invite(ann, "member", gfs::new_key(), now).value();
	const gfs::Identity cat = gfs::invite(bob, "user", gfs::new_key(), now).value();
	const gfs::Identity laptop = gfs::invite(bob, "peer", gfs::new_key(), now).value();
	CHECK(holds(bob, gfs::Capability::admin));
	CHECK(holds(cat, gfs::Capability::write));
	CHECK_FALSE(holds(cat, gfs::Capability::admin));
	CHECK(holds(laptop, gfs::Capability::store_plaintext));
	CHECK_FALSE(holds(laptop, gfs::Capability::write));
	// one who reads gets the layer secret; a device that only stores does not
	CHECK(cat.layer_secret == founder.layer_secret);
	CHECK_FALSE(laptop.layer_secret.has_value());
	// a user holds no right to invite, and nobody gives a right they do not hold
	CHECK(refusal(cat, "user") == "invite: the inviter holds no right to invite");
	const gfs::Identity relay = gfs::invite(ann, "relay", gfs::new_key(), now).value();
	CHECK(refusal(relay, "peer") == "invite: the inviter holds no right to invite");
	// a relay is no vote: a member enrols one, and it holds no keeper's power
	CHECK(holds(relay, gfs::Capability::relay));
	CHECK_FALSE(holds(relay, gfs::Capability::keeper));
	CHECK_FALSE(holds(relay, gfs::Capability::remove));
	// a keeper and an approver are votes: a founder makes them, a member cannot
	CHECK(gfs::invite(founder, "keeper", gfs::new_key(), now).ok());
	CHECK(gfs::invite(founder, "approver", gfs::new_key(), now).ok());
	CHECK(refusal(ann, "keeper") == "invite: nobody gives a right they do not hold");
	CHECK(refusal(ann, "approver") == "invite: nobody gives a right they do not hold");
	// nobody invites their own key, an unknown role, or with an identity that holds no chain
	CHECK(gfs::invite(ann, "user", ann.key, now).error().message == "invite: nobody invites their own key");
	CHECK(refusal(ann, "god").find("is none of member") != std::string::npos);
	const gfs::Identity garbled{.key = founder.key, .chain = gfs::test::text("x"), .layer_secret = {}};
	CHECK(refusal(garbled, "user") == "invite: the inviter's identity holds no chain");
}

TEST_CASE("identity file: a chain of invitations stops at its longest, one delegation less each time"){
	const uint64_t now = gfs::wall_us();
	gfs::Identity last = gfs::new_root(now);
	std::string stopped;
	size_t invited = 0;
	while (stopped.empty()){
		gfs::Result<gfs::Identity> next = gfs::invite(last, "member", gfs::new_key(), now);
		if (next.ok()){
			last = std::move(next).value();
			++invited;
		} else{
			stopped = next.error().message;
		}
	}
	// the founder holds MAX_DELEGATION_DEPTH delegations: that many members in a line may invite
	CHECK(invited == gfs::MAX_DELEGATION_DEPTH);
	CHECK(stopped == "invite: the inviter holds no right to invite");
}

TEST_CASE("identity file: identity files keep a key and its chain, readable by their owner only"){
	const gfs::test::ScratchDir dir;
	const gfs::Identity root = gfs::new_root(gfs::wall_us());
	const gfs::KeyPair member = gfs::new_key();
	const gfs::Identity issued = gfs::invite(root, "approver", member, gfs::wall_us()).value();
	REQUIRE(gfs::save_identity(dir.path() / "member", issued).ok());
	CHECK(gfs::test::owner_only(dir.path() / "member"));
	const gfs::Identity loaded = gfs::load_identity(dir.path() / "member").value();
	CHECK(loaded.key.public_key == member.public_key);
	CHECK(loaded.chain == issued.chain);
	REQUIRE(root.layer_secret.has_value());
	CHECK(loaded.layer_secret == root.layer_secret);
	// the chain grants the role's capabilities and nothing else, under the guild's root
	const gfs::RevocationSet none({root.key.public_key});
	const gfs::DelegationChain chains(gfs::test::roots(root.key.public_key), none, gfs::wall_us);
	const gfs::Credential who{.subject = member.public_key, .proof = loaded.chain};
	CHECK(chains.authorize(who, gfs::CLIENT_LAYER, gfs::Capability::approve_critical_delete).ok());
	CHECK_FALSE(chains.authorize(who, gfs::CLIENT_LAYER, gfs::Capability::keeper).ok());
	const gfs::Identity keeper = gfs::invite(root, "keeper", member, gfs::wall_us()).value();
	CHECK(chains
	          .authorize({.subject = member.public_key, .proof = keeper.chain}, gfs::CLIENT_LAYER,
	                     gfs::Capability::keeper)
	          .ok());
	// only a relay may be picked as one, and a keeper may relay, but a relay holds no keeper's power
	const gfs::Identity relay = gfs::invite(root, "relay", member, gfs::wall_us()).value();
	CHECK(chains
	          .authorize({.subject = member.public_key, .proof = relay.chain}, gfs::CLIENT_LAYER,
	                     gfs::Capability::relay)
	          .ok());
	CHECK_FALSE(chains
	                .authorize({.subject = member.public_key, .proof = relay.chain}, gfs::CLIENT_LAYER,
	                           gfs::Capability::keeper)
	                .ok());
	CHECK(chains
	          .authorize({.subject = member.public_key, .proof = keeper.chain}, gfs::CLIENT_LAYER,
	                     gfs::Capability::relay)
	          .ok());
	CHECK(gfs::invite(root, "admin", member, gfs::wall_us()).error().message.find("none of") !=
	      std::string::npos);
	// a keeper holds sealed units only: its identity has no layer secret, and a flag that is neither
	// 0 nor 1 is no identity
	CHECK_FALSE(keeper.layer_secret.has_value());
	REQUIRE(gfs::save_identity(dir.path() / "keeper", keeper).ok());
	CHECK_FALSE(gfs::load_identity(dir.path() / "keeper").value().layer_secret.has_value());
	gfs::Bytes flagged = gfs::read_file(dir.path() / "keeper").value();
	flagged.back() = std::byte{2};
	const std::array<gfs::ByteView, 1> flagged_parts{flagged};
	REQUIRE(gfs::replace_file(dir.path() / "flagged", flagged_parts).ok());
	CHECK_FALSE(gfs::load_identity(dir.path() / "flagged").ok());
	// a damaged file, a foreign one, and a chain for another key are refused
	std::ofstream(dir.path() / "junk") << "junk";
	CHECK_FALSE(gfs::load_identity(dir.path() / "junk").ok());
	CHECK_FALSE(gfs::load_identity(dir.path() / "absent").ok());
	gfs::Identity swapped = issued;
	swapped.key = gfs::new_key();
	REQUIRE(gfs::save_identity(dir.path() / "swapped", swapped).ok());
	CHECK(gfs::load_identity(dir.path() / "swapped").error().message.find("another key") !=
	      std::string::npos);
	CHECK_FALSE(gfs::save_identity(dir.path() / "no-such-dir" / "id", issued).ok());
}

TEST_CASE("identity file: a file that is not an identity is refused"){
	// a file that is not an identity, or holds an unknown format, is refused
	const gfs::test::ScratchDir dir;
	const gfs::Bytes wrong{std::byte{9}};
	const std::array<gfs::ByteView, 1> parts{wrong};
	REQUIRE(gfs::replace_file(dir.path() / "future", parts).ok());
	CHECK(gfs::load_identity(dir.path() / "future").error().message.find("not an identity") !=
	      std::string::npos);
	// one bit of a saved identity flipped, wherever it is, the layer's secret included: refused,
	// where a damaged secret would have its owner write what nobody else opens
	const std::filesystem::path file = dir.path() / "root.id";
	const gfs::Identity root = gfs::new_root(gfs::wall_us());
	REQUIRE(gfs::save_identity(file, root).ok());
	REQUIRE(gfs::load_identity(file).value().key.public_key == root.key.public_key);
	const gfs::Bytes saved = gfs::read_file(file).value();
	for (const size_t at : {size_t{0}, size_t{5}, saved.size() / 2, saved.size() - 40, saved.size() - 1}){
		gfs::Bytes damaged = saved;
		damaged[at] ^= std::byte{1};
		const std::array<gfs::ByteView, 1> part{damaged};
		REQUIRE(gfs::replace_file(file, part).ok());
		CAPTURE(at);
		CHECK_FALSE(gfs::load_identity(file).ok());
	}
}
