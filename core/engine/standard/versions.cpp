#include "engine/standard/versions.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <deque>
#include <future>
#include <set>
#include <span>
#include <tuple>

#include "common/parallel.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

constexpr std::string_view HEAD = "head/";
constexpr std::string_view VERSION = "version/";
constexpr std::string_view PENDING = "pending/";
constexpr size_t VERSION_DIGITS = 20;  // zero-padded, so keys sort by version

std::string path_key(std::string_view kind, LayerId layer, std::string_view path){
	return std::string(kind) + std::to_string(layer.value) + "/" + std::string(path);
}

// "version/<layer>/<path length>:<path>#<version>": the length keeps one path's versions from
// being taken for another's, whatever bytes paths contain
std::string versions_of(LayerId layer, std::string_view path){
	return std::string(VERSION) + std::to_string(layer.value) + "/" + std::to_string(path.size()) + ":" +
	       std::string(path) + "#";
}

std::string version_key(LayerId layer, std::string_view path, uint64_t version){
	std::string digits = std::to_string(version);
	digits.insert(0, VERSION_DIGITS - digits.size(), '0');
	return versions_of(layer, path) + digits;
}

// how long a tombstone keeps a deleted version restorable, by storage class
uint64_t retention_s(StorageClass c) { return static_cast<uint64_t>(retention_of(c).count()); }

ApproverCheck approver_check(const FileServices &s, LayerId layer){
	return [&s, layer](const Approval &a){
		return s.identity->authorize_at({.subject = a.approver, .proof = a.proof}, layer,
		                                Capability::approve_critical_delete, a.timestamp_us);
	};
}

// whether `m`'s author held WRITE in `layer` when it signed, a tombstone keeps its class's
// retention, and, for a Critical deletion that is to count as done, whether enough approvers held
// APPROVE_CRITICAL_DELETE when they approved
bool entitled(const FileServices &s, LayerId layer, const Manifest &m, bool done){
	const Credential author{.subject = m.author, .proof = m.author_proof};
	const bool writer = s.identity->authorize_at(author, layer, Capability::write, m.timestamp_us).ok();
	const bool tombstone = m.kind == ManifestKind::tombstone;
	return writer && (!tombstone || m.retention_s == retention_s(m.storage_class)) &&
	       (!done || !tombstone || m.storage_class != StorageClass::critical ||
	        check_approvals(m, s.critical_approvals, approver_check(s, layer)).ok());
}

// which records a lookup trusts: those of a path's history and head, or its pending deletion
enum class Records : uint8_t { done, pending };

struct Lookup{
	LayerId layer;
	std::string_view path;
	Records records = Records::done;
};

// the manifests among `values` that decode, carry their author's signature, name the layer and
// path looked up, and are entitled; the rest are dropped, as hostile or damaged input, replayed
// from another path or layer, or signed without the grants they need (Architecture §5.2, §13.1)
std::vector<Manifest> trusted(const FileServices &s, const Lookup &at, const std::vector<Bytes> &values){
	std::vector<Manifest> out;
	for (const Bytes &v : values){
		Result<Manifest> m = decode_manifest(v);
		if (m.ok() && signed_by_author(m.value()) && m.value().layer == at.layer &&
		    m.value().path == at.path && entitled(s, at.layer, m.value(), at.records == Records::done)){
			out.push_back(std::move(m).value());
		}
	}
	return out;
}

const Manifest &newest(const std::vector<Manifest> &versions){
	return *std::ranges::max_element(
		versions, {}, [](const Manifest &m) { return std::tie(m.version, m.timestamp_us, m.author); });
}

struct Head{
	std::vector<Manifest> versions;
	size_t untrusted = 0;
	Bytes context;           // covers every sibling, trusted or not, so the next put replaces them all
	bool fell_back = false;  // `versions` is the history's newest trusted version, not a current one
	bool complete = true;    // read from a quorum: no acknowledged write is missing
};

// no stored path is longer than MAX_PATH_BYTES, so none is looked up either: every control-plane
// key and prefix the file layer builds stays bounded
Result<void> within_limit(std::string_view path){
	return path.size() > MAX_PATH_BYTES
	           ? Result<void>(Error{"path longer than " + std::to_string(MAX_PATH_BYTES) + " bytes"})
	           : Result<void>();
}

