// whole files over segments, manifests and the control plane (Architecture §10.1, §11)
#include <doctest/doctest.h>

#include <algorithm>
#include <chrono>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "chunking/gear/gear.hpp"
#include "cipher/plain/plain.hpp"
#include "codec/raw/raw.hpp"
#include "control/local_store/local_store.hpp"
#include "engine/standard/versions.hpp"
#include "fetch/static/static.hpp"
#include "identity/delegation_chain/delegation_chain.hpp"
#include "placement/gcrush/gcrush.hpp"
#include "placement/round_robin/round_robin.hpp"
#include "redundancy/replication/replication.hpp"
#include "routing/por/por.hpp"
#include "support/certificates.hpp"
#include "support/network.hpp"
#include "support/refusing.hpp"
#include "support/whole.hpp"
#include "write/chain/chain.hpp"

using gfs::test::text;

namespace{

constexpr gfs::LayerId LAYER{0};

using gfs::test::FlakyControl;

struct Files{
	explicit Files(uint32_t replicas, uint8_t peers = 3, uint64_t capacity = 512 * gfs::MiB)
		: net(peers, capacity),
		  redundancy(replicas),
		  written{.kind = gfs::RedundancyKind::replication,
	              .data_units = static_cast<uint8_t>(replicas),
	              .parity_units = 0} {}

	// every class writes `redundancy`'s spec, and only that spec reads back
	gfs::FileServices services(){
		const gfs::RedundancySpec spec = written;
		return {.io = {.chunker = &chunker,
		               .placement = placement_in_use,
		               .router = &router,
		               .redundancy = nullptr,
		               .codec = &codec,
		               .cipher = &cipher,
		               .transport = &net.client,
		               .writer = &writer,
		               .fetch = &fetch},
		        .redundancy = {.spec_for = [spec](gfs::StorageClass) { return spec; },
		                       .scheme_for =
		                           [this, spec](const gfs::RedundancySpec &s){
									   return s == spec ? &redundancy : nullptr;
								   }},
		        .control = control,
		        .author = signer(),
		        .identity = identity,
		        .critical_approvals = critical_approvals,
		        .clock = [this] { return ++now; }};
	}

	gfs::Result<gfs::Manifest> put(const std::string &path, const gfs::Bytes &data,
	                               gfs::StorageClass storage_class = gfs::StorageClass::archive){
		return gfs::put_file(services(), net.eligible,
		                     {.layer = LAYER,
		                      .path = path,
		                      .storage_class = storage_class,
		                      .size = data.size(),
		                      .read = gfs::test::bytes_source(data)});
	}

	gfs::test::Network net;
	gfs::GearChunker chunker;
	gfs::ChainWriter writer;
	gfs::StaticScheduler fetch;
	gfs::Gcrush placement;
	gfs::RoundRobin round_robin;
	const gfs::IPlacementStrategy *placement_in_use = &placement;
	gfs::Por router;
	gfs::ReplicationScheme redundancy;
	gfs::RedundancySpec written;
	gfs::RawCodec codec;
	gfs::PlainCipher cipher;
	FlakyControl own_control;
	FlakyControl *control = &own_control;  // another writer's view can be swapped in
	gfs::KeyPair author = gfs::test::keys(1);
	// keys(1) to keys(MAX_APPROVALS + 1) may write and approve, keys(100) may only write
	gfs::FlatAcl members{[]{
		std::vector<gfs::AclEntry> entries =
			gfs::test::signers(1, gfs::MAX_APPROVALS + 1, gfs::test::WRITE_AND_APPROVE);
		entries.push_back({.subject = gfs::test::keys(100).public_key,
		                   .layer = LAYER,
		                   .capabilities = static_cast<uint16_t>(gfs::Capability::write)});
		return entries;
	}()};
	uint32_t critical_approvals = 2;
	uint64_t now = 1000;

	const gfs::IIdentityBackend *identity = &members;
	gfs::Bytes proof;  // the author's chain, empty under FlatAcl

	[[nodiscard]] gfs::Signer signer() const { return {.key = &author, .proof = proof}; }
};

bool mentions(const gfs::Error &e, const std::string &s) { return e.message.find(s) != std::string::npos; }

}  // namespace

TEST_CASE("files: an empty, a small and a multi-segment file read back byte for byte"){
	Files f(1, 2, 3 * gfs::SEGMENT_SIZE);
	const gfs::Bytes empty;
	const gfs::Bytes small = gfs::test::pattern(1000);
	const gfs::Bytes big = gfs::test::pattern(gfs::SEGMENT_SIZE + 3);
	for (const auto &entry : {std::pair{"empty", &empty}, {"small", &small}, {"big", &big}}){
		const char *path = entry.first;
		const gfs::Bytes *data = entry.second;
		CAPTURE(path);
		const auto m = f.put(path, *data);
		REQUIRE(m.ok());
		CHECK(gfs::signed_by_author(m.value()));
		CHECK(m.value().segments.size() == (data->size() + gfs::SEGMENT_SIZE - 1) / gfs::SEGMENT_SIZE);
		const auto back = gfs::test::get_file(f.services(), {.layer = LAYER, .path = path});
		REQUIRE(back.ok());
		CHECK(back.value() == *data);
	}
}

TEST_CASE("files: versions count up, history keeps them all, a read takes the newest"){
	Files f(3);
	REQUIRE(f.put("notes.txt", text("one")).ok());
	REQUIRE(f.put("notes.txt", text("two")).ok());
	const auto three = f.put("notes.txt", text("three"));
	REQUIRE(three.ok());
	CHECK(three.value().version == 3);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "notes.txt"}).value() == text("three"));
	const auto history = gfs::file_history(f.services(), LAYER, "notes.txt");
	REQUIRE(history.ok());
	REQUIRE(history.value().size() == 3);
	for (uint64_t v = 0; v < 3; ++v){
		CHECK(history.value()[v].version == v + 1);
	}
}

