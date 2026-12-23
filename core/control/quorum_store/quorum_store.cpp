#include "control/quorum_store/quorum_store.hpp"

#include <algorithm>
#include <iterator>
#include <set>
#include <string>
#include <utility>

#include "common/clock.hpp"
#include "common/crypto.hpp"
#include "common/parallel.hpp"
#include "control/quorum_store/records.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

// rounds a put asks its replicas at most; another put of its key waits that long for it
constexpr uint32_t ASK_ROUNDS = 2;

// a majority of the replicas, METADATA_QUORUM for METADATA_REPLICAS
size_t quorum_of(size_t replicas) { return replicas / 2 + 1; }
static_assert(METADATA_REPLICAS / 2 + 1 == METADATA_QUORUM);

// a key as a blob, then `rest`: the payload of record_put
Bytes keyed(ByteView key, ByteView rest){
	Bytes out;
	Writer w(out);
	w.blob(key);
	w.fixed(rest);
	return out;
}

// names the first keeper that failed, or says the answers could not be used
Error failed(const std::string &what, const std::vector<Result<Bytes>> &answers, size_t answered,
             size_t needed){
	const auto first = std::ranges::find_if(answers, [](const Result<Bytes> &a) { return !a.ok(); });
	return Error{"quorum_store: " + what + ": " + std::to_string(answered) + " of " + std::to_string(needed) +
	             " keepers needed answered" +
	             (first == answers.end() ? "; the others' records do not decode or merge"
	                                     : "; " + first->error().message)};
}

// the key read, and whether a sibling there never replaces another
struct Asked{
	ByteView key;
	bool append_only = false;
};

// the answers merged: `held[i]` is replica i's record, if it counts
struct Merge{
	std::vector<Record> held;
	Record merged;
	size_t answered = 0;
};

// merges the answers that decode, from answer `first` on. One that would break a bound counts as no
// answer. An unsigned sibling is never merged: its past could cover every dot and hide the signed ones.
Merge collect(const std::vector<Result<Bytes>> &answers, const Asked &asked, size_t first){
	Merge out{.held = std::vector<Record>(answers.size()), .merged = {}, .answered = 0};
	for (size_t n = 0; n < answers.size(); ++n){
		const size_t i = (first + n) % answers.size();
		Result<Record> record =
			answers[i].ok() ? decode_record(answers[i].value()) : Result<Record>(answers[i].error());
		if (record.ok()){
			std::erase_if(record.value(), [&](const Sibling &s) { return !sibling_signed(asked.key, s); });
		}
		Record next = out.merged;
		for (size_t j = 0; record.ok() && j < record.value().size(); ++j){
			const Result<void> applied = gfs::apply(next, record.value()[j], asked.append_only);
			record = applied.ok() ? std::move(record) : Result<Record>(applied.error());
		}
		if (record.ok() && context_of(next).ok()){
			out.held[i] = std::move(record).value();
			out.merged = std::move(next);
			++out.answered;
		}
	}
	return out;
}

// the merge that counts the most answers, starting from each answer in turn until a quorum agrees,
// so a drifted replica merged first cannot shut out the others
Merge best_merge(const std::vector<Result<Bytes>> &answers, const Asked &asked, size_t quorum){
	Merge best;
	for (size_t first = 0; first < answers.size() && best.answered < quorum; ++first){
		Merge tried = collect(answers, asked, first);
		if (tried.answered > best.answered){
			best = std::move(tried);
		}
	}
	return best;
}

}  // namespace

QuorumStore::QuorumStore(QuorumServices services, Topology keepers)
	: services_(std::move(services)), keepers_(std::move(keepers)){
	const auto until = std::chrono::steady_clock::now() + services_.down_memory;
	std::ranges::for_each(services_.unreached,
	                      [&](const PeerId &p) { down_until_.insert_or_assign(p, until); });
}

Topology QuorumStore::layout() const{
	const std::shared_lock lock(layout_mutex_);
	return keepers_;
}

QuorumStore::Keepers QuorumStore::keepers() const{
	const std::shared_lock lock(layout_mutex_);
	return {.current = keepers_, .previous = previous_};
}