// the newest file version older than `version` or, if `critical`, the newest Critical one no
// approved Critical deletion followed, whose units no purge freed; or null. `history` is oldest
// first.
const Manifest *last_file_before(const std::vector<Manifest> &history, uint64_t version, bool critical){
	const Manifest *found = nullptr;
	for (const Manifest &m : history){
		const bool is_critical = m.storage_class == StorageClass::critical;
		if (m.version < version && critical && is_critical && m.kind == ManifestKind::tombstone){
			found = nullptr;
		}
		const bool wanted = !critical || is_critical;
		found = m.kind == ManifestKind::file && m.version < version && wanted ? &m : found;
	}
	return found;
}

// the trusted manifests stored for one version of `path`: its siblings, if writers clashed
Result<std::vector<Manifest>> versions_at(const FileServices &s, LayerId layer, std::string_view path,
                                          uint64_t version){
	const Result<Versioned> record = s.control->get(text_bytes(version_key(layer, path, version)));
	GFS_TRY(record);
	return trusted(s, {.layer = layer, .path = path}, record.value().siblings);
}

// a deletion that is not Critical over a Critical version needed no approvals, so it does not
// count: the head falls back to that version, which a repair commits again (§11.3). It reads two
// records, the deletion's own version and the one below, not the whole history.
Result<void> unhide_critical(const FileServices &s, LayerId layer, std::string_view path, Head &h){
	if (h.versions.empty() || newest(h.versions).kind != ManifestKind::tombstone ||
	    newest(h.versions).storage_class == StorageClass::critical){
		return {};
	}
	const uint64_t version = newest(h.versions).version;
	std::vector<Manifest> around = h.versions;
	for (const uint64_t v : {version, version - 1}){
		const Result<std::vector<Manifest>> at =
			v == 0 ? Result<std::vector<Manifest>>(std::vector<Manifest>{}) : versions_at(s, layer, path, v);
		GFS_TRY(at);
		around.insert(around.end(), at.value().begin(), at.value().end());
	}
	std::ranges::sort(around, {}, [](const Manifest &m) { return m.version; });
	const Manifest *const hidden = last_file_before(around, version + 1, true);
	if (hidden != nullptr){
		h.versions = {*hidden};
		h.fell_back = true;
	}
	return {};
}

// the head of `path` as its record `read` holds it
Result<Head> head_of(const FileServices &s, LayerId layer, std::string_view path, const Versioned &read){
	Head h{.versions = trusted(s, {.layer = layer, .path = path}, read.siblings),
	       .context = read.context,
	       .complete = read.complete};
	h.untrusted = read.siblings.size() - h.versions.size();
	// a head of untrusted records alone (forged, or by a member since revoked) falls back to the
	// newest trusted version in the history; the context still covers them, so a put replaces them
	const Result<std::vector<Manifest>> history = h.versions.empty() && h.untrusted > 0
	                                                  ? file_history(s, layer, path)
	                                                  : Result<std::vector<Manifest>>(Error{"not needed"});
	if (history.ok() && !history.value().empty()){
		h.versions.push_back(newest(history.value()));
		h.fell_back = true;
	}
	const Result<void> unhidden = unhide_critical(s, layer, path, h);
	return unhidden.ok() ? Result<Head>(std::move(h)) : Result<Head>(unhidden.error());
}

Result<Head> head(const FileServices &s, LayerId layer, std::string_view path){
	GFS_TRY(within_limit(path));
	const Result<Versioned> record = s.control->get(text_bytes(path_key(HEAD, layer, path)));
	return record.ok() ? head_of(s, layer, path, record.value()) : Result<Head>(record.error());
}

// a write starts only from a head read from a quorum of its keepers: one read from fewer may
// miss versions, and a version number or deletion taken from it could clash with them
Result<Head> head_to_write(const FileServices &s, LayerId layer, std::string_view path){
	Result<Head> h = head(s, layer, path);
	if (h.ok() && !h.value().complete){
		return Error{"its record could not be read from a quorum of its keepers; try again"};
	}
	return h;
}

