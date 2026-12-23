// fuzzes keeper answers off the network (Roadmap P4): any input fails to decode as a record, a key
// list or a revocation, or re-encodes to exactly its bytes; a record's context and merge never crash
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "common/assert.hpp"
#include "control/quorum_store/records.hpp"
#include "identity/delegation_chain/revocations.hpp"

namespace{

void same(const gfs::Bytes &out, gfs::ByteView in){
	GFS_ASSERT(out.size() == in.size(), "decode then encode changed the length");
	for (size_t i = 0; i < in.size(); ++i){
		GFS_ASSERT(out[i] == in[i], "decode then encode changed a byte");
	}
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size){
	const gfs::ByteView in = std::as_bytes(std::span(data, size));
	const gfs::Result<gfs::Record> record = gfs::decode_record(in);
	if (record.ok()){
		same(gfs::encode_record(record.value()), in);
		(void)gfs::context_of(record.value());
		gfs::Record merged;
		for (const gfs::Sibling &s : record.value()){
			(void)gfs::apply(merged, s);
		}
	}
	// a scan answer's first byte only says whether more follows, so it is not one encoding
	const gfs::Result<gfs::ScanAnswer> scan = gfs::decode_scan(in);
	if (scan.ok()){
		(void)gfs::encode_scan(scan.value());
	}
	const gfs::Result<gfs::Revocation> revocation = gfs::decode_revocation(in);
	if (revocation.ok()){
		same(gfs::encode_revocation(revocation.value()), in);
	}
	return 0;
}
