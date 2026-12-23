// the charter: its canonical encoding, the founders' seals, what makes one sound, and succession
#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "charter/charter.hpp"
#include "support/fixtures.hpp"

using gfs::test::keys;

namespace{

// the name of the guild that keys(n) founded
gfs::Hash guild_of(uint8_t n){
	const gfs::PeerId founder = keys(n).public_key;
	return gfs::hash_bytes(std::as_bytes(std::span(founder.bytes)));
}

// three founders of whom two seal, three keepers of three owners, two deciders
gfs::Charter charter(){
	gfs::Charter c;
	c.guild = guild_of(1);
	c.quorum = 2;
	c.founders = {keys(1).public_key, keys(2).public_key, keys(3).public_key};
	c.keepers = {{.key = keys(4).public_key, .owner = 1, .region = 1},
	             {.key = keys(5).public_key, .owner = 2, .region = 1},
	             {.key = keys(6).public_key, .owner = 3, .region = 2}};
	c.deciders = {keys(1).public_key, keys(7).public_key};
	c.replicas = {1, 2, 3};
	c.erasure_data = 4;
	c.erasure_parity = 2;
	c.critical_approvals = 2;
	c.repair_delay_archive_s = 3600;
	c.repair_delay_critical_s = 600;
	c.formats = {"cipher=xchacha", "placement=gcrush"};
	return c;
}

std::string why(const gfs::Result<void> &r) { return r.ok() ? "" : r.error().message; }

gfs::Hash charter_hash(const gfs::Charter &c) { return gfs::hash_bytes(gfs::encode_charter(c)); }

}  // namespace

TEST_CASE("charter: encoding is canonical, whatever order its lists were written in"){
	const gfs::Charter c = charter();
	const gfs::Bytes bytes = gfs::encode_charter(c);
	gfs::Charter shuffled = c;
	std::swap(shuffled.founders[0], shuffled.founders[2]);
	std::swap(shuffled.keepers[0], shuffled.keepers[1]);
	std::swap(shuffled.deciders[0], shuffled.deciders[1]);
	std::swap(shuffled.formats[0], shuffled.formats[1]);
	CHECK(gfs::encode_charter(shuffled) == bytes);
	CHECK(charter_hash(shuffled) == charter_hash(c));
	const gfs::Charter back = gfs::decode_charter(bytes).value();
	CHECK(gfs::encode_charter(back) == bytes);
	CHECK(back.keepers.size() == 3);
	CHECK(back.replicas == c.replicas);
	CHECK(back.repair_delay_critical_s == 600);
	gfs::Charter other = c;
	other.replicas[1] = 3;
	CHECK(charter_hash(other) != charter_hash(c));
}

TEST_CASE("charter: keepers sharing a key are encoded in one order too, by owner then region"){
	gfs::Charter c = charter();
	const gfs::PeerId key = keys(4).public_key;
	c.keepers = {{.key = key, .owner = 2, .region = 1},
	             {.key = key, .owner = 1, .region = 2},
	             {.key = key, .owner = 1, .region = 1},
	             {.key = key, .owner = 1, .region = 1}};
	const gfs::Bytes bytes = gfs::encode_charter(c);
	std::ranges::sort(c.keepers);
	do{
		CHECK(gfs::encode_charter(c) == bytes);
	} while (std::ranges::next_permutation(c.keepers).found);
	CHECK(why(gfs::sound(c)).find("names a key twice") != std::string::npos);
}