TEST_CASE("files: a rename commits the same units under the new path and deletes the old one"){
	Files f(3);
	const auto written = f.put("draft", text("the same bytes"));
	REQUIRE(written.ok());
	const auto moved = gfs::rename_file(f.services(), LAYER, "draft", "final/report");
	REQUIRE(moved.ok());
	CHECK(moved.value().version == 1);
	// no byte moved: the new path names the units the old one named, on the same holders
	CHECK(moved.value().segments[0].unit_ids == written.value().segments[0].unit_ids);
	CHECK(moved.value().segments[0].holders == written.value().segments[0].holders);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "final/report"}).value() ==
	      text("the same bytes"));
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "draft"}).error(),
	               "deleted in version 2"));
	// over a file, a new version of it
	REQUIRE(f.put("other", text("else")).ok());
	CHECK(gfs::rename_file(f.services(), LAYER, "other", "final/report").value().version == 2);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "final/report"}).value() ==
	      text("else"));
	CHECK(mentions(gfs::rename_file(f.services(), LAYER, "never", "x").error(), "rename never: "));
	CHECK(mentions(gfs::rename_file(f.services(), LAYER, "final/report", "final/report").error(),
	               "is no path to rename it to"));
	CHECK(mentions(gfs::rename_file(f.services(), LAYER, "final/report", "a//b").error(),
	               "is no path to rename it to"));
}

TEST_CASE("files: a Critical file is not renamed, as deleting it needs approvers"){
	Files f(3);
	for (uint8_t i = 0; i < 3; ++i){
		f.net.eligible.peers[i].domains[0] = i;  // a region each, as Critical needs
	}
	REQUIRE(f.put("vault", text("key"), gfs::StorageClass::critical).ok());
	CHECK(mentions(gfs::rename_file(f.services(), LAYER, "vault", "elsewhere").error(),
	               "a Critical file is not renamed"));
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "vault"}).ok());
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "elsewhere"}).error(),
	               "no such file"));
}

TEST_CASE("files: a deletion is a tombstone version that a later put follows"){
	Files f(3);
	REQUIRE(f.put("draft", text("x")).ok());
	const auto removed = gfs::remove_file(f.services(), LAYER, "draft");
	REQUIRE(removed.ok());
	CHECK(removed.value().done);
	CHECK(removed.value().tombstone.kind == gfs::ManifestKind::tombstone);
	CHECK(removed.value().tombstone.retention_s > 0);
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "draft"}).error(),
	               "deleted in version 2"));
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "draft").error(), "no such file"));
	REQUIRE(f.put("draft", text("back")).ok());
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "draft"}).value() == text("back"));
	CHECK(gfs::file_history(f.services(), LAYER, "draft").value().size() == 3);
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "never").error(), "no such file"));
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "never"}).error(),
	               "no such file"));
}

TEST_CASE("files: a Critical file is deleted once enough distinct approvers signed"){
	Files f(3, 3);
	for (uint8_t i = 0; i < 3; ++i){
		f.net.eligible.peers[i].domains[0] = i;  // three regions, as Critical needs
	}
	REQUIRE(f.put("vault", text("key"), gfs::StorageClass::critical).ok());
	const auto first = gfs::remove_file(f.services(), LAYER, "vault");
	REQUIRE(first.ok());
	CHECK_FALSE(first.value().done);
	CHECK(first.value().approvals == 1);
	// the same approver again changes nothing, and the file stays readable meanwhile
	CHECK(gfs::remove_file(f.services(), LAYER, "vault").value().approvals == 1);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "vault"}).value() == text("key"));
	f.author = gfs::test::keys(2);
	const auto second = gfs::remove_file(f.services(), LAYER, "vault");
	REQUIRE(second.ok());
	CHECK(second.value().done);
	CHECK(second.value().approvals == 2);
	CHECK(gfs::check_approvals(second.value().tombstone, 2, [](const gfs::Approval &){
			  return gfs::Result<void>{};
		  }).ok());
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "vault"}).error(),
	               "deleted in version 2"));
	REQUIRE(gfs::restore_file(f.services(), LAYER, "vault").ok());
}

TEST_CASE("files: a head read from fewer than a quorum is shown but never written from"){
	Files f(3);
	REQUIRE(f.put("doc", text("v1")).ok());
	f.control->only = "head/";
	f.control->incomplete = true;
	const auto read = gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"},
	                                      [](gfs::ByteView) { return gfs::Result<void>{}; });
	REQUIRE(read.ok());
	CHECK_FALSE(read.value().complete);
	CHECK(mentions(f.put("doc", text("v2")).error(), "quorum of its keepers"));
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "doc").error(), "quorum of its keepers"));
	f.control->incomplete = false;
	REQUIRE(gfs::remove_file(f.services(), LAYER, "doc").ok());
	f.control->incomplete = true;
	CHECK(mentions(gfs::restore_file(f.services(), LAYER, "doc").error(), "quorum of its keepers"));
	f.control->incomplete = false;
	// the two record reads behind a plain deletion pass their failures on
	f.control->only = "version/";
	f.control->fail_get = true;
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).error(),
	               "flaky control: get"));
	f.control->spared = 1;
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).error(),
	               "flaky control: get"));
	f.control->fail_get = false;
	// the history of a restore cannot be listed
	f.control->fail_scan = true;
	CHECK(mentions(gfs::restore_file(f.services(), LAYER, "doc").error(), "flaky control: scan"));
	f.control->fail_scan = false;
	REQUIRE(gfs::restore_file(f.services(), LAYER, "doc").ok());
}

TEST_CASE("files: past its retention, a deletion restores no Critical version a Critical one ended"){
	Files f(3, 3);
	for (uint8_t i = 0; i < 3; ++i){
		f.net.eligible.peers[i].domains[0] = i;
	}
	REQUIRE(f.put("vault", text("key"), gfs::StorageClass::critical).ok());
	REQUIRE(gfs::remove_file(f.services(), LAYER, "vault").ok());
	f.author = gfs::test::keys(2);
	REQUIRE(gfs::remove_file(f.services(), LAYER, "vault").value().done);
	REQUIRE(f.put("vault", text("plain"), gfs::StorageClass::archive).ok());
	REQUIRE(gfs::remove_file(f.services(), LAYER, "vault").ok());
	f.now += static_cast<uint64_t>(
		std::chrono::duration_cast<std::chrono::microseconds>(gfs::TOMBSTONE_RETENTION_ARCHIVE).count());
	CHECK(mentions(gfs::restore_file(f.services(), LAYER, "vault").error(), "retention ended"));
}