// a path is a file or a folder, never both: `path`, whose head is `h`, becomes a file only if no
// part of it above is one and no file lies under it. Not asked of a path that is a file already.
Result<void> free_of_kin(const FileServices &s, LayerId layer, std::string_view path, const Head &h){
	const auto file = [](const Manifest &m) { return m.kind == ManifestKind::file; };
	if (!h.versions.empty() && file(newest(h.versions))){
		return {};
	}
	for (size_t at = path.find('/'); at != std::string_view::npos; at = path.find('/', at + 1)){
		const Result<Head> above = head(s, layer, path.substr(0, at));
		GFS_TRY(above);
		if (!above.value().versions.empty() && file(newest(above.value().versions))){
			return Error{"'" + std::string(path.substr(0, at)) + "' is a file, not a folder"};
		}
	}
	// no path fits under one at the length limit
	const Result<FileList> under = path.size() + 1 < MAX_PATH_BYTES
	                                   ? list_files(s, layer, std::string(path) + "/")
	                                   : Result<FileList>(FileList{});
	GFS_TRY(under);
	return std::ranges::any_of(under.value().files, file, &Listing::current)
	           ? Result<void>(Error{"it is a folder: files lie under it"})
	           : Result<void>{};
}

// right above the newest trusted version: an untrusted one, whatever it numbers, makes no gap
uint64_t next_version(const Head &h) { return (h.versions.empty() ? 0 : newest(h.versions).version) + 1; }

// records a signed `m` under its version and as the path's new head; the last version number is
// refused, as decode_manifest refuses it
Result<Manifest> store_version(const FileServices &s, LayerId layer, Manifest m, const Bytes &context){
	if (m.version == UINT64_MAX){
		return Error{m.path + ": no version numbers left"};
	}
	const Bytes encoded = encode_manifest(m);
	const Result<void> stored =
		s.control->put(text_bytes(version_key(layer, m.path, m.version)), encoded, {});
	const Result<void> headed =
		stored.ok() ? s.control->put(text_bytes(path_key(HEAD, layer, m.path)), encoded, context) : stored;
	return headed.ok() ? Result<Manifest>(std::move(m)) : Result<Manifest>(headed.error());
}

// dates and signs `m`, then stores it as the path's new head
Result<Manifest> commit(const FileServices &s, LayerId layer, Manifest m, const Bytes &context){
	m.timestamp_us = s.clock();
	sign_manifest(m, s.author);
	return store_version(s, layer, std::move(m), context);
}

// appends to `window` the source's bytes after it, up to SEGMENT_SIZE or the file's end
Result<void> fill(const FilePut &put, uint64_t offset, Bytes &window){
	const uint64_t at = offset + window.size();
	const uint64_t length = std::min<uint64_t>(SEGMENT_SIZE - window.size(), put.size - at);
	window.resize(window.size() + length);
	return put.read(at, std::span(window).last(length));
}

// the next segment of `put`, cut from `window` and prepared; `offset` moves past it
Result<PreparedSegment> next_segment(const Services &io, const FilePut &put, uint64_t &offset,
                                     Bytes &window){
	const Result<void> filled = fill(put, offset, window);
	GFS_TRY(filled);
	const size_t cut = io.chunker->cut(window);
	Result<PreparedSegment> out = prepare_segment(
		io, {.layer = put.layer, .storage_class = put.storage_class, .data = ByteView(window).first(cut)});
	window.erase(window.begin(), window.begin() + static_cast<std::ptrdiff_t>(cut));
	offset += cut;
	return out;
}

// writes `put` segment by segment into `m`; the window holds at most SEGMENT_SIZE bytes, what
// follows a cut kept for the next segment, which is prepared on another thread while this one is
// stored
Result<void> write_segments(const Services &io, const Topology &eligible, const FilePut &put, Manifest &m){
	if (put.size == 0){
		return {};
	}
	Bytes window;
	uint64_t offset = 0;
	Result<PreparedSegment> current = next_segment(io, put, offset, window);
	for (;;){
		GFS_TRY(current);
		const bool more = offset < put.size;
		std::future<Result<PreparedSegment>> next;
		if (more){
			next = std::async(std::launch::async, [&] { return next_segment(io, put, offset, window); });
		}
		const Result<SegmentRecord> record = store_segment(io, eligible, current.value());
		if (more){
			current = next.get();
		}
		GFS_TRY(record);
		m.segments.push_back(record.value());
		if (!more){
			return {};
		}
	}
}

// the newest current version of a file, refused if it is a tombstone
Result<FileRead> current_file(const FileServices &s, LayerId layer, std::string_view path){
	const Result<Head> current = head(s, layer, path);
	GFS_TRY(current);
	if (current.value().versions.empty()){
		const size_t untrusted = current.value().untrusted;
		return Error{untrusted == 0
		                 ? "no such file"
		                 : std::to_string(untrusted) +
		                       " current records, none decodes, is signed by its author and carries the "
		                       "grants it needs"};
	}
	const Manifest &m = newest(current.value().versions);
	if (m.kind == ManifestKind::tombstone){
		return Error{"deleted in version " + std::to_string(m.version)};
	}
	return FileRead{
		.manifest = m, .complete = current.value().complete, .versions = current.value().versions.size()};
}

