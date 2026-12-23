#include "control/local_store/local_store.hpp"

#include <algorithm>
#include <array>
#include <set>
#include <span>
#include <string>
#include <system_error>

#include "common/crypto.hpp"
#include "file/api.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

// smallest log that is folded, so a small store does not refold every few puts
constexpr uint64_t LOG_FOLD_FLOOR = 4 * MiB;

// a context is a varint count, then that many increasing varint sequence numbers
Result<std::set<uint64_t>> decode_context(ByteView in){
	std::set<uint64_t> out;
	Reader r(in);
	const uint64_t count = r.varint();
	for (uint64_t i = 0; i < count && r.ok(); ++i){
		const uint64_t s = r.varint();
		r.fail_unless(out.empty() || s > *out.rbegin());
		out.insert(s);
	}
	return in.empty() || r.at_end()
	           ? Result<std::set<uint64_t>>(std::move(out))
	           : Result<std::set<uint64_t>>(Error{"local_store: malformed causal context of " +
	                                              std::to_string(in.size()) + " bytes"});
}

// the part of a saved file its trailing hash covers, if the hash matches
Result<ByteView> checked_body(ByteView saved){
	const ByteView body = saved.first(saved.size() - std::min<size_t>(saved.size(), ID_SIZE));
	const ByteView stored = saved.subspan(body.size());
	const Hash h = hash_bytes(body);
	return body.empty() || !std::ranges::equal(stored, std::as_bytes(std::span(h.bytes)))
	           ? Result<ByteView>(Error{"its checksum does not match: the file is damaged"})
	           : Result<ByteView>(body);
}

// hands the content of `path` to `use`, skipping a missing file; an unreadable one is an error, so
// it is never overwritten by an empty one
template <typename Use>
Result<void> load_if_present(const std::filesystem::path &path, Use use){
	std::error_code ec;
	if (!std::filesystem::exists(path, ec) && !ec){
		return {};
	}
	const Result<Bytes> saved = read_file(path);
	const Result<void> loaded = saved.ok() ? use(saved.value()) : saved.error();
	return loaded.ok() ? loaded
	                   : Result<void>(Error{"local_store: " + path.string() + ": " + loaded.error().message});
}

Result<void> cannot_save(const Result<void> &r){
	return r.ok() ? r : Result<void>(Error{"local_store: cannot save: " + r.error().message});
}

}  // namespace

// reads the state file, then replays the log over it
Result<std::unique_ptr<LocalStore>> LocalStore::open(std::filesystem::path file){
	auto store = std::make_unique<LocalStore>();
	Result<FileLock> lock = FileLock::acquire(std::filesystem::path(file) += ".lock");
	if (!lock.ok()){
		return Error{"local_store: " + lock.error().message};
	}
	store->lock_ = std::move(lock).value();
	LocalStore &s = *store;
	Result<void> loaded = load_if_present(file, [&s](ByteView saved){
		s.state_size_ = saved.size();
		return s.load(saved);
	});
	s.log_ = std::filesystem::path(file) += ".log";
	if (loaded.ok()){
		loaded = load_if_present(s.log_, [&s](ByteView log) { return s.replay(log); });
	}
	GFS_TRY(loaded);
	store->file_ = std::move(file);
	return store;
}

// saved form: a format byte, the next sequence number, each record as its key and its siblings
// (sequence, value), then a hash of everything before it
Result<void> LocalStore::load(ByteView saved){
	const uint8_t format = saved.empty() ? 0 : std::to_integer<uint8_t>(saved.front());
	if (format != LOCAL_STORE_FORMAT){
		return Error{"format " + std::to_string(format) + " is not a saved local store"};
	}
	const Result<ByteView> body = checked_body(saved);
	GFS_TRY(body);
	Reader r(body.value());
	(void)r.u8();
	next_sequence_ = r.varint();
	const uint64_t count = r.varint();
	for (uint64_t i = 0; i < count && r.ok(); ++i){
		const ByteView key = r.blob(r.remaining());
		records_[Bytes(key.begin(), key.end())] = decode_siblings(r);
	}
	if (!r.at_end()){
		records_.clear();
		return Error{"truncated or corrupt"};
	}
	return {};
}

void LocalStore::encode_siblings(const std::vector<Sibling> &siblings, Writer &w){
	w.varint(siblings.size());
	for (const Sibling &s : siblings){
		w.varint(s.sequence);
		w.blob(s.value);
	}
}

std::vector<LocalStore::Sibling> LocalStore::decode_siblings(Reader &r){
	std::vector<Sibling> out;
	const uint64_t n = r.varint();
	for (uint64_t j = 0; j < n && r.ok(); ++j){
		const uint64_t sequence = r.varint();
		const ByteView value = r.blob(r.remaining());
		out.push_back(Sibling{.sequence = sequence, .value = Bytes(value.begin(), value.end())});
	}
	return out;
}

// log record: body length (u32), body, hash of the body. The body is the next sequence number, the
// key and all its siblings after the put, so replaying it sets the key whatever it held.
Bytes LocalStore::log_record(const Bytes &key) const{
	Bytes body;
	Writer b(body);
	b.varint(next_sequence_);
	b.blob(key);
	encode_siblings(records_.at(key), b);
	Bytes out;
	Writer w(out);
	w.u32(static_cast<uint32_t>(body.size()));
	w.fixed(body);
	const Hash h = hash_bytes(body);
	w.fixed(std::as_bytes(std::span(h.bytes)));
	return out;
}

