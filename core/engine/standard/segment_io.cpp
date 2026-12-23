#include "engine/standard/segment_io.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "common/assert.hpp"
#include "common/clock.hpp"
#include "common/crypto.hpp"
#include "common/parallel.hpp"
#include "wire/bytes.hpp"
#include "wire/unit_ref.hpp"

namespace gfs{

namespace{

// whether every unit is the same, as replicas are
bool replicated(const std::vector<UnitId> &ids){
	return std::ranges::all_of(ids, [&](const UnitId &id) { return id == ids.front(); });
}

// plain bytes per sealed piece
uint64_t plain_piece(const Services &s) { return PIECE_SIZE - s.cipher->overhead(); }

// `plain` sealed piece by piece, on piece_threads threads. Every piece but the last seals to
// exactly PIECE_SIZE bytes, so the units' pieces are the cipher's, and each thread writes its own.
// Where `hashes` has a slot per piece, each sealed piece is hashed into it while still in cache.
Result<Bytes> seal_pieces(const Services &s, ByteView key, ByteView plain, std::vector<Hash> &hashes){
	const uint64_t step = plain_piece(s);
	const uint64_t count = (plain.size() + step - 1) / step;
	Bytes out(plain.size() + count * s.cipher->overhead());
	std::vector<Result<void>> done(count);
	for_each_parallel(count, s.tuning.piece_threads, [&](size_t i){
		const ByteView part = plain.subspan(i * step, std::min(step, plain.size() - i * step));
		const Result<Bytes> sealed = s.cipher->seal(key, static_cast<uint32_t>(i), part);
		done[i] = sealed.ok() ? Result<void>{} : Result<void>(sealed.error());
		GFS_ASSERT(!sealed.ok() || sealed.value().size() == part.size() + s.cipher->overhead(),
		           "a cipher sealed a piece to the wrong size");
		if (sealed.ok()){
			std::ranges::copy(sealed.value(), out.begin() + static_cast<std::ptrdiff_t>(i * PIECE_SIZE));
			if (hashes.size() == count){
				hashes[i] = hash_bytes(sealed.value());
			}
		}
	});
	const auto failed = std::ranges::find_if(done, [](const Result<void> &d) { return !d.ok(); });
	return failed == done.end() ? Result<Bytes>(std::move(out)) : Result<Bytes>(failed->error());
}

// the plain bytes of `stored`, whose first piece is piece `first` of its segment, opened piece by
// piece on piece_threads threads, each into its own place
Result<Bytes> open_pieces(const Services &s, ByteView key, ByteView stored, uint32_t first){
	const uint64_t count = (stored.size() + PIECE_SIZE - 1) / PIECE_SIZE;
	Bytes out(count * plain_piece(s));
	std::vector<Result<void>> done(count);
	for_each_parallel(count, s.tuning.piece_threads, [&](size_t i){
		const ByteView piece =
			stored.subspan(i * PIECE_SIZE, std::min(PIECE_SIZE, stored.size() - i * PIECE_SIZE));
		const Result<Bytes> plain = s.cipher->open(key, first + static_cast<uint32_t>(i), piece);
		done[i] = plain.ok() ? Result<void>{} : Result<void>(plain.error());
		GFS_ASSERT(!plain.ok() || plain.value().size() + s.cipher->overhead() == piece.size(),
		           "a cipher opened a piece to the wrong size");
		if (plain.ok()){
			std::ranges::copy(plain.value(), out.begin() + static_cast<std::ptrdiff_t>(i * plain_piece(s)));
		}
	});
	const auto failed = std::ranges::find_if(done, [](const Result<void> &d) { return !d.ok(); });
	out.resize(stored.size() - std::min(stored.size(), count * s.cipher->overhead()));
	return failed == done.end() ? Result<Bytes>(std::move(out)) : Result<Bytes>(failed->error());
}

// the units `stored` splits into and their ids. Under a scheme that replicates, `stored` is the one
// copy all units share, its id from `hashes` when sealing already hashed its pieces.
Result<Encoded> split(const Services &s, Bytes stored, std::span<const Hash> hashes = {}){
	if (s.redundancy->replicates()){
		const UnitId id =
			hashes.empty() ? unit_id(stored, s.tuning.piece_threads) : unit_id(stored.size(), hashes);
		const uint64_t size = stored.size();
		std::vector<Bytes> one;
		one.push_back(std::move(stored));
		return Encoded{.units = std::move(one),
		               .ids = std::vector<UnitId>(s.redundancy->unit_count(), id),
		               .stored_bytes = size};
	}
	Result<std::vector<Bytes>> units = s.redundancy->encode(stored);
	GFS_TRY(units);
	GFS_ASSERT(units.value().size() == s.redundancy->unit_count(),
	           "redundancy scheme returned the wrong number of units");
	Encoded out{.units = std::move(units).value(), .ids = {}, .stored_bytes = stored.size()};
	for (size_t i = 0; i < out.units.size(); ++i){
		const bool replica = i > 0 && out.units[i] == out.units[i - 1];
		out.ids.push_back(replica ? out.ids.back() : unit_id(out.units[i], s.tuning.piece_threads));
	}
	return out;
}

// the bytes of unit `i`: its own, or the one copy that replicas share
const Bytes &unit_of(const Encoded &e, size_t i) { return e.units.at(std::min(i, e.units.size() - 1)); }

Result<void> put_unit(const Services &s, const UnitRef &ref, const PeerId &peer, ByteView bytes){
	Bytes payload;
	payload.reserve(UNIT_REF_SIZE + bytes.size());
	encode_unit_ref(ref, payload);
	payload.insert(payload.end(), bytes.begin(), bytes.end());
	const Result<Bytes> sent = s.transport->call(Call{.to = peer,
	                                                  .type = FrameType::shard_put,
	                                                  .payload = payload,
	                                                  .timeout = transfer_timeout(payload.size())});
	return sent.ok() ? Result<void>{}
	                 : Error{describe(ref) + " to peer " + short_hex(peer) + ": " + sent.error().message};
}

// the targets for every unit, then up to write_spares spares, so a target that is down does not
// fail the write: as many as placement can give, since Critical cannot have more units than regions
Result<std::vector<PeerId>> place_with_spares(const Services &s, const Topology &eligible,
                                              StorageClass storage_class, const Encoded &e){
	const uint64_t unit_bytes =
		std::ranges::max_element(e.units, {}, [](const Bytes &u) { return u.size(); })->size();
	const auto count = static_cast<uint32_t>(e.ids.size());
	const uint32_t spares = s.tuning.write_spares;
	Result<std::vector<PeerId>> targets = Error{"no placement tried"};
	for (uint32_t extra = spares + 1; extra-- > 0 && !targets.ok();){
		targets = s.placement->place(eligible, PlacementRequest{.seed = e.ids.front(),
		                                                        .units = count + extra,
		                                                        .unit_bytes = unit_bytes,
		                                                        .storage_class = storage_class});
		GFS_ASSERT(!targets.ok() || targets.value().size() == count + extra,
		           "placement returned the wrong number of peers");
	}
	return targets;
}

// whether `holders` sit in as many distinct regions as there are holders, as Critical needs
// (Architecture §8), whichever placement chose them
Result<void> distinct_regions(const Topology &eligible, std::span<const PeerId> holders,
                              StorageClass storage_class){
	if (storage_class != StorageClass::critical){
		return {};
	}
	std::set<uint32_t> regions;
	for (const PeerId &h : holders){
		const auto p = std::ranges::find(eligible.peers, h, &PeerDescriptor::id);
		GFS_ASSERT(p != eligible.peers.end(), "a holder outside the eligible peers");
		regions.insert(p->domains[0]);
	}
	if (regions.size() == holders.size()){
		return {};
	}
	return Error{"Critical units in fewer than " + std::to_string(holders.size()) + " distinct regions"};
}

// the measured peers of `direct` nearest first, each in a place a measured one held; a peer never
// measured keeps its place
void nearest_first(const ISourceRouter &router, std::vector<PeerId> &direct){
	std::vector<std::pair<uint64_t, PeerId>> near;
	std::vector<size_t> places;
	for (size_t i = 0; i < direct.size(); ++i){
		if (const std::optional<uint64_t> delay = router.measured(direct[i]).delay_us){
			near.emplace_back(*delay, direct[i]);
			places.push_back(i);
		}
	}
	std::ranges::stable_sort(near, {}, &std::pair<uint64_t, PeerId>::first);
	for (size_t i = 0; i < places.size(); ++i){
		direct[places[i]] = near[i].second;
	}
}

// the order of a chained put (Architecture §11.2): direct targets nearest first, a relay followed
// by the targets behind it, so a peer behind a NAT is a last hop and never forwards through its
// uplink; with nothing measured and no relay, placement's order
std::vector<PeerId> chain_order(const Services &s, std::span<const PeerId> targets){
	std::vector<PeerId> direct;
	std::vector<std::pair<PeerId, PeerId>> relayed;  // a target and its relay
	for (const PeerId &t : targets){
		if (const std::optional<PeerId> via = s.transport->relay_of(t)){
			relayed.emplace_back(t, *via);
		} else{
			direct.push_back(t);
		}
	}
	nearest_first(*s.router, direct);
	// std::, not std::ranges: Clang 15 cannot build the subrange the ranges one returns
	std::stable_partition(direct.begin(), direct.end(), [&relayed](const PeerId &d){
		return std::ranges::find(relayed, d, &std::pair<PeerId, PeerId>::second) == relayed.end();
	});
	std::vector<PeerId> out = direct;
	for (const auto &[t, via] : relayed){
		const auto relay = std::ranges::find(out, via);
		out.insert(relay == out.end() ? out.end() : relay + 1, t);
	}
	return out;
}

// sends a unit every target replicates through the writer module, along chain_order, and returns
// the targets that acknowledged it; none for units that differ or without a signer
std::vector<PeerId> put_replicas(const Services &s, LayerId layer, const Encoded &e,
                                 std::span<const PeerId> placed){
	if (placed.size() < 2 || !replicated(e.ids)){
		return {};
	}
	const std::vector<PeerId> targets = chain_order(s, placed);
	const UnitRef ref{.layer = layer, .id = e.ids.front()};
	const ByteView unit = e.units.front();
	const bool signs = s.signer != nullptr && s.signer->key != nullptr;
	ChainPut put{.ref = ref, .writer = {}, .signature = {}, .holders = targets, .bytes = {}};
	put.size = unit.size();
	if (signs){
		put.writer = {.subject = s.signer->key->public_key, .proof = s.signer->proof};
		put.signature = sign(*s.signer->key, CHAIN_DOMAIN, chain_message(ref, targets));
	}
	const auto chained = [&](uint64_t offset) -> Bytes{
		put.offset = offset;
		put.bytes = unit.subspan(offset, std::min(CHAIN_PART_BYTES, unit.size() - offset));
		return signs ? encode_chain_put(put) : Bytes{};
	};
	const size_t acked =
		s.writer->send({.targets = targets,
	                    .call = [&s](const Call &c) { return s.transport->call(c); },
	                    .size = unit.size(),
	                    .chained = chained,
	                    .acked = [&ref](const PeerId &p, ByteView ack) { return ack_valid(ref, p, ack); }});
	return {targets.begin(), targets.begin() + static_cast<std::ptrdiff_t>(acked)};
}

struct Store{
	LayerId layer;
	StorageClass storage_class = StorageClass::swarm;
	const Encoded *encoded = nullptr;
	const std::function<bool(uint32_t, const PeerId &)> *held = nullptr;
};

// the holders a repair leaves in place: unit i stays on a live peer that holds it, its own target
// `placed[i]` first, each peer for one unit; an empty id where no peer does. None for a write.
std::vector<PeerId> staying(const Topology &eligible, const Store &st, std::span<const PeerId> placed){
	std::vector<PeerId> out(st.encoded->ids.size());
	for (uint32_t i = 0; st.held != nullptr && *st.held && i < out.size(); ++i){
		const auto holds = [&](const PeerId &p){
			return (*st.held)(i, p) && std::ranges::find(out, p) == out.end();
		};
		const auto other = std::ranges::find_if(eligible.peers, holds, &PeerDescriptor::id);
		if (holds(placed[i]) || other != eligible.peers.end()){
			out[i] = holds(placed[i]) ? placed[i] : other->id;
		}
	}
	return out;
}

// the `targets` a unit may still go to: those that hold none of the segment's units and, for a
// Critical one, are in none of the holders' regions
std::vector<PeerId> free_of(const Topology &eligible, const Store &st, std::vector<PeerId> targets,
                            std::span<const PeerId> holders){
	const auto region = [&eligible](const PeerId &p){
		return std::ranges::find(eligible.peers, p, &PeerDescriptor::id)->domains[0];
	};
	const bool critical = st.storage_class == StorageClass::critical;
	std::erase_if(targets, [&](const PeerId &t){
		return std::ranges::any_of(holders, [&](const PeerId &h){
			return h == t || (h != PeerId{} && critical && region(h) == region(t));
		});
	});
	return targets;
}

// puts every unit on its target, or on the next free one when the target refuses; the holders. A
// repair places only the units no live peer holds, on peers that hold none of the segment's (and,
// for a Critical one, in none of their regions), so no unit moves between live holders.
Result<std::vector<PeerId>> store_units(const Services &s, const Topology &eligible, const Store &st){
	const Encoded &e = *st.encoded;
	const Result<std::vector<PeerId>> targets = place_with_spares(s, eligible, st.storage_class, e);
	GFS_TRY(targets);
	const std::span<const PeerId> own = std::span(targets.value()).first(e.ids.size());
	GFS_TRY(distinct_regions(eligible, own, st.storage_class));  // before any unit is sent
	const std::vector<PeerId> chained =
		st.held == nullptr ? put_replicas(s, st.layer, e, own) : std::vector<PeerId>{};
	std::vector<PeerId> holders = staying(eligible, st, targets.value());
	std::vector<PeerId> free = free_of(eligible, st, targets.value(), holders);
	const auto put = [&](size_t i){
		const bool held = std::ranges::find(chained, holders[i]) != chained.end();
		return held ? Result<void>{}
		            : put_unit(s, {.layer = st.layer, .id = e.ids[i]}, holders[i], unit_of(e, i));
	};
	// every unit without a holder goes to its own target if that is free, all of them at once, so
	// a unit stored again where it was goes nowhere else
	std::vector<Result<void>> sent(e.ids.size());
	for_each_parallel(e.ids.size(), s.parallel ? e.ids.size() : 1, [&](size_t i){
		if (holders[i] == PeerId{}){
			sent[i] = Error{"no peer is left to hold a unit"};
			if (std::ranges::find(free, own[i]) != free.end()){
				holders[i] = own[i];
				sent[i] = put(i);
			}
		}
	});
	std::erase_if(free, [&](const PeerId &t) { return std::ranges::find(holders, t) != holders.end(); });
	// then one whose target refused it takes the next peer still free, in turn
	for (uint32_t i = 0; i < e.ids.size(); ++i){
		for (; !sent[i].ok() && !free.empty(); free.erase(free.begin())){
			holders[i] = free.front();
			sent[i] = put(i);
		}
		GFS_TRY(sent[i]);
	}
	GFS_TRY(distinct_regions(eligible, holders, st.storage_class));  // spares included
	return holders;
}

// one unit id and its holders: every holder of a replica, or the one of an erasure-coded unit
struct Source{
	UnitRef ref;
	// NOLINTNEXTLINE(readability-redundant-member-init): GCC's -Wmissing-field-initializers needs it
	std::vector<PeerId> holders{};
	uint32_t unit = 0;  // the first index in the record holding it
};

std::vector<Source> sources_of(LayerId layer, const SegmentRecord &r){
	std::vector<Source> out;
	for (uint32_t i = 0; i < r.unit_ids.size(); ++i){
		auto it = std::ranges::find(out, r.unit_ids[i], [](const Source &s) { return s.ref.id; });
		if (it == out.end()){
			it = out.insert(out.end(), Source{.ref = {.layer = layer, .id = r.unit_ids[i]}, .unit = i});
		}
		it->holders.push_back(r.holders[i]);
	}
	return out;
}

// `holders` in the order the router prefers them; each is asked at most once
Result<std::vector<PeerId>> ranked(const Services &s, std::vector<PeerId> holders, uint64_t bytes){
	std::vector<PeerId> out;
	std::ranges::for_each(holders, [&s](const PeerId &h) { s.router->route(h, s.transport->relay_of(h)); });
	for (size_t n = holders.size(); n > 0 && !holders.empty(); --n){
		const Result<PeerId> pick = s.router->choose(holders, bytes);
		GFS_TRY(pick);
		std::erase(holders, pick.value());
		out.push_back(pick.value());
	}
	return out;
}

// how a transfer from `peer` that started at `start_ns` went, for the router to learn from
TransferSample sample_of(const PeerId &peer, const Result<Bytes> &got, uint64_t start_ns){
	return {.peer = peer,
	        .bytes = got.ok() ? got.value().size() : 0,
	        .duration_ns = mono_ns() - start_ns,
	        .ok = got.ok()};
}

// the unit's pieces as `peer` lists them, if they match the unit's id; `sample` says how the call
// went
Result<UnitPieces> listed(const Services &s, const UnitRef &ref, const PeerId &peer, TransferSample &sample){
	Bytes payload;
	encode_unit_ref(ref, payload);
	const uint64_t start_ns = mono_ns();
	const Result<Bytes> answer = s.transport->call(
		{.to = peer, .type = FrameType::shard_pieces, .payload = payload, .timeout = RPC_TIMEOUT});
	sample = sample_of(peer, answer, start_ns);
	return answer.ok() ? decode_pieces(answer.value(), ref.id) : Result<UnitPieces>(answer.error());
}

// the unit's pieces as `peer` lists them; the router learns how the call went
Result<UnitPieces> ask_pieces(const Services &s, const UnitRef &ref, const PeerId &peer){
	TransferSample sample;
	Result<UnitPieces> pieces = listed(s, ref, peer, sample);
	s.router->observe(sample);
	return pieces;
}

// how a try of a read went, for the router; one still running when its read returns is reported
// as failed, after the time it had run
struct Try{
	TransferSample sample;
	uint64_t start_ns = 0;
	bool ended = false;
};

// one call's worth of pieces, `count` from `first`, and the first good answer to it, or the last
// failure
struct Fetch{
	uint32_t first = 0;
	uint32_t count = 0;
	Result<Bytes> got = Error{"not fetched"};
};

// what the tries of one unit's read share; each try holds it, as a hedged read returns while its
// losers still run until their deadlines
struct Reading{
	Reading(const Services &services, const UnitRef &unit) : s(services), ref(unit) {}