TEST_CASE("charter: decoding refuses what encoding would not write"){
	const gfs::Bytes bytes = gfs::encode_charter(charter());
	for (size_t cut = 0; cut < bytes.size(); cut += 7){
		CHECK_FALSE(gfs::decode_charter(gfs::ByteView(bytes).first(cut)).ok());
	}
	gfs::Bytes longer = bytes;
	longer.push_back(std::byte{0});
	CHECK_FALSE(gfs::decode_charter(longer).ok());
	gfs::Bytes other_format = bytes;
	other_format[0] = std::byte{9};
	CHECK_FALSE(gfs::decode_charter(other_format).ok());
	// two founders out of order: the same charter, but not the bytes it encodes to
	gfs::Bytes unsorted = bytes;
	const size_t first = 1 + 8 + gfs::ID_SIZE + 4 + 1;
	std::swap_ranges(unsorted.begin() + first, unsorted.begin() + first + gfs::ID_SIZE,
	                 unsorted.begin() + first + gfs::ID_SIZE);
	CHECK(gfs::decode_charter(unsorted).error().message.find("malformed") != std::string::npos);
}

TEST_CASE("charter: a sound one keeps its promises with the keepers and deciders it names"){
	CHECK(gfs::sound(charter()).ok());
	gfs::Charter c = charter();
	c.founders.clear();
	CHECK(why(gfs::sound(c)) == "charter 1 names no founder");
	c = charter();
	c.founders.push_back(c.founders.front());
	CHECK(why(gfs::sound(c)).find("twice") != std::string::npos);
	c = charter();
	c.keepers.push_back(c.keepers.front());
	CHECK(why(gfs::sound(c)).find("twice") != std::string::npos);
	c = charter();
	c.deciders.push_back(c.deciders.front());
	CHECK(why(gfs::sound(c)).find("twice") != std::string::npos);
	// two of four founders could each seal a different successor; five of three cannot be found
	c = charter();
	c.founders.push_back(keys(8).public_key);
	CHECK(why(gfs::sound(c)).find("majority") != std::string::npos);
	c = charter();
	c.quorum = 5;
	CHECK(why(gfs::sound(c)).find("majority") != std::string::npos);
	// three copies need keepers of three owners, however many keepers there are
	c = charter();
	c.keepers[2].owner = 1;
	const std::string too_many =
		"charter 1 promises more copies or units of a segment than it has keepers of distinct owners";
	CHECK(why(gfs::sound(c)) == too_many);
	// under erasure the data and parity units count, not the copies
	gfs::Charter coded = charter();
	coded.formats.emplace_back("redundancy=erasure");
	coded.replicas = {1, 1, 1};
	coded.erasure_data = 2;
	coded.erasure_parity = 1;
	CHECK(gfs::sound(coded).ok());
	coded.erasure_parity = 2;
	CHECK(why(gfs::sound(coded)) == too_many);
	c.replicas = {1, 2, 2};
	CHECK(gfs::sound(c).ok());
	c = charter();
	c.critical_approvals = 3;
	CHECK(why(gfs::sound(c)) == "charter 1 asks more approvals than it has deciders");
	c = charter();
	c.formats.assign(256, "x=y");
	CHECK(why(gfs::sound(c)).find("more than 255") != std::string::npos);
}

TEST_CASE("charter: a quorum of founders seals it, and nobody else's signature counts"){
	const gfs::Charter c = charter();
	const std::vector<gfs::Seal> one{gfs::seal(c, keys(1))};
	CHECK(why(gfs::sealed(c, one, c)) == "charter 1 is sealed by 1 of the 2 founders it needs");
	const std::vector<gfs::Seal> two{gfs::seal(c, keys(1)), gfs::seal(c, keys(3))};
	CHECK(gfs::sealed(c, two, c).ok());
	// the same founder twice, a stranger, and a seal made over another charter each add nothing
	gfs::Charter other = c;
	other.replicas = {1, 1, 1};
	const std::vector<gfs::Seal> padded{gfs::seal(c, keys(1)), gfs::seal(c, keys(1)), gfs::seal(c, keys(9)),
	                                    gfs::seal(other, keys(2))};
	CHECK_FALSE(gfs::sealed(c, padded, c).ok());
	CHECK_FALSE(gfs::sealed(c, {}, c).ok());
}

