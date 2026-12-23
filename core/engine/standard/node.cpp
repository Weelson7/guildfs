#include <algorithm>
#include <iterator>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include "common/clock.hpp"
#include "engine/standard/segment_io.hpp"
#include "wire/bytes.hpp"
#include "wire/unit_ref.hpp"

namespace gfs{

Bytes chain_message(const UnitRef &ref, std::span<const PeerId> holders){
	Bytes out;
	encode_unit_ref(ref, out);
	std::ranges::for_each(
		holders, [&out](const PeerId &h) { std::ranges::copy(view(h.bytes), std::back_inserter(out)); });
	return out;
}

Bytes chain_ack(const KeyPair &holder, const UnitRef &ref){
	const Signature sig = sign(holder, ACK_DOMAIN, chain_message(ref, std::span(&holder.public_key, 1)));
	const auto bytes = std::as_bytes(std::span(sig));
	return {bytes.begin(), bytes.end()};
}

bool ack_valid(const UnitRef &ref, const PeerId &holder, ByteView ack){
	Signature sig{};
	if (ack.size() != sig.size()){
		return false;
	}
	std::ranges::copy(ack, std::as_writable_bytes(std::span(sig)).begin());
	return signature_valid(holder, ACK_DOMAIN, chain_message(ref, std::span(&holder, 1)), sig);
}

Bytes encode_chain_put(const ChainPut &put){
	Bytes out;
	encode_unit_ref(put.ref, out);
	Writer w(out);
	w.fixed(std::as_bytes(std::span(put.writer.subject.bytes)));
	w.fixed(std::as_bytes(std::span(put.signature)));
	w.blob(put.writer.proof);
	w.u8(static_cast<uint8_t>(put.holders.size()));
	std::ranges::for_each(put.holders, [&w](const PeerId &h) { w.fixed(view(h.bytes)); });
	w.varint(put.offset);
	w.varint(std::max<uint64_t>(put.size, put.offset + put.bytes.size()));
	w.fixed(put.bytes);
	return out;
}

Result<ChainPut> decode_chain_put(ByteView in){
	const Result<UnitRef> ref = decode_unit_ref(in);
	GFS_TRY(ref);
	ChainPut out{.ref = ref.value(), .writer = {}, .signature = {}, .holders = {}, .bytes = {}};
	Reader r(in.subspan(UNIT_REF_SIZE));
	r.fill(out.writer.subject.bytes);
	r.fill(out.signature);
	const ByteView proof = r.blob(MAX_PROOF_BYTES);
	out.writer.proof.assign(proof.begin(), proof.end());
	out.holders.resize(r.u8());
	std::ranges::for_each(out.holders, [&](PeerId &h) { r.fill(h.bytes); });
	out.offset = r.varint();
	out.size = r.varint();
	const std::set<PeerId> distinct(out.holders.begin(), out.holders.end());
	if (!r.ok() || out.holders.empty() || out.holders.size() > MAX_REPLICAS ||
	    distinct.size() != out.holders.size() || out.size > MAX_UNIT_BYTES || out.offset > out.size ||
	    r.remaining() > out.size - out.offset){
		return Error{"node: a malformed chained put of " + std::to_string(in.size()) + " bytes"};
	}
	out.bytes = in.subspan(in.size() - r.remaining());
	return out;
}

// a chained put on its way through this peer
struct Chains::Flow{
	Bytes frame;             // the put as if it came whole: its head, then the unit as its parts fill it
	uint64_t size = 0;       // of the unit
	std::set<uint64_t> got;  // where the parts that arrived start
	uint64_t received = 0;
	std::chrono::steady_clock::time_point touched;
	// a mutex of its own, not the flows': a flow dropped under theirs waits for its threads. The
	// part that makes the unit whole at the next holder is answered with their acknowledgements.
	std::mutex answered;
	Bytes acks;
	std::vector<std::jthread> passing;  // each sends one part on; joined when the flow goes
};

void Chains::stop(){
	const std::scoped_lock lock(mutex_);
	stopping_ = true;
	flows_.clear();
}

// the flow a part of `p` belongs to, made by the first of its parts to arrive: none once stopped,
// for a unit of another size, or with no memory left for one more. Flows no part reached for twice
// as long as one may take are dropped.
std::shared_ptr<Chains::Flow> Chains::flow_of(const ChainPut &p){
	const auto now = std::chrono::steady_clock::now();
	uint64_t held = 0;
	std::erase_if(flows_, [&](const auto &entry){
		held += entry.second->size;
		return entry.second->touched + 2 * transfer_timeout(CHAIN_PART_BYTES) < now;
	});
	std::shared_ptr<Flow> f = flows_.contains(p.ref) ? flows_.at(p.ref) : nullptr;
	if (!f && !stopping_ && held + p.size <= MEM_LIMIT / 2){
		ChainPut head = p;
		head.offset = 0;
		head.bytes = {};
		f = flows_[p.ref] = std::make_shared<Flow>();
		f->frame = encode_chain_put(head);
		f->frame.resize(f->frame.size() + p.size);
		f->size = p.size;
	}
	if (f && f->size == p.size){
		f->touched = now;
		return f;
	}
	return nullptr;
}

// sends `part` to the next holder, and keeps the acknowledgements if it answers with them
void Chains::pass(Flow &flow, Call next, const Bytes &part) const{
	next.payload = part;
	Result<Bytes> answer = transport_->call(next);
	const std::scoped_lock answered(flow.answered);
	if (answer.ok() && !answer.value().empty()){
		flow.acks = std::move(answer).value();
	}
}

// only a put its writer signed goes on, so no one makes holders pass on frames for nothing; the
// next holder and this one's store check the writer's WRITE. A part goes on by a thread of its own.
Result<Bytes> Chains::part(ByteView payload, const std::function<Result<Bytes>(ByteView)> &store){
	const Result<ChainPut> put = decode_chain_put(payload);
	if (!put.ok() ||
	    !signature_valid(put.value().writer.subject, CHAIN_DOMAIN,
	                     chain_message(put.value().ref, put.value().holders), put.value().signature)){
		return store(payload);  // the node says why it takes none of it
	}
	const ChainPut &p = put.value();
	const auto at = std::ranges::find(p.holders, self_.public_key);
	std::unique_lock lock(mutex_);
	const std::shared_ptr<Flow> f = flow_of(p);
	if (!f){
		return Error{"node: a part of a chained put of another size, or no room for one more"};
	}
	if (f->got.insert(p.offset).second){
		std::ranges::copy(p.bytes, f->frame.end() - static_cast<std::ptrdiff_t>(p.size - p.offset));
		f->received += p.bytes.size();
	}
	if (at != p.holders.end() && at + 1 != p.holders.end()){
		const Call next{.to = *(at + 1),
		                .type = FrameType::shard_put_chain,
		                .timeout = transfer_timeout(p.size) * static_cast<uint64_t>(p.holders.end() - at)};
		f->passing.emplace_back([this, flow = f.get(), next, part = Bytes(payload.begin(), payload.end())]{
			pass(*flow, next, part);
		});
	}
	if (f->received < p.size){
		return Bytes{};
	}
	flows_.erase(p.ref);
	lock.unlock();
	const Result<Bytes> stored = store(f->frame);
	f->passing.clear();
	Bytes acks = chain_ack(self_, p.ref);
	acks.insert(acks.end(), f->acks.begin(), f->acks.end());
	return stored.ok() ? Result<Bytes>(acks) : stored;
}

Result<Bytes> Node::handle(const Credential &from, FrameType type, ByteView payload){
	switch (type){
		case FrameType::shard_put:
			return put(from, payload);
		case FrameType::shard_get:
			return get(from, payload);
		case FrameType::shard_remove:
			return remove(from, payload);
		case FrameType::shard_pieces:
			return pieces(from, payload);
		case FrameType::shard_list:
			return list(from, payload);
		case FrameType::shard_put_chain:
			return chained(from, payload);
		case FrameType::ping:
			return Bytes{};  // the session already proved who asks
		case FrameType::record_get:
		case FrameType::record_put:
		case FrameType::record_scan:
		case FrameType::probe_request:
			break;  // a keeper's RecordReplica, or the peer's Liveness, answers these
	}
	return Error{"node: frame type " + std::to_string(static_cast<unsigned>(type)) + " from peer " +
	             short_hex(from.subject) + " is not served here"};
}

Result<Bytes> Node::put(const Credential &from, ByteView payload){
	const Result<UnitRef> ref = decode_unit_ref(payload);
	Result<void> allowed =
		ref.ok() ? identity_->authorize(from, ref.value().layer, Capability::write) : ref.error();
	if (!allowed.ok() && ref.ok() && identity_->authorize(from, ref.value().layer, Capability::keeper).ok()){
		allowed = {};
	}
	const Result<void> stored =
		allowed.ok() ? storage_->put(ref.value(), payload.subspan(UNIT_REF_SIZE)) : allowed;
	return stored.ok() ? Result<Bytes>(Bytes{}) : Result<Bytes>(stored.error());
}

// a request naming exactly one unit and `extra` bytes after it, from a caller holding `needed`
// in the unit's layer
Result<UnitRef> Node::unit_request(const Credential &from, ByteView payload, Capability needed,
                                   size_t extra) const{
	const Result<UnitRef> ref = decode_unit_ref(payload);
	GFS_TRY(ref);
	if (payload.size() != UNIT_REF_SIZE + extra){
		return Error{"node: a request from " + short_hex(from.subject) + " has " +
		             std::to_string(payload.size()) + " bytes, not " + std::to_string(UNIT_REF_SIZE + extra)};
	}
	const Result<void> allowed = identity_->authorize(from, ref.value().layer, needed);
	return allowed.ok() ? ref : Result<UnitRef>(allowed.error());
}

Result<Bytes> Node::get(const Credential &from, ByteView payload){
	const Result<UnitRef> ref = unit_request(from, payload, Capability::read, 2 * sizeof(uint32_t));
	GFS_TRY(ref);
	Reader r(payload.subspan(UNIT_REF_SIZE));
	const uint32_t first = r.u32();
	const uint32_t count = r.u32();
	if (count == 0 || count > PIECES_PER_CALL){
		return Error{"node: a fetch of " + std::to_string(count) + " pieces"};
	}
	return storage_->read(ref.value(), uint64_t{first} * PIECE_SIZE, uint64_t{count} * PIECE_SIZE);
}

Result<Bytes> Node::pieces(const Credential &from, ByteView payload){
	const Result<UnitRef> ref = unit_request(from, payload, Capability::read);
	const Result<UnitPieces> pieces = ref.ok() ? storage_->pieces(ref.value()) : ref.error();
	return pieces.ok() ? Result<Bytes>(encode_pieces(pieces.value())) : Result<Bytes>(pieces.error());
}

// signed by its writer, who holds WRITE in the unit's layer, whoever forwarded it
Result<Bytes> Node::chained(const Credential &from, ByteView payload){
	const Result<ChainPut> put = decode_chain_put(payload);
	GFS_TRY(put);
	const ChainPut &p = put.value();
	if (!signature_valid(p.writer.subject, CHAIN_DOMAIN, chain_message(p.ref, p.holders), p.signature) ||
	    p.bytes.size() != p.size){
		return Error{"node: a chained put from " + short_hex(from.subject) +
		             " is not signed by its writer, or not whole"};
	}
	const Result<void> allowed = identity_->authorize(p.writer, p.ref.layer, Capability::write);
	const Result<void> stored = allowed.ok() ? storage_->put(p.ref, p.bytes) : allowed;
	return stored.ok() ? Result<Bytes>(Bytes{}) : Result<Bytes>(stored.error());
}

// a purge's cutoff: a unit stored within PURGE_WRITE_WINDOW of this holder's own clock is neither
// listed nor freed, whatever cutoff the caller gives, as a write in flight may share it
uint64_t Node::cutoff(ByteView payload) const{
	const uint64_t now = clock_();
	return std::min(now - std::min(now, to_us(PURGE_WRITE_WINDOW)),
	                Reader(payload.subspan(UNIT_REF_SIZE)).u64());
}

Result<Bytes> Node::remove(const Credential &from, ByteView payload){
	const Result<UnitRef> ref = unit_request(from, payload, Capability::remove, sizeof(uint64_t));
	const Result<void> removed = ref.ok() ? storage_->remove(ref.value(), cutoff(payload)) : ref.error();
	return removed.ok() ? Result<Bytes>(Bytes{}) : Result<Bytes>(removed.error());
}

// the ids, in order, of the first UNITS_PER_LIST units of the request's layer after its unit that
// were stored before the cutoff
Result<Bytes> Node::list(const Credential &from, ByteView payload) const{
	const Result<UnitRef> after = unit_request(from, payload, Capability::remove, sizeof(uint64_t));
	Result<std::vector<UnitRef>> units =
		after.ok() ? storage_->stored_before(cutoff(payload)) : after.error();
	GFS_TRY(units);
	std::erase_if(units.value(),
	              [&](const UnitRef &u) { return u.layer != after.value().layer || u <= after.value(); });
	std::ranges::sort(units.value());
	Bytes out;
	for (size_t i = 0; i < std::min(units.value().size(), UNITS_PER_LIST); ++i){
		const ByteView id = view(units.value()[i].id.bytes);
		out.insert(out.end(), id.begin(), id.end());
	}
	return out;
}

}  // namespace gfs
