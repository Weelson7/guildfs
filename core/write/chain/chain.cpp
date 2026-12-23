#include "write/chain/chain.hpp"

#include <algorithm>

#include "common/clock.hpp"
#include "common/config.hpp"

namespace gfs{

// the unit goes in parts of CHAIN_PART_BYTES, one after the other: the first target takes a part
// and answers while it passes the one before on. The last part's answer is each target's
// acknowledgement, in order; the count stops at the first one missing or not signed by its target.
size_t ChainWriter::send(const UnitWrite &w) const{
	Result<Bytes> sent = Bytes{};
	for (uint64_t at = 0; sent.ok() && (at == 0 || at < w.size); at += CHAIN_PART_BYTES){
		const Bytes payload = w.chained(at);
		sent = payload.empty() ? Result<Bytes>(Error{"no signer"})
		                       : w.call(Call{.to = w.targets.front(),
		                                     .type = FrameType::shard_put_chain,
		                                     .payload = payload,
		                                     .timeout = transfer_timeout(w.size) * w.targets.size()});
	}
	const ByteView acks = sent.ok() ? ByteView(sent.value()) : ByteView{};
	const size_t told = std::min(acks.size() / SIGNATURE_SIZE, w.targets.size());
	size_t stored = 0;
	while (stored < told &&
	       w.acked(w.targets[stored], acks.subspan(stored * SIGNATURE_SIZE, SIGNATURE_SIZE))){
		++stored;
	}
	return stored;
}

}  // namespace gfs