TEST_CASE("files: a Critical deletion ignores stale pending records and passes on failures"){
	Files f(3, 3);
	for (uint8_t i = 0; i < 3; ++i){
		f.net.eligible.peers[i].domains[0] = i;
	}
	const gfs::Manifest kept = f.put("vault", text("key"), gfs::StorageClass::critical).value();
	// a pending record holding a file version, a tombstone of another version, and an approved
	// tombstone of this version that is not Critical: none counts
	gfs::Manifest stale = kept;
	stale.kind = gfs::ManifestKind::tombstone;
	stale.version = 7;
	gfs::sign_manifest(stale, f.signer());
	gfs::Manifest mislabelled = stale;
	mislabelled.version = 2;
	mislabelled.storage_class = gfs::StorageClass::archive;
	mislabelled.segments.clear();
	mislabelled.retention_s = std::chrono::seconds(gfs::TOMBSTONE_RETENTION_ARCHIVE).count();
	gfs::sign_manifest(mislabelled, f.signer());
	const gfs::KeyPair second = gfs::test::keys(2);
	REQUIRE(gfs::approve(mislabelled, {.key = &second, .proof = {}}, f.now).ok());
	for (const gfs::Manifest &m : {kept, stale, mislabelled}){
		REQUIRE(f.control->put(text("pending/0/vault"), gfs::encode_manifest(m), {}).ok());
	}
	f.control->only = "pending/";
	f.control->fail_get = true;
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "vault").error(), "control: get"));
	f.control->fail_get = false;
	f.control->fail_put = true;
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "vault").error(), "control: put"));
	f.control->fail_put = false;
	REQUIRE(gfs::remove_file(f.services(), LAYER, "vault").value().approvals == 1);
	// enough approvals, but the tombstone cannot be stored: the file stays
	f.author = gfs::test::keys(2);
	f.control->only = "version/";
	f.control->fail_put = true;
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "vault").error(), "control: put"));
	f.control->fail_put = false;
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "vault"}).value() == text("key"));
	// a pending deletion that cannot carry another approval
	f.critical_approvals = gfs::MAX_APPROVALS + 1;
	for (uint8_t i = 2; i <= gfs::MAX_APPROVALS; ++i){
		f.author = gfs::test::keys(i);
		REQUIRE(gfs::remove_file(f.services(), LAYER, "vault").ok());
	}
	f.author = gfs::test::keys(gfs::MAX_APPROVALS + 1);
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "vault").error(), "already carries"));
}

TEST_CASE("files: a path is parts between single slashes, and a put of anything else is refused"){
	Files f(3);
	for (const char *path :
	     {"", "/lead", "trail/", "a//b", "a/./b", "../x", ".", "a/..", "line\nbreak", "tab\there"}){
		CAPTURE(path);
		const auto put = f.put(path, text("x"));
		REQUIRE_FALSE(put.ok());
		CHECK(mentions(put.error(), "a path is parts between single slashes"));
	}
	for (const char *path : {"a", "b/c", "with space/and.dots", "..hidden/...", "caf\xc3\xa9/\xe4\xbd\x9c"}){
		CAPTURE(path);
		CHECK(f.put(path, text("x")).ok());
	}
	CHECK(gfs::list_files(f.services(), LAYER, "").value().files.size() == 5);
}

TEST_CASE("files: a restore brings back nothing whose units a purge already freed"){
	Files f(3);
	const gfs::Manifest m = f.put("doc", text("v1")).value();
	REQUIRE(gfs::remove_file(f.services(), LAYER, "doc").ok());
	// two of three holders freed their unit, as keepers whose clocks ran ahead of this client's
	// would: one copy restores a replicated file
	const gfs::UnitRef unit{.layer = LAYER, .id = m.segments[0].unit_ids[0]};
	REQUIRE(f.net.peers[0].storage->remove(unit, UINT64_MAX).ok());
	REQUIRE(f.net.peers[1].storage->remove(unit, UINT64_MAX).ok());
	CHECK(gfs::restore_file(f.services(), LAYER, "doc").ok());
	REQUIRE(gfs::remove_file(f.services(), LAYER, "doc").ok());
	// the last one too: the restore says so, and commits nothing
	REQUIRE(f.net.peers[2].storage->remove(unit, UINT64_MAX).ok());
	const auto restored = gfs::restore_file(f.services(), LAYER, "doc");
	REQUIRE_FALSE(restored.ok());
	CHECK(mentions(restored.error(), "are gone or out of reach: 0 of the 3 holders of a segment still"));
	CHECK(gfs::file_history(f.services(), LAYER, "doc").value().size() == 4);
}

TEST_CASE("files: a version a reader names is read after the path is written over or deleted"){
	Files f(3);
	REQUIRE(f.put("doc", text("first")).ok());
	REQUIRE(f.put("doc", text("second")).ok());
	const auto read = [&f](uint64_t version){
		return gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc", .version = version});
	};
	CHECK(read(1).value() == text("first"));
	CHECK(read(0).value() == text("second"));
	REQUIRE(gfs::remove_file(f.services(), LAYER, "doc").ok());
	CHECK(read(2).value() == text("second"));
	CHECK_FALSE(read(0).ok());
	CHECK(mentions(read(3).error(), "no file is its version 3"));  // the deletion
	CHECK(mentions(read(9).error(), "no file is its version 9"));
	f.control->fail_get = true;
	CHECK(mentions(read(1).error(), "flaky control: get"));
}