// the most bytes the record of a manifest of `segments` segments of `units` units can take: per
// segment its index, sizes, hash and key, and an id and a holder per unit; besides, its path, its
// author's chain, a full version vector and a KiB of fixed fields
uint64_t record_bound(uint64_t segments, uint64_t units, size_t path_bytes){
	const uint64_t per_segment =
		4 * MAX_VARINT_BYTES + ID_SIZE + MAX_SEALED_KEY_BYTES + 1 + 2 * ID_SIZE * units;
	return segments * per_segment + path_bytes + MAX_CHAIN_BYTES +
	       MAX_VECTOR_ENTRIES * (ID_SIZE + sizeof(uint64_t)) + KiB;
}

// the pending tombstone `record` holds for the same version as `fresh`, or `fresh`, signed now
Manifest pending_or(const FileServices &s, const Versioned &record, Manifest fresh){
	const std::vector<Manifest> pending =
		trusted(s, {.layer = fresh.layer, .path = fresh.path, .records = Records::pending}, record.siblings);
	const auto same = std::ranges::find_if(pending, [&](const Manifest &m){
		return m.kind == ManifestKind::tombstone && m.version == fresh.version &&
		       m.storage_class == fresh.storage_class;
	});
	if (same != pending.end()){
		return *same;
	}
	fresh.timestamp_us = s.clock();
	sign_manifest(fresh, s.author);
	return fresh;
}

// adds this writer's approval to the pending tombstone of a Critical file (or starts one, over
// the head `current` as read), and makes it current once enough distinct approvers signed; the
// approvals cover the body its author signed, so it is stored as it is, not signed again
Result<Removal> approve_removal(const FileServices &s, LayerId layer, const Head &current,
                                Manifest tombstone){
	const Bytes key = text_bytes(path_key(PENDING, layer, tombstone.path));
	const Result<Versioned> record = s.control->get(key);
	GFS_TRY(record);
	tombstone = pending_or(s, record.value(), std::move(tombstone));
	Result<void> stored = approve(tombstone, s.author, s.clock());
	const bool enough = stored.ok() && entitled(s, layer, tombstone, true);
	if (enough){
		const Result<Manifest> made = store_version(s, layer, tombstone, current.context);
		stored = made.ok() ? stored : Result<void>(made.error());
	} else if (stored.ok()){
		stored = s.control->put(key, encode_manifest(tombstone), record.value().context);
	}
	GFS_TRY(stored);
	const size_t approvals = count_approvals(tombstone, approver_check(s, layer));
	return Removal{.tombstone = std::move(tombstone), .approvals = approvals, .done = enough};
}

Bytes holder_key(const UnitRef &ref){
	return text_bytes("holder/" + std::to_string(ref.layer.value) + "/" + to_hex(view(ref.id.bytes)));
}

// the peers a provider record names, every sibling's
std::set<PeerId> announced(const Versioned &record){
	std::set<PeerId> out;
	for (const Bytes &v : record.siblings){
		for (Reader r(v); r.remaining() >= ID_SIZE;){
			PeerId p;
			r.fill(p.bytes);
			out.insert(p);
		}
	}
	return out;
}

// a read its recorded holders failed, tried again where a repair or a cache announced its units
Result<Bytes> read_announced(const FileServices &s, const Services &io, const SegmentRead &read,
                             const Error &failed){
	const Result<SegmentRecord> now =
		placed(s, read.layer, *read.record,
	           [](const UnitRef & /*ref*/, const PeerId & /*peer*/, bool announced) { return announced; });
	if (!now.ok() || now.value().holders == read.record->holders){
		return failed;
	}
	SegmentRead again = read;
	again.record = &now.value();
	Result<Bytes> second = read_segment(io, again);
	return second.ok() ? std::move(second) : Result<Bytes>(failed);
}

}  // namespace

bool history_key(ByteView key){
	return std::ranges::equal(key.first(std::min(key.size(), VERSION.size())),
	                          std::as_bytes(std::span(VERSION)));
}

