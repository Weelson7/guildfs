#include "charter/charter.hpp"

#include <algorithm>
#include <set>
#include <string>

#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr std::string_view DOMAIN = "guildfs charter";
constexpr size_t MAX_CHARTER_LIST = 255;  // founders, keepers, deciders, formats: one-byte counts
constexpr size_t MAX_FORMAT_BYTES = 64;
constexpr size_t MAX_CHARTER_BYTES = size_t{1} << 16;  // 255 of each list fit with room to spare
constexpr size_t SEAL_BYTES = ID_SIZE + SIGNATURE_SIZE;

std::string version_of(const Charter &c) { return "charter " + std::to_string(c.version); }

// the count of a list, which a sound charter keeps within one byte
void count(Writer &w, size_t n) { w.u8(static_cast<uint8_t>(std::min(n, MAX_CHARTER_LIST))); }

void keys(Writer &w, std::vector<PeerId> list){
	std::sort(list.begin(), list.end());
	count(w, list.size());
	std::ranges::for_each(list, [&w](const PeerId &key) { w.fixed(std::as_bytes(std::span(key.bytes))); });
}

std::vector<PeerId> read_keys(Reader &r){
	std::vector<PeerId> list(r.u8());
	std::ranges::for_each(list, [&r](PeerId &key) { r.fill(key.bytes); });
	return list;
}

template <typename T>
bool distinct(std::vector<T> list){
	std::sort(list.begin(), list.end());
	return std::adjacent_find(list.begin(), list.end()) == list.end();
}

// what the charter's lists and counts must satisfy on their own, or null
const char *unsound(const Charter &c){
	std::vector<PeerId> keeper_keys;
	std::set<uint32_t> owners;
	for (const CharterKeeper &k : c.keepers){
		keeper_keys.push_back(k.key);
		owners.insert(k.owner);
	}
	// each unit of a durable segment goes to a keeper of an owner of its own: its copies, or its
	// data and parity units under erasure
	const bool coded = std::ranges::find(c.formats, "redundancy=erasure") != c.formats.end();
	const uint32_t copies = coded ? c.erasure_data + c.erasure_parity
	                              : std::max(c.replicas[static_cast<size_t>(StorageClass::archive)],
	                                         c.replicas[static_cast<size_t>(StorageClass::critical)]);
	const size_t longest =
		std::max({c.founders.size(), c.keepers.size(), c.deciders.size(), c.formats.size()});
	if (c.founders.empty() || longest > MAX_CHARTER_LIST){
		return c.founders.empty() ? "names no founder" : "names more than 255 of a kind";
	}
	if (!distinct(c.founders) || !distinct(keeper_keys) || !distinct(c.deciders)){
		return "names a key twice in one role";
	}
	if (c.quorum > c.founders.size() || size_t{c.quorum} * 2 <= c.founders.size()){
		return "needs a majority of its founders to seal the next one, and no more than all";
	}
	if (owners.size() < copies){
		return "promises more copies or units of a segment than it has keepers of distinct owners";
	}
	return c.critical_approvals > c.deciders.size() ? "asks more approvals than it has deciders" : nullptr;
}

}  // namespace

Bytes encode_charter(const Charter &c){
	Bytes out;
	Writer w(out);
	w.u8(CHARTER_FORMAT);
	w.u64(c.version);
	w.fixed(std::as_bytes(std::span(c.guild.bytes)));
	w.u32(c.quorum);
	keys(w, c.founders);
	std::vector<CharterKeeper> keepers = c.keepers;
	std::sort(keepers.begin(), keepers.end());
	count(w, keepers.size());
	for (const CharterKeeper &k : keepers){
		w.fixed(std::as_bytes(std::span(k.key.bytes)));
		w.u32(k.owner);
		w.u32(k.region);
	}
	keys(w, c.deciders);
	std::ranges::for_each(c.replicas, [&w](uint32_t n) { w.u32(n); });
	for (const uint32_t n : {c.erasure_data, c.erasure_parity, c.critical_approvals, c.repair_delay_archive_s,
	                         c.repair_delay_critical_s}){
		w.u32(n);
	}
	std::vector<std::string> formats = c.formats;
	std::sort(formats.begin(), formats.end());
	count(w, formats.size());
	std::ranges::for_each(formats, [&w](const std::string &f) { w.blob(std::as_bytes(std::span(f))); });
	return out;
}