TEST_CASE("files: a path is a file or a folder, never both"){
	Files f(3);
	const auto put = [&f](const std::string &path) { return f.put(path, text(path)); };
	REQUIRE(put("a.txt").ok());
	REQUIRE(put("docs/deep/b.txt").ok());
	CHECK(mentions(put("a.txt/child").error(), "'a.txt' is a file, not a folder"));
	CHECK(mentions(put("docs/deep/b.txt/x/y").error(), "'docs/deep/b.txt' is a file"));
	CHECK(mentions(put("docs").error(), "it is a folder"));
	CHECK(mentions(put("docs/deep").error(), "it is a folder"));
	CHECK(put("a.txt").value().version == 2);  // a file is written over as before
	CHECK(put("docs/deeper").ok());            // a name that only starts like a folder's
	CHECK(mentions(gfs::rename_file(f.services(), LAYER, "a.txt", "docs").error(), "it is a folder"));
	CHECK(mentions(gfs::rename_file(f.services(), LAYER, "a.txt", "docs/deeper/c").error(), "is a file"));
	// a deleted file's name is free for a folder, and then no longer for the file
	REQUIRE(gfs::remove_file(f.services(), LAYER, "a.txt").ok());
	REQUIRE(put("a.txt/child").ok());
	CHECK(mentions(gfs::restore_file(f.services(), LAYER, "a.txt").error(), "it is a folder"));
	// what lies above or under cannot be read: no put
	f.control->fail_scan = true;
	CHECK(mentions(put("new").error(), "flaky control: scan"));
	f.control->fail_scan = false;
	f.control->only = "head/0/docs";
	f.control->fail_get = true;
	CHECK(mentions(put("docs/deep/c.txt").error(), "flaky control: get"));
	// its own head read, then the head of the folder above it fails
	f.control->spared = 1;
	CHECK(mentions(put("docs/deep/d.txt").error(), "flaky control: get"));
	f.control->fail_get = false;
	// a listing whose record of the version under a deletion cannot be read says so
	REQUIRE(gfs::remove_file(f.services(), LAYER, "docs/deeper").ok());
	f.control->only = "version/";
	f.control->fail_get = true;
	CHECK(mentions(gfs::list_files(f.services(), LAYER, "docs/").error(), "flaky control: get"));
}

TEST_CASE("files: a restore needs an earlier version, and passes on control-plane failures"){
	Files f(3);
	REQUIRE(f.put("doc", text("v1")).ok());
	REQUIRE(gfs::remove_file(f.services(), LAYER, "doc").ok());
	f.control->fail_get = true;
	CHECK(mentions(gfs::restore_file(f.services(), LAYER, "doc").error(), "control: get"));
	f.control->fail_get = false;
	f.control->only = "version/";
	f.control->fail_scan = true;
	CHECK(mentions(gfs::restore_file(f.services(), LAYER, "doc").error(), "control: scan"));
	f.control->fail_scan = false;
	// a tombstone with no history behind it
	gfs::Manifest ghost;
	ghost.kind = gfs::ManifestKind::tombstone;
	ghost.path = "ghost";
	ghost.version = 2;
	ghost.retention_s = std::chrono::seconds(gfs::TOMBSTONE_RETENTION_ARCHIVE).count();
	ghost.timestamp_us = f.now;
	gfs::sign_manifest(ghost, f.signer());
	REQUIRE(f.control->put(text("head/0/ghost"), gfs::encode_manifest(ghost), {}).ok());
	// version 1 has no record, so nothing above it is part of the history; listed from too few
	// keepers, the history may miss versions, so a restore waits
	CHECK(
		mentions(gfs::restore_file(f.services(), LAYER, "ghost").error(), "no version before the deletion"));
	f.control->incomplete = true;
	CHECK(mentions(gfs::restore_file(f.services(), LAYER, "ghost").error(), "too few keepers"));
	f.control->incomplete = false;
	ghost.path = "first";
	ghost.version = 1;
	gfs::sign_manifest(ghost, f.signer());
	REQUIRE(f.control->put(text("head/0/first"), gfs::encode_manifest(ghost), {}).ok());
	CHECK(
		mentions(gfs::restore_file(f.services(), LAYER, "first").error(), "no version before the deletion"));
	// a plain deletion whose tombstone cannot be stored leaves the file as it was
	REQUIRE(gfs::restore_file(f.services(), LAYER, "doc").ok());
	f.control->fail_put = true;
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "doc").error(), "control: put"));
	f.control->fail_put = false;
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).value() == text("v1"));
	// a successor of a path that has no version, or whose head cannot be read
	ghost.path = "never";
	CHECK(mentions(gfs::commit_successor(f.services(), LAYER, ghost, ghost).error(), "no longer current"));
	f.control->only = "head/";
	f.control->fail_get = true;
	CHECK(mentions(gfs::commit_successor(f.services(), LAYER, ghost, ghost).error(), "control: get"));
}

TEST_CASE("files: siblings from writers that did not see each other; the newest is read"){
	Files f(3);
	REQUIRE(f.put("shared", text("base")).ok());
	const auto mine = f.put("shared", text("mine"));
	REQUIRE(mine.ok());
	// another writer, who only saw "base", commits version 2 as well
	gfs::Manifest theirs = mine.value();
	theirs.timestamp_us += 1000;
	const gfs::KeyPair other = gfs::test::keys(2);
	gfs::sign_manifest(theirs, {.key = &other, .proof = {}});
	REQUIRE(f.control->put(text("head/0/shared"), gfs::encode_manifest(theirs), {}).ok());
	const auto listed = gfs::list_files(f.services(), LAYER, "shared");
	REQUIRE(listed.ok());
	REQUIRE(listed.value().files.size() == 1);
	CHECK(listed.value().files[0].versions == 2);
	// a read says the path is in conflict, and gives the newest
	const auto read = gfs::test::get_file(f.services(), {.layer = LAYER, .path = "shared"},
	                                      [](gfs::ByteView) { return gfs::Result<void>{}; });
	CHECK(read.value().versions == 2);
	const auto next = f.put("shared", text("merged"));
	REQUIRE(next.ok());
	CHECK(next.value().version == 3);
	CHECK(gfs::list_files(f.services(), LAYER, "shared").value().files[0].versions == 1);
}

