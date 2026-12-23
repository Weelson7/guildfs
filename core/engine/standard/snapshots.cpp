#include <algorithm>

#include "engine/standard/versions.hpp"
#include "wire/bytes.hpp"

namespace gfs{

namespace{

std::string prefix_of(LayerId layer) { return "snapshot/" + std::to_string(layer.value) + "/"; }

Bytes key_of(LayerId layer, std::string_view name) { return text_bytes(prefix_of(layer) += name); }

Bytes encode(const Snapshot &snap){
	Bytes out;
	Writer w(out);
	w.varint(snap.size());
	for (const auto &[path, version] : snap){
		w.blob(text_bytes(path));
		w.varint(version);
	}
	return out;
}

Result<Snapshot> decode(ByteView in){
	Snapshot out;
	Reader r(in);
	const uint64_t count = in.empty() ? 0 : r.varint();
	for (uint64_t i = 0; i < count && r.ok(); ++i){
		const ByteView path = r.blob(MAX_PATH_BYTES);
		const uint64_t version = r.varint();
		out.emplace(
			std::string(static_cast<const char *>(static_cast<const void *>(path.data())), path.size()),
			version);
	}
	return r.at_end() ? Result<Snapshot>(std::move(out))
	                  : Error{"a snapshot record of " + std::to_string(in.size()) + " bytes is malformed"};
}

// makes `version` of `path` current again, unless it still is; whether it had to
Result<bool> restore_one(const FileServices &s, LayerId layer, const std::string &path, uint64_t version){
	// the base is the path's current version, as a write would take it
	const Result<FileList> listed = list_files(s, layer, path);
	const auto head = listed.ok() ? std::ranges::find(listed.value().files, path,
	                                                  [](const Listing &l) { return l.current.path; })
	                              : std::vector<Listing>::const_iterator{};
	const Result<std::vector<Manifest>> history =
		listed.ok() && head != listed.value().files.end()
			? file_history(s, layer, path)
			: Result<std::vector<Manifest>>(Error{"it has no current version to restore over"});
	if (!history.ok()){
		return Error{path + ": " + history.error().message};
	}
	const std::vector<Manifest> &h = history.value();
	const auto kept = std::ranges::find_if(
		h, [&](const Manifest &m) { return m.version == version && m.kind == ManifestKind::file; });
	const Manifest &latest = head->current;
	if (kept == h.end()){
		return Error{path + ": version " + std::to_string(version) + " is not in its history"};
	}
	// already current, or current again by a restore since: the same units
	if (latest.kind == ManifestKind::file &&
	    std::ranges::equal(latest.segments, kept->segments, {}, &SegmentRecord::unit_ids,
	                       &SegmentRecord::unit_ids)){
		return false;
	}
	const Result<Manifest> committed = commit_successor(s, layer, latest, *kept);
	return committed.ok() ? Result<bool>(true) : Result<bool>(Error{path + ": " + committed.error().message});
}

}  // namespace

Result<size_t> take_snapshot(const FileServices &s, LayerId layer, std::string_view prefix,
                             std::string_view name){
	if (name.empty() || name.find('/') != std::string_view::npos){
		return Error{"snapshot: a name is not empty and holds no /"};
	}
	const Bytes key = key_of(layer, name);
	const Result<Versioned> old = s.control->get(key);
	const Result<FileList> listed = old.ok() ? list_files(s, layer, prefix) : old.error();
	if (!listed.ok()){
		return Error{"snapshot: " + listed.error().message};
	}
	const bool taken = std::ranges::any_of(old.value().siblings, [](const Bytes &v) { return !v.empty(); });
	if (taken || !listed.value().complete || !old.value().complete){
		return Error{"snapshot: " + (taken ? std::string(name) + " exists"
		                                   : std::string("the keepers could not list every path"))};
	}
	Snapshot snap;
	for (const Listing &l : listed.value().files){
		if (l.current.kind == ManifestKind::file){
			snap.emplace(l.current.path, l.current.version);
		}
	}
	if (snap.empty()){
		return Error{"snapshot: no file under '" + std::string(prefix) + "'"};
	}
	const Result<void> put = s.control->put(key, encode(snap), old.value().context);
	return put.ok() ? Result<size_t>(snap.size()) : Result<size_t>(put.error());
}

Result<size_t> restore_snapshot(const FileServices &s, LayerId layer, std::string_view name){
	const Result<Versioned> got = s.control->get(key_of(layer, name));
	const size_t siblings = got.ok() ? got.value().siblings.size() : 0;
	const std::string missing = siblings > 1 ? "it was taken twice at once" : "it does not exist";
	const Result<Snapshot> snap = siblings == 1
	                                  ? decode(got.value().siblings[0])
	                                  : Result<Snapshot>(Error{got.ok() ? missing : got.error().message});
	if (!snap.ok() || snap.value().empty()){
		return Error{"restore snapshot " + std::string(name) + ": " +
		             (snap.ok() ? "it names no file" : snap.error().message)};
	}
	size_t restored = 0;
	for (const auto &[path, version] : snap.value()){
		const Result<bool> done = restore_one(s, layer, path, version);
		if (!done.ok()){
			return Error{"restore snapshot " + std::string(name) + ": " + done.error().message};
		}
		restored += done.value() ? 1 : 0;
	}
	return restored;
}

Result<void> drop_snapshot(const FileServices &s, LayerId layer, std::string_view name){
	const Bytes key = key_of(layer, name);
	const Result<Versioned> got = s.control->get(key);
	GFS_TRY(got);
	if (std::ranges::all_of(got.value().siblings, [](const Bytes &v) { return v.empty(); })){
		return Error{"drop snapshot " + std::string(name) + ": it does not exist"};
	}
	return s.control->put(key, {}, got.value().context);
}

Result<std::vector<std::pair<std::string, size_t>>> list_snapshots(const FileServices &s, LayerId layer){
	const std::string prefix = prefix_of(layer);
	const Result<Scan> scan = s.control->scan({.prefix = text_bytes(prefix)});
	GFS_TRY(scan);
	std::vector<std::pair<std::string, size_t>> out;
	for (const Scanned &at : scan.value().records){
		const bool one = at.record.siblings.size() == 1;
		const Result<Snapshot> snap = one ? decode(at.record.siblings[0]) : Result<Snapshot>(Snapshot{});
		if (snap.ok() && !snap.value().empty()){
			const auto *text = static_cast<const char *>(static_cast<const void *>(at.key.data()));
			out.emplace_back(std::string(text + prefix.size(), at.key.size() - prefix.size()),
			                 snap.value().size());
		}
	}
	return out;
}

Result<std::map<std::string, std::set<uint64_t>, std::less<>>> snapshot_versions(const FileServices &s,
                                                                                 LayerId layer){
	const Result<Scan> scan = s.control->scan({.prefix = text_bytes(prefix_of(layer))});
	if (!scan.ok() || !scan.value().complete){
		return Error{"the snapshots could not be listed: " +
		             (scan.ok() ? std::string("too few keepers answered") : scan.error().message)};
	}
	std::map<std::string, std::set<uint64_t>, std::less<>> out;
	for (const Scanned &at : scan.value().records){
		if (!at.record.complete){
			return Error{"a snapshot could not be read from a quorum"};
		}
		for (const Bytes &value : at.record.siblings){
			const Result<Snapshot> snap = decode(value);
			for (const auto &[path, version] : snap.ok() ? snap.value() : Snapshot{}){
				out[path].insert(version);
			}
		}
	}
	return out;
}

}  // namespace gfs