Result<void> announce_holder(const FileServices &s, const UnitRef &ref, const PeerId &peer){
	const Result<Versioned> known = s.control->get(holder_key(ref));
	GFS_TRY(known);
	return announced(known.value()).contains(peer) ? Result<void>{}
	                                               : s.control->put(holder_key(ref), view(peer.bytes), {});
}

Result<SegmentRecord> placed(const FileServices &s, LayerId layer, SegmentRecord r, const LiveHolder &live){
	std::map<UnitId, std::set<PeerId>> known;  // each unit's provider record, read once
	for (size_t u = 0; u < std::min(r.holders.size(), r.unit_ids.size()); ++u){
		const UnitRef ref{.layer = layer, .id = r.unit_ids[u]};
		if (live(ref, r.holders[u], false)){
			continue;
		}
		if (!known.contains(ref.id)){
			const Result<Versioned> record = s.control->get(holder_key(ref));
			GFS_TRY(record);
			known.emplace(ref.id, announced(record.value()));
		}
		const auto next = std::ranges::find_if(known[ref.id], [&](const PeerId &p){
			return std::ranges::find(r.holders, p) == r.holders.end() && live(ref, p, true);
		});
		r.holders[u] = next == known[ref.id].end() ? r.holders[u] : *next;
	}
	return r;
}

Result<Manifest> placed(const FileServices &s, Manifest m, const LiveHolder &live){
	for (SegmentRecord &r : m.segments){
		Result<SegmentRecord> now = placed(s, m.layer, std::move(r), live);
		GFS_TRY(now);
		r = std::move(now).value();
	}
	return m;
}

// refused before anything is sent if its manifest could not be stored: a write of terabytes must
// not fail at its last step
// whether `path` names a file as a folder or a mount can show it: parts between single slashes,
// none empty, `.` or `..`, and no control character
bool well_formed(std::string_view path){
	bool parts = !path.empty();
	for (size_t at = 0; parts && at <= path.size();){
		const size_t end = std::min(path.find('/', at), path.size());
		const std::string_view part = path.substr(at, end - at);
		parts = !part.empty() && part != "." && part != "..";
		at = end + 1;
	}
	return parts && std::ranges::none_of(path, [](char c) { return static_cast<unsigned char>(c) < ' '; });
}

Result<Manifest> put_file(const FileServices &s, const Topology &eligible, const FilePut &put){
	const std::string what = "put " + put.path + ": ";
	if (!well_formed(put.path)){
		return Error{what +
		             "a path is parts between single slashes, none empty, . or .., with no "
		             "control character"};
	}
	if (put.size > MAX_SEGMENTS * SEGMENT_SIZE){
		return Error{what + "larger than " + std::to_string(MAX_SEGMENTS) + " segments"};
	}
	const RedundancySpec spec = s.redundancy.spec_for(put.storage_class);
	const uint64_t segments = (put.size + SEGMENT_MIN_SIZE - 1) / SEGMENT_MIN_SIZE;
	if (record_bound(segments, uint64_t{spec.data_units} + spec.parity_units, put.path.size()) >
	    MAX_RECORD_BYTES){
		return Error{what + "its manifest of " + std::to_string(segments) +
		             " segments would not fit one record; store it in parts"};
	}
	Manifest m;
	m.layer = put.layer;
	m.path = put.path;
	m.storage_class = put.storage_class;
	m.redundancy = spec;
	m.codec_id = static_cast<uint8_t>(s.io.codec->id());
	const Result<Head> current = head_to_write(s, put.layer, put.path);
	const Result<Services> io = current.ok() ? services_of(s, m) : current.error();
	if (!io.ok()){
		return Error{what + io.error().message};
	}
	m.version = next_version(current.value());
	// what lies above and under a new path is read while its units are stored
	Result<void> written;
	Result<void> alone;
	for_each_parallel(2, 2, [&](size_t i){
		(i == 0 ? written : alone) = i == 0 ? write_segments(io.value(), eligible, put, m)
		                                    : free_of_kin(s, put.layer, put.path, current.value());
	});
	if (!written.ok() || !alone.ok()){
		return Error{what + (written.ok() ? alone : written).error().message};
	}
	return commit(s, put.layer, std::move(m), current.value().context);
}

// each segment that overlaps the range, read only where it does
// the file version `get` names: one a reader still holds open is read after the path changed
Result<FileRead> version_file(const FileServices &s, const FileGet &get){
	const Result<std::vector<Manifest>> at = versions_at(s, get.layer, get.path, get.version);
	GFS_TRY(at);
	if (at.value().empty() || newest(at.value()).kind != ManifestKind::file){
		return Error{"no file is its version " + std::to_string(get.version)};
	}
	return FileRead{.manifest = newest(at.value()), .complete = true, .versions = at.value().size()};
}