TEST_CASE("files: listing by prefix, and paths that look like another path's history"){
	Files f(3);
	for (const char *path : {"photos/a.jpg", "photos/b.jpg", "docs/c.txt", "a", "a#00000000000000000001"}){
		REQUIRE(f.put(path, text(path)).ok());
	}
	const auto photos = gfs::list_files(f.services(), LAYER, "photos/");
	REQUIRE(photos.ok());
	REQUIRE(photos.value().files.size() == 2);
	CHECK(photos.value().files[0].current.path == "photos/a.jpg");
	CHECK(photos.value().files[0].versions == 1);
	CHECK(gfs::list_files(f.services(), LAYER, "").value().files.size() == 5);
	CHECK(gfs::file_history(f.services(), LAYER, "a").value().size() == 1);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "a#00000000000000000001"}).value() ==
	      text("a#00000000000000000001"));
}

TEST_CASE("files: a failed write leaves the previous version current"){
	Files f(3, 3, 2000);
	REQUIRE(f.put("log", gfs::test::pattern(1000)).ok());
	const auto too_big = f.put("log", gfs::test::pattern(1500));
	REQUIRE_FALSE(too_big.ok());
	CHECK(mentions(too_big.error(), "put log"));
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "log"}).value() ==
	      gfs::test::pattern(1000));
	CHECK(gfs::file_history(f.services(), LAYER, "log").value().size() == 1);
	const std::string long_path(gfs::MAX_PATH_BYTES + 1, 'p');
	CHECK(mentions(f.put(long_path, text("x")).error(), "longer than"));
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = long_path}).error(),
	               "longer than"));
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, long_path).error(), "longer than"));
	CHECK(mentions(gfs::file_history(f.services(), LAYER, long_path).error(), "longer than"));
	CHECK(mentions(gfs::list_files(f.services(), LAYER, long_path).error(), "longer than"));
}

TEST_CASE("files: records that do not decode or are unsigned are dropped and counted"){
	Files f(3);
	REQUIRE(f.control->put(text("head/0/bad"), text("not a manifest"), {}).ok());
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "bad"}).error(),
	               "1 current records, none"));
	CHECK(gfs::list_files(f.services(), LAYER, "").value().files.empty());
	REQUIRE(f.control->put(text("version/0/3:bad#1"), text("junk"), {}).ok());
	CHECK(gfs::file_history(f.services(), LAYER, "bad").value().empty());
	// a put replaces what it read, untrusted records included
	REQUIRE(f.put("bad", text("x")).ok());
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "bad"}).value() == text("x"));
	// a sibling whose signature does not match its content is dropped next to a valid one
	gfs::Manifest forged = f.put("doc", text("real")).value();
	forged.version = 7;  // after signing, so the signature no longer matches
	REQUIRE(f.control->put(text("head/0/doc"), gfs::encode_manifest(forged), {}).ok());
	const auto listed = gfs::list_files(f.services(), LAYER, "doc");
	REQUIRE(listed.value().files.size() == 1);
	CHECK(listed.value().files[0].versions == 1);
	CHECK(listed.value().files[0].untrusted == 1);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).value() == text("real"));
	// the next version is right above the newest trusted one: an untrusted record makes no gap
	CHECK(f.put("doc", text("next")).value().version == 2);
	// a key under head/ no path could have is skipped by a listing, not an error
	const std::string long_key = "head/0/" + std::string(gfs::MAX_PATH_BYTES + 1, 'p');
	REQUIRE(f.control->put(text(long_key), text("x"), {}).ok());
	CHECK(gfs::list_files(f.services(), LAYER, "").ok());
}

TEST_CASE("files: a Critical write is refused unless its units span distinct regions"){
	Files f(3);                           // every peer in region 0
	f.placement_in_use = &f.round_robin;  // a placement that ignores regions
	CHECK(mentions(f.put("vault", text("key"), gfs::StorageClass::critical).error(), "distinct regions"));
	CHECK(f.put("doc", text("fine"), gfs::StorageClass::archive).ok());
}

TEST_CASE("files: a Critical write whose spare repeats a region is refused after the spare"){
	// regions 0, 1, 2, 0, and the region 2 peer is full
	// where its unit goes to the spare, the units end in two regions only: refused, though some were sent
	constexpr uint64_t CAPACITY = gfs::MiB;
	Files f(3, 4, CAPACITY);
	f.placement_in_use = &f.round_robin;
	for (uint8_t i = 0; i < 4; ++i){
		f.net.eligible.peers[i].domains[0] = i % 3;
	}
	const gfs::Bytes fill = gfs::test::pattern(CAPACITY, 9);
	REQUIRE(f.net.peers[2].storage->put({.layer = LAYER, .id = gfs::unit_id(fill)}, fill).ok());
	bool after_sending = false;
	for (int i = 0; i < 20 && !after_sending; ++i){
		const auto put = f.put("vault" + std::to_string(i), text("key"), gfs::StorageClass::critical);
		REQUIRE_FALSE(put.ok());
		CHECK(mentions(put.error(), "distinct regions"));
		after_sending = f.net.peers[0].storage->free_bytes() < CAPACITY ||
		                f.net.peers[1].storage->free_bytes() < CAPACITY;
	}
	CHECK(after_sending);
}