Result<void> QuorumStore::publish_layout(const Topology &next){
	const std::scoped_lock lock(layout_mutex_);
	if (next.epoch <= keepers_.epoch){
		return Error{"quorum_store: layout epoch " + std::to_string(next.epoch) +
		             " is not above the current " + std::to_string(keepers_.epoch)};
	}
	previous_ = std::exchange(keepers_, next);
	return {};
}

Result<std::vector<PeerId>> QuorumStore::replicas_for(const Keepers &at, ByteView key, bool both) const{
	std::vector<PeerId> out;
	const bool previous = both && !at.previous.peers.empty();
	for (const Topology *layout : {&at.current, previous ? &at.previous : &at.current}){
		const size_t count = std::min<size_t>(METADATA_REPLICAS, layout->peers.size());
		const Result<std::vector<PeerId>> placed =
			services_.place(*layout, UnitId{.bytes = hash_bytes(key).bytes}, static_cast<uint32_t>(count));
		GFS_TRY(placed);
		std::ranges::copy_if(placed.value(), std::back_inserter(out),
		                     [&](const PeerId &p) { return std::ranges::find(out, p) == out.end(); });
	}
	return out;
}

std::vector<bool> QuorumStore::down_now(const std::vector<PeerId> &peers) const{
	const auto now = std::chrono::steady_clock::now();
	std::vector<bool> out(peers.size());
	const std::scoped_lock lock(down_mutex_);
	for (size_t i = 0; i < peers.size(); ++i){
		out[i] = down_until_[peers[i]] > now;
	}
	return out;
}

// makes `call` to each peer i with `asking[i]`, its answer into out[i], and remembers who failed
void QuorumStore::ask_some(const std::vector<PeerId> &peers, const std::vector<bool> &asking,
                           const Call &call, std::vector<Result<Bytes>> &out) const{
	const auto now = std::chrono::steady_clock::now();
	for_each_parallel(peers.size(), services_.parallel ? services_.parallel_calls : 1, [&](size_t i){
		if (asking[i]){
			Call to_peer = call;
			to_peer.to = peers[i];
			out[i] = services_.call(to_peer);
		}
	});
	const std::scoped_lock lock(down_mutex_);
	for (size_t i = 0; i < peers.size(); ++i){
		if (asking[i]){
			down_until_.insert_or_assign(peers[i], out[i].ok() ? now : now + services_.down_memory);
		}
	}
}

std::vector<Result<Bytes>> QuorumStore::ask(const std::vector<PeerId> &peers, FrameType type,
                                            ByteView payload, uint64_t answer_bytes) const{
	std::vector<Result<Bytes>> out(peers.size(), Result<Bytes>(Error{"down moments ago"}));
	const Call call{.type = type,
	                .payload = payload,
	                .timeout = transfer_timeout(std::max<uint64_t>(payload.size(), answer_bytes))};
	const size_t quorum = quorum_of(peers.size());
	std::vector<bool> skipped = down_now(peers);
	if (static_cast<size_t>(std::ranges::count(skipped, false)) < quorum){
		skipped.assign(peers.size(), false);
	}
	std::vector<bool> asking = skipped;
	asking.flip();
	ask_some(peers, asking, call, out);
	// the others fell short: a skipped keeper may be back
	const auto answered = std::ranges::count_if(out, [](const Result<Bytes> &a) { return a.ok(); });
	if (static_cast<size_t>(answered) < quorum && std::ranges::count(skipped, true) > 0){
		ask_some(peers, skipped, call, out);
	}
	return out;
}

// During a layout change the previous replicas are asked too, so read repair moves a record.
Result<Versioned> QuorumStore::get(ByteView key){
	const Keepers at = keepers();
	const Result<std::vector<PeerId>> replicas = replicas_for(at, key, true);
	if (!replicas.ok()){
		return Error{"quorum_store: get: " + replicas.error().message};
	}
	return settle(at, key, replicas.value(),
	              ask(replicas.value(), FrameType::record_get, key, MAX_RECORD_BYTES));
}