Result<FileRead> get_file(const FileServices &s, const FileGet &get, const FileSink &write){
	const std::string what = "get " + std::string(get.path) + ": ";
	Result<FileRead> read = get.version == 0 ? current_file(s, get.layer, get.path) : version_file(s, get);
	const Result<Services> io = read.ok() ? services_of(s, read.value().manifest) : read.error();
	if (!io.ok()){
		return Error{what + io.error().message};
	}
	const uint64_t end = get.size > UINT64_MAX - get.offset ? UINT64_MAX : get.offset + get.size;
	std::vector<SegmentRead> parts;
	uint64_t start = 0;
	for (const SegmentRecord &r : read.value().manifest.segments){
		const uint64_t from = std::max(start, get.offset);
		const uint64_t to = std::min(start + r.plain_bytes, end);
		if (from < to){
			parts.push_back({.layer = get.layer, .record = &r, .offset = from - start, .size = to - from});
		}
		start += r.plain_bytes;
	}
	const auto part = [&](size_t i){
		Result<Bytes> segment = read_segment(io.value(), parts[i]);
		return segment.ok() ? std::move(segment) : read_announced(s, io.value(), parts[i], segment.error());
	};
	// the READ_AHEAD segments after the one awaited are read meanwhile, and no further ahead; one
	// at a time over a transport that takes one call at a time
	const size_t depth = io.value().parallel ? READ_AHEAD : 0;
	std::deque<std::future<Result<Bytes>>> ahead;
	for (size_t i = 0, next = 0; i < parts.size(); ++i){
		for (; next < parts.size() && next <= i + depth; ++next){
			ahead.push_back(std::async(std::launch::async, part, next));
		}
		const Result<Bytes> segment = ahead.front().get();
		ahead.pop_front();
		const Result<void> written = segment.ok() ? write(segment.value()) : segment.error();
		if (!written.ok()){
			return Error{what + written.error().message};
		}
	}
	return read;
}

Result<Removal> remove_file(const FileServices &s, LayerId layer, std::string_view path){
	const Result<Head> current = head_to_write(s, layer, path);
	GFS_TRY(current);
	const std::string what = "rm " + std::string(path) + ": ";
	if (current.value().versions.empty() ||
	    newest(current.value().versions).kind == ManifestKind::tombstone){
		return Error{what + "no such file"};
	}
	Manifest tombstone;
	tombstone.kind = ManifestKind::tombstone;
	tombstone.layer = layer;
	tombstone.path = std::string(path);
	tombstone.version = next_version(current.value());
	tombstone.storage_class = newest(current.value().versions).storage_class;
	tombstone.retention_s = retention_s(tombstone.storage_class);
	if (tombstone.storage_class == StorageClass::critical){
		const Result<void> approver =
			s.identity->authorize({.subject = s.author.key->public_key, .proof = s.author.proof}, layer,
		                          Capability::approve_critical_delete);
		return approver.ok() ? approve_removal(s, layer, current.value(), std::move(tombstone))
		                     : Error{what + "only an approver may approve deleting a Critical file: " +
		                             approver.error().message};
	}
	Result<Manifest> made = commit(s, layer, std::move(tombstone), current.value().context);
	GFS_TRY(made);
	return Removal{.tombstone = std::move(made).value(), .approvals = 0, .done = true};
}

Result<Manifest> rename_file(const FileServices &s, LayerId layer, std::string_view from,
                             std::string_view to){
	const std::string what = "rename " + std::string(from) + ": ";
	if (!well_formed(to) || from == to){
		return Error{what + "'" + std::string(to) + "' is no path to rename it to"};
	}
	const Result<FileRead> source = current_file(s, layer, from);
	const Result<Head> target = source.ok() ? head_to_write(s, layer, to) : source.error();
	const Result<void> alone = target.ok() ? free_of_kin(s, layer, to, target.value()) : target.error();
	if (!alone.ok()){
		return Error{what + alone.error().message};
	}
	Manifest moved = source.value().manifest;
	if (!source.value().complete || moved.storage_class == StorageClass::critical){
		return Error{what + (source.value().complete
		                         ? "a Critical file is not renamed, as deleting it needs approvers"
		                         : "its record could not be read from a quorum of its keepers; try again")};
	}
	moved.path = std::string(to);
	moved.version = next_version(target.value());
	Result<Manifest> made = commit(s, layer, std::move(moved), target.value().context);
	const Result<Removal> removed = made.ok() ? remove_file(s, layer, from) : Result<Removal>(made.error());
	return removed.ok() ? std::move(made) : Result<Manifest>(Error{what + removed.error().message});
}