TEST_CASE("files: the last version number is refused, and so is a file too large to record"){
	Files f(3);
	gfs::Manifest last = f.put("doc", text("x")).value();
	last.version = UINT64_MAX - 1;
	gfs::sign_manifest(last, f.signer());
	const gfs::Bytes context = f.control->get(text("head/0/doc")).value().context;
	REQUIRE(f.control->put(text("head/0/doc"), gfs::encode_manifest(last), context).ok());
	CHECK(mentions(f.put("doc", text("y")).error(), "no version numbers left"));
	const auto huge = gfs::put_file(
		f.services(), f.net.eligible,
		{.layer = LAYER,
	     .path = "huge",
	     .storage_class = gfs::StorageClass::archive,
	     .size = (uint64_t{gfs::MAX_SEGMENTS} * gfs::SEGMENT_SIZE) + 1,
	     .read = [](uint64_t, std::span<std::byte>) -> gfs::Result<void> { return gfs::Error{"read"}; }});
	CHECK(mentions(huge.error(), "larger than"));
	// 40,000 segments fit MAX_SEGMENTS, but their manifest at 3 replicas would not fit one record:
	// refused before a byte is read
	bool read = false;
	const auto too_many = gfs::put_file(f.services(), f.net.eligible,
	                                    {.layer = LAYER,
	                                     .path = "big",
	                                     .storage_class = gfs::StorageClass::archive,
	                                     .size = uint64_t{40'000} * gfs::SEGMENT_SIZE,
	                                     .read = [&](uint64_t, std::span<std::byte>) -> gfs::Result<void>{
											 read = true;
											 return gfs::Error{"read"};
										 }});
	CHECK(mentions(too_many.error(), "would not fit one record"));
	CHECK_FALSE(read);
}

TEST_CASE("files: a version counts only from a writer, a Critical deletion only once approved"){
	Files f(3, 3);
	for (uint8_t i = 0; i < 3; ++i){
		f.net.eligible.peers[i].domains[0] = i;
	}
	const gfs::Manifest kept = f.put("vault", text("key"), gfs::StorageClass::critical).value();
	// a sibling by a key the guild never granted WRITE is dropped and counted
	gfs::Manifest stranger = kept;
	stranger.version = 2;
	const gfs::KeyPair outsider = gfs::test::keys(101);
	gfs::sign_manifest(stranger, {.key = &outsider, .proof = {}});
	REQUIRE(f.control->put(text("head/0/vault"), gfs::encode_manifest(stranger), {}).ok());
	CHECK(gfs::list_files(f.services(), LAYER, "vault").value().files[0].untrusted == 1);
	// a writer who is no approver cannot start a Critical deletion
	f.author = gfs::test::keys(100);
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "vault").error(), "only an approver"));
	// a tombstone put straight into the head counts only with enough entitled approvers
	f.author = gfs::test::keys(1);
	gfs::Manifest tombstone;
	tombstone.kind = gfs::ManifestKind::tombstone;
	tombstone.path = "vault";
	tombstone.version = 3;
	tombstone.storage_class = gfs::StorageClass::critical;
	tombstone.retention_s = std::chrono::seconds(gfs::TOMBSTONE_RETENTION_CRITICAL).count();
	tombstone.timestamp_us = f.now;
	gfs::sign_manifest(tombstone, f.signer());
	const auto approve_as = [&](uint8_t who){
		const gfs::KeyPair key = gfs::test::keys(who);
		REQUIRE(gfs::approve(tombstone, {.key = &key, .proof = {}}, f.now).ok());
	};
	const auto store = [&]{
		const gfs::Bytes context = f.control->get(text("head/0/vault")).value().context;
		REQUIRE(f.control->put(text("head/0/vault"), gfs::encode_manifest(tombstone), context).ok());
	};
	approve_as(1);
	approve_as(100);  // a writer, not an approver: does not count
	store();
	// untrusted, so the head falls back to the newest trusted version in the history
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "vault"}).value() == text("key"));
	// a tombstone whose retention is not its class's does not count either
	gfs::Manifest short_lived = tombstone;
	short_lived.retention_s = 1;
	gfs::sign_manifest(short_lived, f.signer());
	const gfs::Bytes before = f.control->get(text("head/0/vault")).value().context;
	REQUIRE(f.control->put(text("head/0/vault"), gfs::encode_manifest(short_lived), before).ok());
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "vault"}).value() == text("key"));
	// nor does a manifest of another layer, though stored under this one
	gfs::Manifest elsewhere = kept;
	elsewhere.layer = gfs::LayerId{1};
	elsewhere.version = 4;
	gfs::sign_manifest(elsewhere, f.signer());
	const gfs::Bytes now_context = f.control->get(text("head/0/vault")).value().context;
	REQUIRE(f.control->put(text("head/0/vault"), gfs::encode_manifest(elsewhere), now_context).ok());
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "vault"}).value() == text("key"));
	approve_as(2);
	store();
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "vault"}).error(),
	               "deleted in version 3"));
}

TEST_CASE("files: a version a keeper signed never counts, whatever it holds"){
	Files f(3, 3);
	const gfs::Manifest one = f.put("doc", text("mine")).value();
	// keys(200) holds KEEPER alone, as a keeper the guild names does: a repair writes no version
	std::vector<gfs::AclEntry> entries =
		gfs::test::signers(1, gfs::MAX_APPROVALS + 1, gfs::test::WRITE_AND_APPROVE);
	entries.push_back({.subject = gfs::test::keys(200).public_key,
	                   .layer = LAYER,
	                   .capabilities = static_cast<uint16_t>(gfs::Capability::keeper)});
	const gfs::FlatAcl with_keeper(std::move(entries));
	f.identity = &with_keeper;
	f.author = gfs::test::keys(200);
	// the same units in another holder order, as a repair's version was: not a version any more
	gfs::Manifest moved = one;
	std::ranges::reverse(moved.segments[0].holders);
	CHECK(gfs::commit_successor(f.services(), LAYER, one, moved).ok());
	CHECK(gfs::file_history(f.services(), LAYER, "doc").value().size() == 1);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).value() == text("mine"));
	CHECK(gfs::list_files(f.services(), LAYER, "doc").value().files[0].current.version == 1);
	// nor a path of its own
	gfs::Manifest lone = one;
	lone.path = "lone";
	gfs::sign_manifest(lone, f.signer());
	REQUIRE(f.control->put(text("head/0/lone"), gfs::encode_manifest(lone), {}).ok());
	CHECK_FALSE(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "lone"}).ok());
}