// applies the log in order, skipping records already folded into the state before a crash. A cut
// or damaged last record is a put never acknowledged: it is dropped and the next save folds. A
// damaged record before the last is an error.
Result<void> LocalStore::replay(ByteView log){
	const uint64_t folded = next_sequence_;
	Reader r(log);
	while (!r.at_end()){
		const size_t start = r.position();
		const ByteView body = r.fixed(r.u32());
		const Hash h = hash_bytes(body);
		const bool intact = std::ranges::equal(r.fixed(ID_SIZE), std::as_bytes(std::span(h.bytes)));
		if (!r.ok() || (!intact && r.at_end())){
			log_size_ = start;
			return {};
		}
		Reader b(body);
		const uint64_t next = b.varint();
		const ByteView key = b.blob(b.remaining());
		std::vector<Sibling> siblings = decode_siblings(b);
		if (!intact || !b.at_end()){
			return Error{"the log record at byte " + std::to_string(start) + " is damaged"};
		}
		if (next > folded){
			next_sequence_ = std::max(next_sequence_, next);
			records_[Bytes(key.begin(), key.end())] = std::move(siblings);
		}
	}
	log_size_ = log.size();
	must_fold_ = false;
	return {};
}

// replaces the state file; on error it is unchanged and the caller undoes its change in memory
Result<void> LocalStore::write_state(){
	if (!file_){
		return {};
	}
	Bytes out;
	Writer w(out);
	w.u8(LOCAL_STORE_FORMAT);
	w.varint(next_sequence_);
	w.varint(records_.size());
	for (const auto &[key, siblings] : records_){
		w.blob(key);
		encode_siblings(siblings, w);
	}
	const Hash h = hash_bytes(out);
	w.fixed(std::as_bytes(std::span(h.bytes)));
	const Result<void> written = replace_file(*file_, std::array<ByteView, 1>{out});
	state_size_ = written.ok() ? out.size() : state_size_;
	return cannot_save(written);
}

// after write_state: syncs the new state, then empties the log, in that order, so a crash between
// leaves an old log that replay skips. On error memory keeps the change and the next save folds.
Result<void> LocalStore::empty_log(){
	if (!file_){
		return {};
	}
	const std::filesystem::path dir = file_->parent_path();
	Result<void> done = sync_directory(dir);
	done = done.ok() ? replace_file(log_, std::span<const ByteView>{}) : done;
	done = done.ok() ? sync_directory(dir) : done;
	must_fold_ = !done.ok();
	log_size_ = done.ok() ? 0 : log_size_;
	return cannot_save(done);
}

// whether the next save folds the log into the state instead of appending
bool LocalStore::fold_due() const { return must_fold_ || log_size_ >= std::max(state_size_, LOG_FOLD_FLOOR); }

// appends the record of `key` to the log. On error the next save folds, so no record follows a
// partial one. Never called without a file: must_fold_ stays set there.
Result<void> LocalStore::append(const Bytes &key){
	const Bytes record = log_record(key);
	const Result<void> appended = append_file(log_, record);
	must_fold_ = !appended.ok();
	log_size_ += appended.ok() ? record.size() : 0;
	return cannot_save(appended);
}

Versioned LocalStore::versioned(const std::vector<Sibling> &siblings){
	Versioned out;
	std::vector<uint64_t> sequences;
	for (const Sibling &s : siblings){
		out.siblings.push_back(s.value);
		sequences.push_back(s.sequence);
	}
	std::ranges::sort(out.siblings);
	std::ranges::sort(sequences);
	// the context: a varint count, then the sequence numbers in increasing order
	Writer w(out.context);
	w.varint(sequences.size());
	std::ranges::for_each(sequences, [&w](uint64_t s) { w.varint(s); });
	return out;
}

Result<Versioned> LocalStore::get(ByteView key){
	const std::scoped_lock lock(mutex_);
	const auto it = records_.find(Bytes(key.begin(), key.end()));
	return versioned(it == records_.end() ? std::vector<Sibling>{} : it->second);
}

// a put that cannot be saved is undone; one whose fold wrote the state but not emptied the log is
// kept, and returns the error
Result<void> LocalStore::put(ByteView key, ByteView value, ByteView context){
	const Result<std::set<uint64_t>> covered = decode_context(context);
	GFS_TRY(covered);
	const Bytes k(key.begin(), key.end());
	const std::scoped_lock lock(mutex_);
	const bool existed = records_.contains(k);
	std::vector<Sibling> &siblings = records_[k];
	std::vector<Sibling> previous = siblings;
	std::erase_if(siblings, [&](const Sibling &s) { return covered.value().contains(s.sequence); });
	siblings.push_back(Sibling{.sequence = next_sequence_++, .value = Bytes(value.begin(), value.end())});
	const bool fold = fold_due();
	Result<void> saved = fold ? write_state() : append(k);
	if (!saved.ok()){
		--next_sequence_;
		siblings = std::move(previous);
		if (!existed){
			records_.erase(k);
		}
		return saved;
	}
	return fold ? empty_log() : saved;
}

Result<Scan> LocalStore::scan(const ScanFrom &from){
	const std::scoped_lock lock(mutex_);
	const Bytes prefix(from.prefix.begin(), from.prefix.end());
	const Bytes after(from.after.begin(), from.after.end());
	const auto under = [&](const Bytes &key){
		return key.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), key.begin());
	};
	Scan out;
	uint64_t bytes = 0;
	auto it = after < prefix ? records_.lower_bound(prefix) : records_.upper_bound(after);
	for (; it != records_.end() && under(it->first) && bytes < from.budget; ++it){
		out.records.push_back({.key = it->first, .record = versioned(it->second)});
		std::ranges::for_each(it->second,
		                      [&](const Sibling &s) { bytes += it->first.size() + s.value.size(); });
	}
	out.more = it != records_.end() && under(it->first);
	return out;
}

}  // namespace gfs