	Services s;
	UnitRef ref;
	std::mutex mutex;  // guards the answers below and every try's record
	Result<UnitPieces> pieces = Error{"no holder was tried"};  // set before any fetch starts
	std::vector<Fetch> fetches;                                // their ranges set before too
	std::vector<Try> tries;
};

// notes a try to `peer` that starts now; its index in r.tries
size_t begin_try(Reading &r, const PeerId &peer){
	const std::scoped_lock lock(r.mutex);
	r.tries.push_back({.sample = {.peer = peer}, .start_ns = mono_ns(), .ended = false});
	return r.tries.size() - 1;
}

// notes that try k ended as `sample` says; under r's lock
void end_try(Reading &r, size_t k, const TransferSample &sample){
	r.tries[k].sample = sample;
	r.tries[k].ended = true;
}

// asks `peer` for the unit's piece list; the first that matches the unit's id is kept, until then
// the last failure
bool ask_try(Reading &r, const PeerId &peer){
	const size_t k = begin_try(r, peer);
	TransferSample sample;
	Result<UnitPieces> pieces = listed(r.s, r.ref, peer, sample);
	const std::scoped_lock lock(r.mutex);
	end_try(r, k, sample);
	const bool ok = pieces.ok();
	if (!r.pieces.ok()){
		r.pieces = ok ? std::move(pieces) : Error{"peer " + short_hex(peer) + ": " + pieces.error().message};
	}
	return ok;
}

// whether `bytes` are exactly the pieces `f` asked for, each matching its hash
bool matches(const UnitPieces &p, const Fetch &f, ByteView bytes){
	const uint64_t start = uint64_t{f.first} * PIECE_SIZE;
	if (bytes.size() != std::min<uint64_t>(uint64_t{f.count} * PIECE_SIZE, p.size - start)){
		return false;
	}
	for (uint64_t at = 0; at < bytes.size(); at += PIECE_SIZE){
		const ByteView piece = bytes.subspan(at, std::min(PIECE_SIZE, bytes.size() - at));
		if (hash_bytes(piece) != p.hashes[f.first + at / PIECE_SIZE]){
			return false;
		}
	}
	return true;
}

// the pieces of `f` from `peer`, each checked against its hash
Result<Bytes> fetch(const Reading &r, const Fetch &f, const PeerId &peer){
	Bytes payload;
	encode_unit_ref(r.ref, payload);
	Writer w(payload);
	w.u32(f.first);
	w.u32(f.count);
	Result<Bytes> got = r.s.transport->call(Call{.to = peer,
	                                             .type = FrameType::shard_get,
	                                             .payload = payload,
	                                             .timeout = transfer_timeout(f.count * PIECE_SIZE)});
	if (got.ok() && !matches(r.pieces.value(), f, got.value())){
		got = Error{"a piece does not match its hash"};
	}
	return got;
}

// makes call i of `r` to `peer`; only the first good answer is moved into the call's slot, so a
// call tried on two holders at once is written once
bool fetch_try(Reading &r, size_t i, const PeerId &peer){
	const size_t k = begin_try(r, peer);
	Result<Bytes> got = fetch(r, r.fetches[i], peer);
	const std::scoped_lock lock(r.mutex);
	end_try(r, k, sample_of(peer, got, r.tries[k].start_ns));
	const bool ok = got.ok();
	Result<Bytes> &slot = r.fetches[i].got;
	if (!slot.ok()){
		slot = ok ? std::move(got)
		          : Error{describe(r.ref) + " from peer " + short_hex(peer) + ": " + got.error().message};
	}
	return ok;
}

// the router learns how each try of `r` went, one still running as failed so far
void learn(const Services &s, Reading &r){
	const std::scoped_lock lock(r.mutex);
	const uint64_t now = mono_ns();
	for (Try t : r.tries){
		t.sample.duration_ns = t.ended ? t.sample.duration_ns : now - t.start_ns;
		s.router->observe(t.sample);
	}
}

// the pieces of the first `served` calls of `r`, in order, or the failure of the next, in a
// buffer reserved for every call's most, so it never moves as it grows
Result<Bytes> joined(Reading &r, size_t served){
	const std::scoped_lock lock(r.mutex);
	if (served < r.fetches.size()){
		return r.fetches[served].got.error();
	}
	Bytes out;
	out.reserve(r.fetches.size() * PIECES_PER_CALL * PIECE_SIZE);
	for (const Fetch &f : r.fetches){
		out.insert(out.end(), f.got.value().begin(), f.got.value().end());
	}
	return out;
}

// pieces [first, first + count) of a unit, fewer at its end: its piece list, then PIECES_PER_CALL
// a call from the holders in the router's order, as the scheduler says (Architecture §10.1, §10.2)
Result<Bytes> fetch_pieces(const Services &s, const Source &src, uint32_t first, uint32_t count){
	const Result<std::vector<PeerId>> order = ranked(s, src.holders, uint64_t{count} * PIECE_SIZE);
	GFS_TRY(order);
	const auto r = std::make_shared<Reading>(s, src.ref);
	const size_t width = std::min<size_t>(s.tuning.parallel_calls, 2 * order.value().size());
	PieceCalls calls{.calls = 1,
	                 .width = s.parallel ? width : 1,
	                 .holders = order.value(),
	                 .fetch = [r](size_t, const PeerId &h) { return ask_try(*r, h); }};
	if (s.fetch->run(calls) == 0){
		learn(s, *r);
		const std::scoped_lock lock(r->mutex);
		return Error{describe(src.ref) + ": no holder lists its pieces; last: " + r->pieces.error().message};
	}
	const auto end =
		static_cast<uint32_t>(std::min<uint64_t>(r->pieces.value().hashes.size(), uint64_t{first} + count));
	for (uint32_t at = first; at < end; at += PIECES_PER_CALL){
		Fetch &f = r->fetches.emplace_back();  // in place: gcc 12 warns, wrongly, on a moved Fetch
		f.first = at;
		f.count = std::min(PIECES_PER_CALL, end - at);
	}
	calls.calls = r->fetches.size();
	calls.fetch = [r](size_t i, const PeerId &h) { return fetch_try(*r, i, h); };
	const size_t served = s.fetch->run(calls);
	learn(s, *r);
	return joined(*r, served);
}

// `unit` into the slot of `src`, and a copy into each later slot that names its id, as erasure
// units of equal content share one; the slots filled
uint32_t place(std::vector<std::optional<Bytes>> &units, const SegmentRecord &r, const Source &src,
               Bytes unit){
	units[src.unit] = std::move(unit);
	uint32_t filled = 1;
	for (size_t u = src.unit + 1; u < r.unit_ids.size(); ++u){
		if (r.unit_ids[u] == src.ref.id){
			units[u] = units[src.unit];
			++filled;
		}
	}
	return filled;
}

// the segment's stored bytes, from as many whole units as its scheme requires: those still needed
// are fetched at once, then as many more as failed
Result<Bytes> stored_segment(const Services &s, LayerId layer, const SegmentRecord &r){
	std::vector<std::optional<Bytes>> units(r.unit_ids.size());
	const uint32_t required = s.redundancy->required_units();
	uint32_t fetched = 0;
	std::string last = "no holder was tried";
	const std::vector<Source> sources = sources_of(layer, r);
	std::vector<Result<Bytes>> got(sources.size(), Result<Bytes>(Error{last}));
	for (size_t i = 0; fetched < required && i < sources.size();){
		const size_t batch = std::min<size_t>(sources.size() - i, required - fetched);
		for_each_parallel(batch, s.parallel ? batch : 1,
		                  [&](size_t n) { got[i + n] = fetch_pieces(s, sources[i + n], 0, UINT32_MAX); });
		for (const size_t end = i + batch; i < end; ++i){
			if (got[i].ok()){
				fetched += place(units, r, sources[i], std::move(got[i]).value());
			} else{
				last = got[i].error().message;
			}
		}
	}
	if (fetched < required){
		return Error{std::to_string(fetched) + " of " + std::to_string(required) +
		             " required units reachable; last: " + last};
	}
	// a replica is the stored segment itself: moved out rather than decoded into a copy
	for (std::optional<Bytes> &unit : units){
		if (s.redundancy->replicates() && unit && unit->size() == r.stored_bytes){
			return std::move(*unit);
		}
	}
	return s.redundancy->decode(units, r.stored_bytes);
}

// whether the record names a holder and an id for each unit its scheme makes
Result<void> check_shape(const Services &s, const SegmentRecord &r){
	const uint32_t count = s.redundancy->unit_count();
	if (r.holders.size() != count || r.unit_ids.size() != count){
		return Error{std::to_string(r.holders.size()) + " holders and " + std::to_string(r.unit_ids.size()) +
		             " unit ids for " + std::to_string(count) + " units"};
	}
	return {};
}

// the whole plaintext, checked against the record's plaintext hash
Result<Bytes> read_whole(const Services &s, const SegmentRead &read, ByteView key){
	const SegmentRecord &r = *read.record;
	const Result<Bytes> stored = stored_segment(s, read.layer, r);
	Result<Bytes> plain =
		stored.ok() ? open_pieces(s, key, stored.value(), 0) : Result<Bytes>(stored.error());
	if (plain.ok() && s.codec->id() != CodecId::raw){  // raw: the opened bytes are the plain ones
		plain = s.codec->decode(plain.value(), r.plain_bytes);
	}
	const Result<SegmentKey> check =
		plain.ok() ? s.cipher->key_for(read.layer, plain.value(), static_cast<uint8_t>(s.codec->id()))
				   : Result<SegmentKey>(plain.error());
	if (check.ok() && check.value().check != r.plaintext_hash){
		return Error{"plaintext hash mismatch after decoding"};
	}
	return check.ok() ? std::move(plain) : Result<Bytes>(check.error());
}

// the plain bytes of a segment stored without compression, from the start of the piece that holds
// `read.offset` to the end of the one that holds its last byte: only the pieces that cover them,
// from the units that hold the stored bytes as they are (a replica all, a coded data unit its slice)
Result<Bytes> read_pieces(const Services &s, const SegmentRead &read, ByteView key){
	const SegmentRecord &r = *read.record;
	const auto first = static_cast<uint32_t>(read.offset / plain_piece(s));
	const uint64_t end =
		std::min(((read.offset + read.size - 1) / plain_piece(s) + 1) * PIECE_SIZE, r.stored_bytes);
	const uint64_t slice = s.redundancy->slice_bytes(r.stored_bytes);
	const std::vector<Source> sources = sources_of(read.layer, r);
	// where in the stored bytes each unit's share of the range starts, and how long it is
	std::vector<std::pair<uint64_t, uint64_t>> shares;
	for (uint64_t at = uint64_t{first} * PIECE_SIZE; at < end; at += shares.back().second){
		shares.emplace_back(at, std::min(end - at, slice - at % slice));
	}
	std::vector<Result<Bytes>> got(shares.size(), Result<Bytes>(Error{""}));
	for_each_parallel(shares.size(), s.parallel ? shares.size() : 1, [&](size_t i){
		const uint64_t in = shares[i].first % slice;
		const auto piece = static_cast<uint32_t>(in / PIECE_SIZE);
		const auto last = static_cast<uint32_t>((in + shares[i].second - 1) / PIECE_SIZE);
		const auto src = std::ranges::find(sources, r.unit_ids[shares[i].first / slice],
		                                   [](const Source &x) { return x.ref.id; });
		got[i] = fetch_pieces(s, *src, piece, last - piece + 1);
	});
	Bytes stored;
	stored.reserve(end - uint64_t{first} * PIECE_SIZE);
	for (size_t i = 0; i < shares.size(); ++i){
		const uint64_t skip = shares[i].first % slice % PIECE_SIZE;
		if (!got[i].ok() || got[i].value().size() < skip + shares[i].second){
			return got[i].ok() ? Error{"a unit is shorter than its record says"} : got[i].error();
		}
		const ByteView part = ByteView(got[i].value()).subspan(skip, shares[i].second);
		stored.insert(stored.end(), part.begin(), part.end());
	}
	return open_pieces(s, key, stored, first);
}

// the units a repair stores again, encoded from the segment's stored bytes: with `mine`, from
// the repairer's own replica, which crosses no uplink, else from the holders as a read takes them
Result<Encoded> repair_units(const Services &s, const SegmentRepair &repair, bool mine){
	const SegmentRecord &r = *repair.record;
	const Source src{
		.ref = {.layer = repair.layer, .id = r.unit_ids.front()}, .holders = {repair.reader}, .unit = 0};
	Result<Bytes> stored = mine ? fetch_pieces(s, src, 0, UINT32_MAX) : stored_segment(s, repair.layer, r);
	Result<Encoded> encoded =
		stored.ok() ? split(s, std::move(stored).value()) : Result<Encoded>(stored.error());
	if (encoded.ok() && encoded.value().ids != r.unit_ids){
		encoded = Error{"its units encode again to different ids"};
	}
	return encoded;
}

}  // namespace

Result<PreparedSegment> prepare_segment(const Services &s, const SegmentWrite &w){
	const bool raw = s.codec->id() == CodecId::raw;  // sealed from the data as it is, not from a copy
	Result<Bytes> compressed = raw ? Result<Bytes>(Bytes{}) : s.codec->encode(w.data);
	Result<SegmentKey> key = compressed.ok()
	                             ? s.cipher->key_for(w.layer, w.data, static_cast<uint8_t>(s.codec->id()))
	                             : Result<SegmentKey>(compressed.error());
	const ByteView packed = raw || !compressed.ok() ? w.data : ByteView(compressed.value());
	const uint64_t size = packed.size();
	std::vector<Hash> hashes(s.redundancy->replicates() ? (size + plain_piece(s) - 1) / plain_piece(s) : 0);
	Result<Bytes> stored =
		key.ok() ? seal_pieces(s, key.value().key, packed, hashes) : Result<Bytes>(key.error());
	compressed = Bytes{};  // sealed: freed before the units are made
	Result<Encoded> encoded =
		stored.ok() ? split(s, std::move(stored).value(), hashes) : Result<Encoded>(stored.error());
	GFS_TRY(encoded);
	return PreparedSegment{.layer = w.layer,
	                       .storage_class = w.storage_class,
	                       .plain_bytes = w.data.size(),
	                       .key = std::move(key).value(),
	                       .encoded = std::move(encoded).value()};
}

Result<SegmentRecord> store_segment(const Services &s, const Topology &eligible, const PreparedSegment &p){
	Result<std::vector<PeerId>> holders =
		store_units(s, eligible, {.layer = p.layer, .storage_class = p.storage_class, .encoded = &p.encoded});
	GFS_TRY(holders);
	return SegmentRecord{.plain_bytes = p.plain_bytes,
	                     .stored_bytes = p.encoded.stored_bytes,
	                     .plaintext_hash = p.key.check,
	                     .key = p.key.wrapped,
	                     .unit_ids = p.encoded.ids,
	                     .holders = std::move(holders).value()};
}

Result<SegmentRecord> write_segment(const Services &s, const Topology &eligible, const SegmentWrite &w){
	const Result<PreparedSegment> prepared = prepare_segment(s, w);
	GFS_TRY(prepared);
	return store_segment(s, eligible, prepared.value());
}

bool holds_unit(const Services &s, const UnitRef &ref, const PeerId &holder){
	return ask_pieces(s, ref, holder).ok();
}

Result<void> audit_unit(const Services &s, const UnitRef &ref, const PeerId &holder, uint32_t piece){
	Result<UnitPieces> pieces = ask_pieces(s, ref, holder);
	if (!pieces.ok() || pieces.value().hashes.empty()){
		return pieces.ok() ? Result<void>{} : Result<void>(pieces.error());
	}
	const auto count = static_cast<uint32_t>(pieces.value().hashes.size());
	Reading r(s, ref);
	r.pieces = std::move(pieces);
	Fetch &f = r.fetches.emplace_back();  // in place, as in fetch_pieces
	f.first = piece % count;
	f.count = 1;
	return fetch_try(r, 0, holder) ? Result<void>{} : Result<void>(r.fetches.front().got.error());
}

Result<Bytes> read_segment(const Services &s, const SegmentRead &read){
	GFS_ASSERT(read.record != nullptr, "a segment read needs its manifest record");
	const SegmentRecord &r = *read.record;
	const Result<void> shape = check_shape(s, r);
	const Result<Bytes> key = shape.ok() ? s.cipher->unwrap(read.layer, r.key) : shape.error();
	GFS_TRY(key);
	SegmentRead range = read;
	range.offset = std::min(read.offset, r.plain_bytes);
	range.size = std::min(read.size, r.plain_bytes - range.offset);
	if (range.size == 0){
		return Bytes{};
	}
	// only the pieces a range covers, when it is not all of a segment its pieces hold as is; all of
	// it when a unit that holds the range cannot be read, as the other units still decode it
	const bool by_pieces = range.size < r.plain_bytes && s.codec->id() == CodecId::raw;
	uint64_t base = by_pieces ? range.offset / plain_piece(s) * plain_piece(s) : 0;
	Result<Bytes> plain = by_pieces ? read_pieces(s, range, key.value()) : Result<Bytes>(Error{""});
	if (!plain.ok()){
		base = 0;
		plain = read_whole(s, read, key.value());
	}
	if (!plain.ok() || (base == 0 && range.size == plain.value().size())){
		return plain;
	}
	if (plain.value().size() < range.offset - base + range.size){
		return Error{"the segment is shorter than its record says"};
	}
	const ByteView part = ByteView(plain.value()).subspan(range.offset - base, range.size);
	return Bytes(part.begin(), part.end());
}

Result<SegmentRecord> repair_segment(const Services &s, const Topology &eligible,
                                     const SegmentRepair &repair){
	const SegmentRecord &r = *repair.record;
	const Result<void> shape = check_shape(s, r);
	// its own replica first; if that fails, or it holds none, the holders are read
	const bool own = replicated(r.unit_ids) && std::ranges::count(r.holders, repair.reader) > 0;
	Result<Encoded> encoded = shape.ok() ? repair_units(s, repair, own) : Result<Encoded>(shape.error());
	if (shape.ok() && own && !encoded.ok()){
		encoded = repair_units(s, repair, false);
	}
	Result<std::vector<PeerId>> holders = encoded.ok() ? store_units(s, eligible,
	                                                                 {.layer = repair.layer,
	                                                                  .storage_class = repair.storage_class,
	                                                                  .encoded = &encoded.value(),
	                                                                  .held = &repair.held})
	                                                   : Result<std::vector<PeerId>>(encoded.error());
	GFS_TRY(holders);
	SegmentRecord out = r;
	out.holders = std::move(holders).value();
	return out;
}

Result<UnitRef> cache_segment(const Services &s, const SegmentRead &read, const PeerId &peer){
	const SegmentRecord &r = *read.record;
	const Result<Bytes> stored = replicated(r.unit_ids) ? stored_segment(s, read.layer, r)
	                                                    : Result<Bytes>(Error{"only replicas can be cached"});
	const UnitRef ref{.layer = read.layer, .id = r.unit_ids.front()};
	const Result<void> put = stored.ok() ? put_unit(s, ref, peer, stored.value()) : stored.error();
	return put.ok() ? Result<UnitRef>(ref) : Result<UnitRef>(put.error());
}

}  // namespace gfs