TEST_CASE("files: a version past a gap is no part of the history, and costs a purge nothing"){
	Files f(3);
	const gfs::Manifest one = f.put("doc", text("v1")).value();
	const auto version_record = [](uint64_t v){
		const std::string digits = std::to_string(v);
		return text("version/0/3:doc#" + std::string(20 - digits.size(), '0') + digits);
	};
	// a writer numbers a version 2^40, stored under its own key and as the head
	gfs::Manifest far = one;
	far.version = uint64_t{1} << 40U;
	gfs::sign_manifest(far, f.signer());
	REQUIRE(f.control->put(version_record(far.version), gfs::encode_manifest(far), {}).ok());
	const gfs::Bytes head = f.control->get(text("head/0/doc")).value().context;
	REQUIRE(f.control->put(text("head/0/doc"), gfs::encode_manifest(far), head).ok());
	const auto whole = gfs::file_history(f.services(), LAYER, far.path, true);
	REQUIRE(whole.ok());
	REQUIRE(whole.value().size() == 1);
	CHECK(whole.value()[0].version == 1);
	// an untrusted version in the head, however high, makes no gap in the next one
	gfs::Manifest stranger = one;
	stranger.path = "notes";
	stranger.version = 1000;
	const gfs::KeyPair outsider = gfs::test::keys(101);
	gfs::sign_manifest(stranger, {.key = &outsider, .proof = {}});
	REQUIRE(f.control->put(text("head/0/notes"), gfs::encode_manifest(stranger), {}).ok());
	CHECK(f.put("notes", text("n1")).value().version == 1);
	// listed from too few keepers, a history is not whole
	f.control->only = "version/";
	f.control->incomplete = true;
	CHECK(mentions(gfs::file_history(f.services(), LAYER, one.path, true).error(), "too few keepers"));
}

TEST_CASE("files: a chain is judged when it signed, and a revoked author's versions are dropped"){
	Files f(3);
	const gfs::KeyPair root = gfs::test::keys(200);
	gfs::RevocationSet revocations;
	uint64_t now = gfs::test::NOW;
	const gfs::DelegationChain chains(gfs::test::roots(root.public_key), revocations, [&now] { return now; });
	f.identity = &chains;
	const gfs::Certificate leaf = gfs::test::delegate(
		root, gfs::test::certificate_for(f.author.public_key, root.public_key,
	                                     {{.layer = LAYER, .capabilities = gfs::test::WRITE}}, 7));
	f.proof = gfs::encode_chain(std::vector{leaf, gfs::test::root_certificate(root, {LAYER})});
	REQUIRE(f.put("doc", text("v1")).ok());
	// long after its certificates expired, the version they signed is still trusted
	now = gfs::test::VALID_UNTIL + 1;
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).value() == text("v1"));
	// a version signed after they expired is not: the read falls back to the history
	f.now = gfs::test::VALID_UNTIL + 1;
	REQUIRE(f.put("doc", text("v2")).ok());
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).value() == text("v1"));
	CHECK(gfs::list_files(f.services(), LAYER, "doc").value().files[0].fell_back);
	// revoked from after it signed, the author's version stays: a revocation loses no file
	REQUIRE(revocations.add(gfs::revoke(root, 7, f.now)).ok());
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).value() == text("v1"));
	// revoked from the start, as a key never to be trusted, its versions are not trusted at all
	REQUIRE(revocations.add(gfs::revoke(root, 7)).ok());
	CHECK(
		mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).error(), "none decodes"));
}

TEST_CASE("files: a deletion's retention runs from its last valid approval and never wraps"){
	Files f(3);
	gfs::Manifest t;
	t.kind = gfs::ManifestKind::tombstone;
	t.storage_class = gfs::StorageClass::critical;
	t.retention_s = 10;
	t.timestamp_us = 100;
	CHECK(gfs::retention_end_us(f.services(), LAYER, t) == 100 + 10'000'000);
	const gfs::KeyPair approver = gfs::test::keys(2);
	REQUIRE(gfs::approve(t, {.key = &approver, .proof = {}}, 500).ok());
	CHECK(gfs::retention_end_us(f.services(), LAYER, t) == 500 + 10'000'000);
	// an approval nobody signed, added by whoever relayed the tombstone, does not count
	t.approvals.push_back({.approver = gfs::test::keys(3).public_key,
	                       .timestamp_us = UINT64_MAX,
	                       .proof = {},
	                       .signature = {}});
	CHECK(gfs::retention_end_us(f.services(), LAYER, t) == 500 + 10'000'000);
	// a deletion that is not Critical takes no approvals into account
	t.storage_class = gfs::StorageClass::archive;
	CHECK(gfs::retention_end_us(f.services(), LAYER, t) == 100 + 10'000'000);
	t.timestamp_us = UINT64_MAX - 5;
	CHECK(gfs::retention_end_us(f.services(), LAYER, t) == UINT64_MAX);
}

TEST_CASE("files: files of the same bytes share their units, stored once"){
	Files f(3);
	const gfs::Bytes data = gfs::test::pattern(5000, 3);
	REQUIRE(f.put("a", data).ok());
	const uint64_t free_after_one = f.net.peers[0].storage->free_bytes();
	const auto b = f.put("b", data);
	REQUIRE(b.ok());
	CHECK(f.net.peers[0].storage->free_bytes() == free_after_one);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "b"}).value() == data);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "b", .offset = 4990}).value() ==
	      gfs::Bytes(data.end() - 10, data.end()));
}