// read in one scan. A record counts only under its own version's key and below the first number
// no key holds, so a writer that numbers past a gap adds nothing.
Result<std::vector<Manifest>> file_history(const FileServices &s, LayerId layer, std::string_view path,
                                           bool whole){
	// one conditional, not two early returns: GCC 12 then warns, wrongly, of a free off the heap below
	const Result<void> bounded = within_limit(path);
	const std::string prefix = versions_of(layer, path);
	const Result<Scan> scan =
		bounded.ok() ? s.control->scan({.prefix = text_bytes(prefix)}) : Result<Scan>(bounded.error());
	GFS_TRY(scan);
	const auto partial = [](const Scanned &at) { return !at.record.complete; };
	if (whole && (!scan.value().complete || std::ranges::any_of(scan.value().records, partial))){
		return Error{"its versions were read from too few keepers; they may be down"};
	}
	std::vector<Manifest> out;
	uint64_t top = 0;
	for (const Scanned &at : scan.value().records){
		const auto *digits = static_cast<const char *>(static_cast<const void *>(at.key.data()));
		uint64_t number = 0;  // 0 if a key is junk
		std::from_chars(digits + std::min(at.key.size(), prefix.size()), digits + at.key.size(), number);
		if (number > top + 1){
			break;  // keys sort by version
		}
		top = std::max(top, number);
		for (Manifest &m : trusted(s, {.layer = layer, .path = path}, at.record.siblings)){
			if (text_bytes(version_key(layer, path, m.version)) == at.key){
				out.push_back(std::move(m));
			}
		}
	}
	return out;
}

// one scan of the heads under the prefix: no read per path
Result<FileList> list_files(const FileServices &s, LayerId layer, std::string_view prefix){
	const std::string root = path_key(HEAD, layer, "");
	GFS_TRY(within_limit(prefix));
	const Result<Scan> scan = s.control->scan({.prefix = text_bytes(root + std::string(prefix))});
	GFS_TRY(scan);
	FileList out{.files = {}, .complete = scan.value().complete};
	for (const Scanned &at : scan.value().records){
		const std::string path(
			static_cast<const char *>(static_cast<const void *>(at.key.data())) + root.size(),
			at.key.size() - root.size());
		// a key no path could have was stored by hand; it names no file and stops no listing
		const Result<Head> h =
			path.size() <= MAX_PATH_BYTES ? head_of(s, layer, path, at.record) : Result<Head>(Head{});
		GFS_TRY(h);
		if (!h.value().versions.empty()){
			out.files.push_back(Listing{.current = newest(h.value().versions),
			                            .versions = h.value().versions.size(),
			                            .untrusted = h.value().untrusted,
			                            .fell_back = h.value().fell_back,
			                            .complete = h.value().complete});
		}
	}
	return out;
}

Result<Services> services_of(const FileServices &s, const Manifest &m){
	Services io = s.io;
	io.redundancy = s.redundancy.scheme_for(m.redundancy);
	io.signer = &s.author;
	if (io.redundancy == nullptr){
		return Error{"no redundancy scheme for " + std::to_string(unit_count(m.redundancy)) +
		             " units of kind " + std::to_string(static_cast<unsigned>(m.redundancy.kind))};
	}
	if (m.codec_id != static_cast<uint8_t>(io.codec->id())){
		return Error{"written with codec " + std::to_string(m.codec_id) + ", which this peer lacks"};
	}
	return io;
}

// the head must still hold `base` as its newest version: a write that came in meanwhile wins, and
// the caller tries again from what is now current
Result<Manifest> commit_successor(const FileServices &s, LayerId layer, const Manifest &base, Manifest next){
	const Result<Head> current = head_to_write(s, layer, base.path);
	GFS_TRY(current);
	if (current.value().versions.empty() ||
	    encode_manifest(newest(current.value().versions)) != encode_manifest(base)){
		return Error{"commit " + base.path + ": version " + std::to_string(base.version) +
		             " is no longer current"};
	}
	next.version = next_version(current.value());
	return commit(s, layer, std::move(next), current.value().context);
}