Result<Charter> decode_charter(ByteView in){
	Reader r(in);
	Charter c;
	r.fail_unless(r.u8() == CHARTER_FORMAT);
	c.version = r.u64();
	r.fill(c.guild.bytes);
	c.quorum = r.u32();
	c.founders = read_keys(r);
	c.keepers.resize(r.u8());
	for (CharterKeeper &k : c.keepers){
		r.fill(k.key.bytes);
		k.owner = r.u32();
		k.region = r.u32();
	}
	c.deciders = read_keys(r);
	std::ranges::for_each(c.replicas, [&r](uint32_t &n) { n = r.u32(); });
	for (uint32_t *n : {&c.erasure_data, &c.erasure_parity, &c.critical_approvals, &c.repair_delay_archive_s,
	                    &c.repair_delay_critical_s}){
		*n = r.u32();
	}
	c.formats.resize(r.u8());
	for (std::string &f : c.formats){
		const ByteView text = r.blob(MAX_FORMAT_BYTES);
		f.resize(text.size());
		std::ranges::transform(text, f.begin(), [](std::byte b) { return static_cast<char>(b); });
	}
	if (!r.at_end() || !std::ranges::equal(encode_charter(c), in)){
		return Error{"charter of " + std::to_string(in.size()) + " bytes is malformed"};
	}
	return c;
}

Bytes encode_sealed(const SealedCharter &sealed){
	Bytes out;
	Writer w(out);
	w.blob(encode_charter(sealed.charter));
	for (const Seal &s : sealed.seals){
		w.fixed(std::as_bytes(std::span(s.founder.bytes)));
		w.fixed(std::as_bytes(std::span(s.signature)));
	}
	return out;
}

// the seals take the rest of the bytes, so their count is bounded by the input's size
Result<SealedCharter> decode_sealed(ByteView in){
	Reader r(in);
	const Result<Charter> charter = decode_charter(r.blob(MAX_CHARTER_BYTES));
	GFS_TRY(charter);
	SealedCharter out{.charter = charter.value(), .seals = {}};
	out.seals.resize(r.remaining() / SEAL_BYTES);
	for (Seal &s : out.seals){
		r.fill(s.founder.bytes);
		r.fill(s.signature);
	}
	return r.at_end() ? Result<SealedCharter>(std::move(out))
	                  : Error{"sealed charter of " + std::to_string(in.size()) + " bytes is malformed"};
}

Seal seal(const Charter &charter, const KeyPair &founder){
	return Seal{.founder = founder.public_key, .signature = sign(founder, DOMAIN, encode_charter(charter))};
}

Result<void> sound(const Charter &charter){
	const char *why = unsound(charter);
	return why == nullptr ? Result<void>()
	                      : Result<void>(Error{"charter " + std::to_string(charter.version) + " " + why});
}

Result<void> sealed(const Charter &charter, std::span<const Seal> seals, const Charter &by){
	const Bytes message = encode_charter(charter);
	std::set<PeerId> signers;
	for (const Seal &s : seals){
		if (std::ranges::find(by.founders, s.founder) != by.founders.end() &&
		    signature_valid(s.founder, DOMAIN, message, s.signature)){
			signers.insert(s.founder);
		}
	}
	if (signers.size() >= by.quorum){
		return {};
	}
	const size_t other = seals.size() - std::min(seals.size(), signers.size());
	return Error{
		"charter " + std::to_string(charter.version) + " is sealed by " + std::to_string(signers.size()) +
		" of the " + std::to_string(by.quorum) + " founders it needs" +
		(other == 0 ? "" : " (" + std::to_string(other) + " seals are over another text or by no founder)")};
}

Result<void> succeeds(const Charter &current, const Charter &next, std::span<const Seal> seals){
	if (next.guild != current.guild || next.version != current.version + 1){
		return Error{"charter " + std::to_string(next.version) + " does not follow charter " +
		             std::to_string(current.version) + " of this guild"};
	}
	const Result<void> kept = sound(next);
	return kept.ok() ? sealed(next, seals, current) : kept;
}

Result<void> takes(const Charter &kept, const Charter &next, std::span<const Seal> seals){
	if (next.version > kept.version){
		return succeeds(kept, next, seals);
	}
	if (encode_charter(next) == encode_charter(kept)){
		return {};
	}
	return Error{version_of(next) + (next.version < kept.version ? " is older than " : " is not ") + "the " +
	             version_of(kept) + " this member accepted"};
}

}  // namespace gfs