Result<Versioned> QuorumStore::settle(const Keepers &at, ByteView key, const std::vector<PeerId> &replicas,
                                      const std::vector<Result<Bytes>> &answers) const{
	const size_t current = std::min<size_t>(METADATA_REPLICAS, at.current.peers.size());
	const size_t quorum = quorum_of(current);
	const bool append_only = services_.append_only && services_.append_only(key);
	const auto [held, merged, answered] = best_merge(answers, {key, append_only}, quorum);
	if (answered == 0){
		return failed("get", answers, answered, quorum);
	}
	// only the current layout's replicas make a quorum; the previous one's only add records
	const auto in_current =
		std::count_if(answers.begin(), answers.begin() + static_cast<std::ptrdiff_t>(current),
	                  [](const Result<Bytes> &a) { return a.ok(); });
	const Bytes whole = encode_record(merged);
	for (size_t i = 0; i < held.size(); ++i){
		if (answers[i].ok() && encode_record(held[i]) != whole){
			(void)services_.call({.to = replicas[i],
			                      .type = FrameType::record_put,
			                      .payload = keyed(key, whole),
			                      .timeout = transfer_timeout(whole.size())});
		}
	}
	const VersionVector context = context_of(merged).value();  // collect kept it valid
	Versioned out{.context = context.encode(),
	              .complete = answered >= quorum && static_cast<size_t>(in_current) >= quorum};
	std::ranges::transform(merged, std::back_inserter(out.siblings), &Sibling::value);
	std::ranges::sort(out.siblings);
	return out;
}

bool QuorumStore::claim(const Bytes &key){
	std::unique_lock lock(writing_mutex_);
	const auto rounds = std::chrono::duration_cast<std::chrono::milliseconds>(
		ASK_ROUNDS * transfer_timeout(MAX_RECORD_BYTES));
	const auto wait = services_.put_wait.count() > 0 ? services_.put_wait : rounds;
	const bool free = written_.wait_for(lock, wait, [&] { return !writing_.contains(key); });
	if (free){
		writing_.insert(key);
	}
	return free;
}

void QuorumStore::release(const Bytes &key){
	const std::scoped_lock lock(writing_mutex_);
	writing_.erase(key);
	written_.notify_all();
}

Result<void> QuorumStore::put(ByteView key, ByteView value, ByteView context){
	if (!services_.next_counter || services_.signer == nullptr){
		return Error{"quorum_store: put: this store only reads"};
	}
	if (key.size() > MAX_KEY_BYTES){
		return Error{"quorum_store: put: a key of " + std::to_string(key.size()) + " bytes"};
	}
	const Bytes claimed(key.begin(), key.end());
	if (!claim(claimed)){
		return Error{"quorum_store: put: another put of this key is still in flight"};
	}
	Result<void> stored = put_claimed(key, value, context);
	release(claimed);
	return stored;
}

Result<void> QuorumStore::put_claimed(ByteView key, ByteView value, ByteView context){
	Result<VersionVector> past =
		context.empty() ? Result<VersionVector>(VersionVector{}) : VersionVector::decode(context);
	std::unique_lock counting(counter_mutex_);
	const Result<uint64_t> counter = past.ok() ? services_.next_counter() : past.error();
	counting.unlock();
	const Keepers at = keepers();
	const Result<std::vector<PeerId>> replicas = counter.ok() ? replicas_for(at, key, true) : counter.error();
	if (!replicas.ok()){
		return Error{"quorum_store: put: " + replicas.error().message};
	}
	Sibling sibling{.dot = {.writer = writer_id(services_.signer->public_key, services_.salt),
	                        .counter = counter.value()},
	                .past = std::move(past).value(),
	                .value = Bytes(value.begin(), value.end()),
	                .signer = {.subject = {}, .proof = services_.proof},
	                .salt = services_.salt};
	sign_sibling(key, *services_.signer, sibling);
	const std::vector<Result<Bytes>> answers =
		ask(replicas.value(), FrameType::record_put, keyed(key, encode_record(Record{sibling})));
	// during a layout change a put needs a quorum in each layout, so a member on either reads it
	for (const Topology *layout : {&at.current, &at.previous}){
		const size_t count = std::min<size_t>(METADATA_REPLICAS, layout->peers.size());
		const Result<std::vector<PeerId>> own = replicas_for({.current = *layout, .previous = {}}, key);
		size_t stored = 0;
		for (size_t i = 0; own.ok() && i < replicas.value().size(); ++i){
			stored += answers[i].ok() && std::ranges::count(own.value(), replicas.value()[i]) > 0 ? 1 : 0;
		}
		if (stored < quorum_of(count) && (count > 0 || layout == &at.current)){
			return failed("put", answers, stored, quorum_of(count));
		}
	}
	return {};
}