// brings back the version before the tombstone as a new version with the same units, while the
// retention lasts (Architecture §11.3); past it, a deletion that was not Critical still brings
// back the newest Critical version before it
// whether enough holders of every segment of `m` still store its units: whatever the clocks say,
// a restore brings back nothing a purge already freed
Result<void> still_held(const FileServices &s, const Services &io, const Manifest &m){
	const LiveHolder holds = [&io](const UnitRef &ref, const PeerId &p, bool /*announced*/){
		return holds_unit(io, ref, p);
	};
	for (const SegmentRecord &recorded : m.segments){
		const Result<SegmentRecord> now = placed(s, m.layer, recorded, holds);
		GFS_TRY(now);
		const SegmentRecord &r = now.value();
		size_t held = 0;
		for (size_t u = 0; u < r.holders.size(); ++u){
			held += holds({.layer = m.layer, .id = r.unit_ids[u]}, r.holders[u], false) ? 1 : 0;
		}
		if (held < io.redundancy->required_units()){
			return Error{"the units of version " + std::to_string(m.version) +
			             " are gone or out of reach: " + std::to_string(held) + " of the " +
			             std::to_string(r.holders.size()) + " holders of a segment still store theirs"};
		}
	}
	return {};
}

Result<Manifest> restore_file(const FileServices &s, LayerId layer, std::string_view path){
	const std::string what = "restore " + std::string(path) + ": ";
	const Result<Head> current = head_to_write(s, layer, path);
	if (!current.ok() || current.value().versions.empty()){
		return Error{what + (current.ok() ? "no such file" : current.error().message)};
	}
	const Manifest tombstone = newest(current.value().versions);
	if (tombstone.kind != ManifestKind::tombstone){
		return Error{what + "version " + std::to_string(tombstone.version) + " is not deleted"};
	}
	const bool ended = s.clock() >= retention_end_us(s, layer, tombstone);
	if (ended && tombstone.storage_class == StorageClass::critical){
		return Error{what + "its retention ended; its units may be gone"};
	}
	const Result<std::vector<Manifest>> history = file_history(s, layer, path, true);
	if (!history.ok()){
		return Error{what + history.error().message};
	}
	const Manifest *const kept = last_file_before(history.value(), tombstone.version, ended);
	if (kept == nullptr){
		return Error{
			what + (ended ? "its retention ended; its units may be gone" : "no version before the deletion")};
	}
	const Result<Services> io = services_of(s, *kept);
	Result<void> held = io.ok() ? still_held(s, io.value(), *kept) : Result<void>(io.error());
	held = held.ok() ? free_of_kin(s, layer, path, current.value()) : held;
	return held.ok() ? commit_successor(s, layer, tombstone, *kept) : Error{what + held.error().message};
}

// a Critical deletion counts from its last approval that counts, as anyone relaying it may add one
uint64_t written_us(const FileServices &s, LayerId layer, const Manifest &m){
	const bool approved = m.kind == ManifestKind::tombstone && m.storage_class == StorageClass::critical;
	return std::max(m.timestamp_us, approved ? last_approval_us(m, approver_check(s, layer)) : 0);
}

// saturates rather than wrapping, so no timestamp makes a deletion due early
uint64_t retention_end_us(const FileServices &s, LayerId layer, const Manifest &tombstone){
	const uint64_t from = written_us(s, layer, tombstone);
	const uint64_t retention = to_us(std::chrono::seconds(tombstone.retention_s));
	return from > UINT64_MAX - retention ? UINT64_MAX : from + retention;
}

Result<size_t> cache_file(const FileServices &s, LayerId layer, std::string_view path, const PeerId &peer){
	const Result<FileRead> read = current_file(s, layer, path);
	const Result<Services> io = read.ok() ? services_of(s, read.value().manifest) : read.error();
	Result<void> done = io.ok() ? Result<void>{} : Result<void>(io.error());
	for (size_t i = 0; done.ok() && i < read.value().manifest.segments.size(); ++i){
		const SegmentRead at{.layer = layer, .record = &read.value().manifest.segments[i]};
		const Result<UnitRef> ref = cache_segment(io.value(), at, peer);
		done = ref.ok() ? announce_holder(s, ref.value(), peer) : ref.error();
	}
	return done.ok() ? Result<size_t>(read.value().manifest.segments.size())
	                 : Result<size_t>(Error{"cache " + std::string(path) + ": " + done.error().message});
}

}  // namespace gfs