TEST_CASE("files: a put reads and a get writes one segment at a time; their errors stop them"){
	Files f(1, 2, 3 * gfs::SEGMENT_SIZE);
	const gfs::Bytes big = gfs::test::pattern(gfs::SEGMENT_SIZE + 10);
	std::vector<uint64_t> asked;
	const auto source = [&](uint64_t offset, std::span<std::byte> into){
		asked.push_back(into.size());
		return gfs::test::bytes_source(big)(offset, into);
	};
	REQUIRE(gfs::put_file(f.services(), f.net.eligible,
	                      {.layer = LAYER, .path = "big", .size = big.size(), .read = source})
	            .ok());
	CHECK(asked == std::vector<uint64_t>{gfs::SEGMENT_SIZE, 10});
	std::vector<size_t> written;
	const auto m =
		gfs::test::get_file(f.services(), {.layer = LAYER, .path = "big"}, [&](gfs::ByteView segment){
			written.push_back(segment.size());
			return gfs::Result<void>{};
		});
	REQUIRE(m.ok());
	CHECK(m.value().manifest.segments.size() == 2);
	CHECK(written == std::vector<size_t>{gfs::SEGMENT_SIZE, 10});
	// a range across the boundary reads a little of each segment
	const gfs::Bytes across =
		gfs::test::get_file(f.services(),
	                        {.layer = LAYER, .path = "big", .offset = gfs::SEGMENT_SIZE - 3, .size = 8})
			.value();
	CHECK(across == gfs::Bytes(big.end() - 13, big.end() - 5));
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "big", .offset = big.size()})
	          .value()
	          .empty());

	const auto failing = [](uint64_t, std::span<std::byte>){
		return gfs::Result<void>(gfs::Error{"disk unplugged"});
	};
	CHECK(mentions(
		gfs::put_file(f.services(), f.net.eligible, {.layer = LAYER, .path = "x", .size = 5, .read = failing})
			.error(),
		"put x: disk unplugged"));
	// the next segment is read while the first is stored, and its error still stops the put
	const auto second_fails = [&](uint64_t offset, std::span<std::byte> into){
		return offset < gfs::SEGMENT_SIZE ? gfs::test::bytes_source(big)(offset, into)
		                                  : gfs::Result<void>(gfs::Error{"second lost"});
	};
	CHECK(mentions(gfs::put_file(f.services(), f.net.eligible,
	                             {.layer = LAYER, .path = "y", .size = big.size(), .read = second_fails})
	                   .error(),
	               "put y: second lost"));
	const auto full_disk = [](gfs::ByteView) { return gfs::Result<void>(gfs::Error{"no space"}); };
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "big"}, full_disk).error(),
	               "get big: no space"));
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "x"}).error().message ==
	      "get x: no such file");
}

TEST_CASE("files: a signed manifest replayed under another path or version is dropped"){
	Files f(3);
	const gfs::Manifest b = f.put("b", text("bee")).value();
	REQUIRE(f.put("a", text("ay")).ok());
	const auto head_a = f.control->get(text("head/0/a")).value();
	REQUIRE(f.control->put(text("head/0/a"), gfs::encode_manifest(b), {}).ok());
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "a"}).value() == text("ay"));
	CHECK(gfs::list_files(f.services(), LAYER, "a").value().files[0].untrusted == 1);
	REQUIRE(f.put("a", text("ay2")).ok());
	// version 1 of "a" replayed as its version 9: history keeps only records under their own key
	const gfs::Manifest a1 = gfs::file_history(f.services(), LAYER, "a").value()[0];
	REQUIRE(f.control->put(text("version/0/1:a#00000000000000000009"), gfs::encode_manifest(a1), {}).ok());
	CHECK(gfs::file_history(f.services(), LAYER, "a").value().size() == 2);
	CHECK(head_a.siblings.size() == 1);
}

TEST_CASE("files: two writers of the same version each keep their own bytes"){
	Files f(3);
	const auto mine = f.put("same", text("mine"));
	REQUIRE(mine.ok());
	// a writer whose records never saw ours writes version 1 of the same path to the same peers
	FlakyControl elsewhere;
	f.control = &elsewhere;
	const auto theirs = f.put("same", text("theirs, and longer"));
	REQUIRE(theirs.ok());
	CHECK(theirs.value().version == mine.value().version);
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "same"}).value() ==
	      text("theirs, and longer"));
	f.control = &f.own_control;
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "same"}).value() == text("mine"));
}

TEST_CASE("files: a read uses the scheme and codec its manifest names, or says why it cannot"){
	Files f(3);
	REQUIRE(f.put("doc", text("v1")).ok());
	Files narrower(2);
	narrower.control = f.control;
	CHECK(mentions(gfs::test::get_file(narrower.services(), {.layer = LAYER, .path = "doc"}).error(),
	               "no redundancy scheme for 3 units"));
	gfs::Manifest other_codec = gfs::list_files(f.services(), LAYER, "doc").value().files[0].current;
	other_codec.codec_id = 9;
	other_codec.version = 2;
	gfs::sign_manifest(other_codec, f.signer());
	const auto head = f.control->get(text("head/0/doc")).value();
	REQUIRE(f.control->put(text("head/0/doc"), gfs::encode_manifest(other_codec), head.context).ok());
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).error(), "codec 9"));
}

TEST_CASE("files: every control-plane failure is passed on, naming the operation"){
	Files f(3);
	REQUIRE(f.put("doc", text("v1")).ok());
	f.control->fail_get = true;
	CHECK(mentions(f.put("doc", text("v2")).error(), "flaky control: get"));
	CHECK(mentions(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).error(),
	               "get doc: flaky control: get"));
	CHECK(mentions(gfs::list_files(f.services(), LAYER, "").error(), "flaky control: get"));
	CHECK(mentions(gfs::remove_file(f.services(), LAYER, "doc").error(), "flaky control: get"));
	CHECK(mentions(gfs::file_history(f.services(), LAYER, "doc").error(), "flaky control: get"));
	f.control->fail_get = false;
	f.control->fail_put = true;
	CHECK(mentions(f.put("doc", text("v2")).error(), "flaky control: put"));
	f.control->fail_put = false;
	f.control->fail_scan = true;
	CHECK(mentions(gfs::file_history(f.services(), LAYER, "doc").error(), "flaky control: scan"));
	CHECK(mentions(gfs::list_files(f.services(), LAYER, "").error(), "flaky control: scan"));
	f.control->fail_scan = false;
	CHECK(gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"}).value() == text("v1"));
}

TEST_CASE("files: a read fails, naming the path, when no holder answers"){
	Files f(3);
	REQUIRE(f.put("doc", text("v1")).ok());
	for (gfs::test::StoragePeer &p : f.net.peers){
		p.transport->serve([](const gfs::Credential &, gfs::FrameType, gfs::ByteView){
			return gfs::Result<gfs::Bytes>(gfs::Error{"down"});
		});
	}
	const auto r = gfs::test::get_file(f.services(), {.layer = LAYER, .path = "doc"});
	REQUIRE_FALSE(r.ok());
	CHECK(mentions(r.error(), "get doc: "));
}