// one round of a scan: what each keeper holds after a key, and how far those with more to give went
struct QuorumStore::Round{
	std::map<Bytes, std::map<PeerId, Bytes>> held;  // by key, each keeper's record
	std::set<PeerId> answered;
	std::optional<Bytes> upto;  // the last key every keeper that has more has passed
	std::string silent;         // why a keeper that did not answer did not
};

// a keeper may answer anything: only keys under the prefix count
QuorumStore::Round QuorumStore::round(const std::vector<PeerId> &all, const ScanFrom &from) const{
	Bytes request;
	Writer w(request);
	w.blob(from.prefix);
	w.blob(from.after);
	const std::vector<Result<Bytes>> answers = ask(all, FrameType::record_scan, request, SCAN_BYTES);
	Round out;
	for (size_t i = 0; i < all.size(); ++i){
		Result<ScanAnswer> answer =
			answers[i].ok() ? decode_scan(answers[i].value()) : Result<ScanAnswer>(answers[i].error());
		if (!answer.ok()){
			out.silent = answer.error().message;
			continue;
		}
		out.answered.insert(all[i]);
		Bytes last(from.after.begin(), from.after.end());
		for (auto &[key, record] : answer.value().records){
			last = std::max(last, key);
			if (key.size() >= from.prefix.size() &&
			    std::ranges::equal(from.prefix, ByteView(key).first(from.prefix.size()))){
				out.held[key].emplace(all[i], std::move(record));
			}
		}
		if (answer.value().more){
			out.upto = out.upto ? std::min(*out.upto, last) : last;
		}
	}
	return out;
}

// the record of `key` as its replicas answered a scan's round: one that answered without the key
// holds nothing of it
Result<Versioned> QuorumStore::scanned(const Keepers &at, const Bytes &key, const Round &in) const{
	const Result<std::vector<PeerId>> replicas = replicas_for(at, key, true);
	GFS_TRY(replicas);
	std::vector<Result<Bytes>> answers;
	const std::map<PeerId, Bytes> &held = in.held.at(key);
	for (const PeerId &p : replicas.value()){
		const auto record = held.find(p);
		Result<Bytes> answer = Error{"did not answer the scan"};
		if (in.answered.contains(p)){
			answer = record == held.end() ? encode_record({}) : record->second;
		}
		answers.push_back(std::move(answer));
	}
	return settle(at, key, replicas.value(), answers);
}

// every keeper is asked, the previous layout's included, a page at a time; a key's record is merged
// from its own replicas, as a get merges it. Complete while fewer keepers are silent than a
// quorum, since every acknowledged key is on a quorum of its replicas.
Result<Scan> QuorumStore::scan(const ScanFrom &from){
	const Keepers at = keepers();
	std::set<PeerId> both;
	for (const Topology *layout : {&at.current, &at.previous}){
		std::ranges::transform(layout->peers, std::inserter(both, both.end()), &PeerDescriptor::id);
	}
	const std::vector<PeerId> all(both.begin(), both.end());
	const size_t quorum = quorum_of(std::min<size_t>(METADATA_REPLICAS, all.size()));
	Scan out;
	Bytes after(from.after.begin(), from.after.end());
	for (uint64_t bytes = 0; !out.more;){
		const Round in = round(all, {.prefix = from.prefix, .after = after});
		if (in.answered.empty() || (in.upto && *in.upto <= after)){
			return Error{"quorum_store: scan: no keeper answered, or one passed no key; " + in.silent};
		}
		out.complete = out.complete && all.size() - in.answered.size() < quorum;
		for (const auto &[key, held] : in.held){
			if (key <= after || (in.upto && key > *in.upto)){
				continue;  // read already, or the next round's
			}
			// a key none of whose replicas answered is missing from the list
			const Result<Versioned> record = scanned(at, key, in);
			out.complete = out.complete && record.ok();
			if (record.ok() && !record.value().siblings.empty()){
				bytes += key.size() + held.begin()->second.size();
				out.records.push_back({.key = key, .record = record.value()});
			}
		}
		if (!in.upto){
			break;
		}
		after = *in.upto;
		out.more = bytes >= from.budget;
	}
	return out;
}

}  // namespace gfs
