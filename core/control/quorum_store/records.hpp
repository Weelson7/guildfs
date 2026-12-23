// path records as QuorumStore keeps them (Architecture §13.2): multi-value registers with dotted
// version vectors (Preguiça et al., 2012). A sibling is obsolete once another's past covers its dot,
// so replicas converge whatever order writes arrive in. Each sibling is signed over the key, and its
// writer id hashes the signer's key and a salt, so nobody writes under another's id. Value types;
// encoding is canonical, siblings in dot order.
#pragma once

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include "common/crypto.hpp"
#include "common/result.hpp"
#include "common/types.hpp"
#include "manifest/version_vector.hpp"

namespace gfs{

struct Dot{
	PeerId writer;
	uint64_t counter = 0;
	auto operator<=>(const Dot &) const = default;
};

using Salt = std::array<uint8_t, ID_SIZE>;

struct Sibling{
	Dot dot;
	VersionVector past;  // what the writer had read
	Bytes value;
	Credential signer;  // its key, and its chain
	Salt salt{};        // what, with the signer's key, makes dot.writer
	Signature signature{};
};

// the writer id of `signer` under `salt`, one per durable counter, so a member writing from two
// places has two
[[nodiscard]] PeerId writer_id(const PeerId &signer, const Salt &salt);
// signs `s`, stored under `key`, as `signer`, whose key it records
void sign_sibling(ByteView key, const KeyPair &signer, Sibling &s);
// whether `s`, stored under `key`, is signed by its signer and its dot is that signer's
[[nodiscard]] bool sibling_signed(ByteView key, const Sibling &s);

using Record = std::vector<Sibling>;  // in dot order, at most MAX_RECORD_SIBLINGS

[[nodiscard]] Bytes encode_record(const Record &record);
[[nodiscard]] Result<Record> decode_record(ByteView in);

// adds `sibling` unless it is there or obsolete, and drops the siblings it replaces; with
// `append_only`, adds it unless its dot is there and drops nothing. Refused, `record` unchanged,
// past MAX_RECORD_SIBLINGS.
[[nodiscard]] Result<void> apply(Record &record, const Sibling &sibling, bool append_only = false);

// everything the record's siblings cover: the context of a write that saw them all
[[nodiscard]] Result<VersionVector> context_of(const Record &record);

// answer to record_scan: whether keys follow the last one, then each key and its record
struct ScanAnswer{
	bool more = false;
	std::vector<std::pair<Bytes, Bytes>> records;  // in key order
};
[[nodiscard]] Bytes encode_scan(const ScanAnswer &answer);
[[nodiscard]] Result<ScanAnswer> decode_scan(ByteView in);

}  // namespace gfs