TEST_CASE("charter: the next one needs the current founders, the same guild and the next version"){
	const gfs::Charter current = charter();
	gfs::Charter next = current;
	next.version = 2;
	next.founders = {keys(2).public_key, keys(3).public_key, keys(8).public_key};  // keys(1) is lost
	next.deciders = {keys(7).public_key, keys(8).public_key};
	const std::vector<gfs::Seal> seals{gfs::seal(next, keys(2)), gfs::seal(next, keys(3))};
	CHECK(gfs::succeeds(current, next, seals).ok());
	// the new founder alone, or with one of the old, is not a quorum of the current ones
	const std::vector<gfs::Seal> newcomers{gfs::seal(next, keys(8)), gfs::seal(next, keys(2))};
	CHECK_FALSE(gfs::succeeds(current, next, newcomers).ok());
	gfs::Charter skipped = next;
	skipped.version = 3;
	const std::vector<gfs::Seal> late{gfs::seal(skipped, keys(2)), gfs::seal(skipped, keys(3))};
	CHECK(why(gfs::succeeds(current, skipped, late)) == "charter 3 does not follow charter 1 of this guild");
	gfs::Charter elsewhere = next;
	elsewhere.guild = guild_of(9);
	const std::vector<gfs::Seal> theirs{gfs::seal(elsewhere, keys(2)), gfs::seal(elsewhere, keys(3))};
	CHECK_FALSE(gfs::succeeds(current, elsewhere, theirs).ok());
	gfs::Charter unsound = next;
	unsound.critical_approvals = 9;
	const std::vector<gfs::Seal> signed_anyway{gfs::seal(unsound, keys(2)), gfs::seal(unsound, keys(3))};
	CHECK(why(gfs::succeeds(current, unsound, signed_anyway)).find("approvals") != std::string::npos);
}

TEST_CASE("charter: a member keeps it with its seals, and reads back only what it wrote"){
	const gfs::Charter c = charter();
	const gfs::SealedCharter kept{.charter = c, .seals = {gfs::seal(c, keys(1)), gfs::seal(c, keys(3))}};
	const gfs::Bytes bytes = gfs::encode_sealed(kept);
	const gfs::SealedCharter back = gfs::decode_sealed(bytes).value();
	CHECK(gfs::encode_charter(back.charter) == gfs::encode_charter(c));
	REQUIRE(back.seals.size() == 2);
	CHECK(back.seals[1].founder == keys(3).public_key);
	CHECK(gfs::sealed(back.charter, back.seals, back.charter).ok());
	// a cut seal, and a cut charter
	CHECK(gfs::decode_sealed(gfs::ByteView(bytes).first(bytes.size() - 1)).error().message ==
	      "sealed charter of " + std::to_string(bytes.size() - 1) + " bytes is malformed");
	CHECK(gfs::decode_sealed(gfs::ByteView(bytes).first(9)).error().message.find("charter of") == 0);
}

TEST_CASE("charter: a member takes the same one or its successor, never an older or foreign one"){
	const gfs::Charter kept = charter();
	CHECK(gfs::takes(kept, kept, {}).ok());
	gfs::Charter next = kept;
	next.version = 2;
	next.replicas = {1, 1, 1};
	const std::vector<gfs::Seal> seals{gfs::seal(next, keys(1)), gfs::seal(next, keys(2))};
	CHECK(gfs::takes(kept, next, seals).ok());
	CHECK_FALSE(gfs::takes(kept, next, {}).ok());
	// the two swapped on purpose: the older one offered to a member that kept the newer
	// NOLINTNEXTLINE(readability-suspicious-call-argument)
	CHECK(why(gfs::takes(next, kept, {})) == "charter 1 is older than the charter 2 this member accepted");
	gfs::Charter other = kept;
	other.replicas = {1, 1, 1};
	CHECK(why(gfs::takes(kept, other, {})) == "charter 1 is not the charter 1 this member accepted");
	gfs::Charter foreign = next;
	foreign.guild = guild_of(9);
	CHECK_FALSE(gfs::takes(kept, foreign, seals).ok());
}
