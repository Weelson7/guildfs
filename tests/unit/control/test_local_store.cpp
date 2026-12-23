// LocalStore opened on a file: records, siblings and sequence numbers survive a reopen, a damaged
// file is refused, a save that cannot happen is an error, and a crash at any point of a log append
// or of a fold leaves a store that opens to every acknowledged put
#include <doctest/doctest.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "common/crypto.hpp"
#include "control/local_store/local_store.hpp"
#include "file/api.hpp"
#include "support/faults.hpp"
#include "support/fixtures.hpp"
#include "support/os.hpp"
#include "support/scratch_dir.hpp"
#include "wire/bytes.hpp"

using gfs::test::text;

namespace{

// the keys under `prefix` that hold a value, in order
std::vector<gfs::Bytes> keys(gfs::IControlPlaneBackend &store, const gfs::Bytes &prefix = {}){
	std::vector<gfs::Bytes> out;
	for (const gfs::Scanned &at : store.scan({.prefix = prefix}).value().records){
		out.push_back(at.key);
	}
	return out;
}

}  // namespace

TEST_CASE("local_store: records and siblings survive a reopen, and sequences continue"){
	const gfs::test::ScratchDir dir;
	const auto file = dir.path() / "records";
	{
		auto store = gfs::LocalStore::open(file).value();
		REQUIRE(store->put(text("k"), text("base"), {}).ok());
		const auto seen = store->get(text("k")).value();
		REQUIRE(store->put(text("k"), text("a"), seen.context).ok());
		REQUIRE(store->put(text("k"), text("b"), seen.context).ok());
		REQUIRE(store->put(text("other"), text("x"), {}).ok());
	}
	auto store = gfs::LocalStore::open(file).value();
	const auto both = store->get(text("k")).value();
	CHECK(both.siblings == std::vector<gfs::Bytes>{text("a"), text("b")});
	REQUIRE(store->put(text("k"), text("merged"), both.context).ok());
	CHECK(store->get(text("k")).value().siblings == std::vector<gfs::Bytes>{text("merged")});
	CHECK(keys(*store).size() == 2);
	for (const auto &e : std::filesystem::directory_iterator(dir.path())){
		CHECK(e.path().extension() != gfs::TEMP_SUFFIX);
	}
}

TEST_CASE("local_store: a second process is kept out; a file of another format is refused"){
	const gfs::test::ScratchDir dir;
	const auto file = dir.path() / "records";
	auto store = gfs::LocalStore::open(file).value();
	REQUIRE(store->put(text("k"), text("v"), {}).ok());
	const auto second = gfs::LocalStore::open(file);
	REQUIRE_FALSE(second.ok());
	CHECK(second.error().message.find("another process holds") != std::string::npos);
	for (const uint8_t format : {uint8_t{2}, uint8_t{9}}){
		gfs::Bytes saved = gfs::read_file(file).value();
		saved[0] = std::byte{format};
		const std::array<gfs::ByteView, 1> parts{saved};
		REQUIRE(gfs::replace_file(dir.path() / "other", parts).ok());
		CHECK(gfs::LocalStore::open(dir.path() / "other")
		          .error()
		          .message.find("format " + std::to_string(format)) != std::string::npos);
	}
	CHECK_FALSE(gfs::LocalStore::open(dir.path() / "no-such-dir" / "records").ok());
}

TEST_CASE("local_store: a damaged or foreign file is refused, naming it"){
	const gfs::test::ScratchDir dir;
	{
		auto store = gfs::LocalStore::open(dir.path() / "records").value();
		REQUIRE(store->put(text("k"), text("v"), {}).ok());
	}
	std::filesystem::resize_file(dir.path() / "records",
	                             std::filesystem::file_size(dir.path() / "records") - 1);
	const auto truncated = gfs::LocalStore::open(dir.path() / "records");
	REQUIRE_FALSE(truncated.ok());
	CHECK(truncated.error().message.find("records") != std::string::npos);
	std::ofstream(dir.path() / "foreign") << "hello";
	CHECK_FALSE(gfs::LocalStore::open(dir.path() / "foreign").ok());
	// one flipped bit anywhere fails the checksum, though the layout would still decode
	{
		auto store = gfs::LocalStore::open(dir.path() / "flipped").value();
		REQUIRE(store->put(text("counter"), text("12345678"), {}).ok());
	}
	gfs::Bytes saved = gfs::read_file(dir.path() / "flipped").value();
	saved[saved.size() / 2] ^= std::byte{1};
	const std::array<gfs::ByteView, 1> parts{saved};
	REQUIRE(gfs::replace_file(dir.path() / "flipped", parts).ok());
	CHECK(gfs::LocalStore::open(dir.path() / "flipped").error().message.find("damaged") != std::string::npos);
	const std::ofstream empty(dir.path() / "empty");  // a file with nothing in it is no store
	CHECK_FALSE(gfs::LocalStore::open(dir.path() / "empty").ok());
	CHECK(gfs::LocalStore::open(dir.path() / "absent").ok());
}

TEST_CASE("local_store: a put that cannot be saved is an error"){
	if (!gfs::test::permission_bits_apply()){
		MESSAGE("no permission bits for this process: case skipped");
		return;
	}
	const gfs::test::ScratchDir dir;
	std::filesystem::create_directories(dir.path() / "locked");
	auto store = gfs::LocalStore::open(dir.path() / "locked" / "records").value();
	REQUIRE(store->put(text("kept"), text("old"), {}).ok());
	std::filesystem::permissions(dir.path() / "locked",
	                             std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
	std::filesystem::permissions(dir.path() / "locked" / "records.log", std::filesystem::perms::owner_read);
	const auto r = store->put(text("k"), text("v"), {});
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("cannot save") != std::string::npos);
	CHECK(store->get(text("k")).value().siblings.empty());  // undone
	const auto before = store->get(text("kept")).value();
	REQUIRE_FALSE(store->put(text("kept"), text("new"), before.context).ok());
	CHECK(store->get(text("kept")).value().siblings == std::vector<gfs::Bytes>{text("old")});
	std::filesystem::permissions(dir.path() / "locked", std::filesystem::perms::owner_all);
	std::filesystem::permissions(dir.path() / "locked" / "records.log", std::filesystem::perms::owner_all);
	REQUIRE(store->put(text("k"), text("v"), {}).ok());
	CHECK(store->get(text("k")).value().siblings.size() == 1);
}

TEST_CASE("local_store: a context whose sequences do not increase is malformed"){
	gfs::LocalStore store;
	REQUIRE(store.put(text("k"), text("v"), {}).ok());
	const gfs::Bytes decreasing{std::byte{2}, std::byte{5}, std::byte{3}};
	CHECK_FALSE(store.put(text("k"), text("w"), decreasing).ok());
}

TEST_CASE("local_store: a file that exists but cannot be read is an error, never emptied"){
	if (!gfs::test::permission_bits_apply()){
		MESSAGE("no permission bits for this process: case skipped");
		return;
	}
	const gfs::test::ScratchDir dir;
	{
		auto store = gfs::LocalStore::open(dir.path() / "records").value();
		REQUIRE(store->put(text("k"), text("v"), {}).ok());
	}
	std::filesystem::permissions(dir.path() / "records", std::filesystem::perms::none);
	const auto r = gfs::LocalStore::open(dir.path() / "records");
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("cannot open") != std::string::npos);
	std::filesystem::permissions(dir.path() / "records", std::filesystem::perms::owner_all);
}

TEST_CASE("local_store: every truncation of a saved file is refused, never half loaded"){
	const gfs::test::ScratchDir dir;
	const auto file = dir.path() / "records";
	{
		auto store = gfs::LocalStore::open(file).value();
		REQUIRE(store->put(text("k"), text("a"), {}).ok());
		REQUIRE(store->put(text("k"), text("b"), {}).ok());
		REQUIRE(store->put(text("other"), text("x"), {}).ok());
	}
	const gfs::Bytes whole = gfs::read_file(file).value();
	for (size_t cut = 1; cut < whole.size(); ++cut){
		CAPTURE(cut);
		const std::array<gfs::ByteView, 1> part{gfs::ByteView(whole).first(cut)};
		REQUIRE(gfs::replace_file(dir.path() / "cut", part).ok());
		CHECK_FALSE(gfs::LocalStore::open(dir.path() / "cut").ok());
	}
}

TEST_CASE("local_store: a context listing more sequences than it holds is malformed"){
	gfs::LocalStore store;
	gfs::Bytes context;
	gfs::Writer w(context);
	w.varint(3);
	w.varint(1);
	CHECK(store.put(text("k"), text("v"), context).error().message.find("malformed") != std::string::npos);
	REQUIRE(store.put(text("b"), text("v"), {}).ok());
	CHECK(keys(store, text("ab")).empty());  // "b" sorts after "ab" but is shorter
	// a one-process guild has no keepers: it takes a layout and keeps none
	CHECK(store.publish_layout(gfs::test::topology(3, gfs::MiB)).ok());
	CHECK(store.layout().peers.empty());
	// a budget stops a scan after the record that passes it, and it goes on from that key
	REQUIRE(store.put(text("c"), text("v"), {}).ok());
	const gfs::Scan first = store.scan({.prefix = {}, .after = {}, .budget = 1}).value();
	REQUIRE(first.records.size() == 1);
	CHECK(first.more);
	const gfs::Scan rest = store.scan({.prefix = {}, .after = first.records[0].key, .budget = 1}).value();
	REQUIRE(rest.records.size() == 1);
	CHECK(rest.records[0].key == text("c"));
	CHECK_FALSE(rest.more);
}

namespace{

// copies the state and the log of `from` into the store file `to`, the log cut to `log_size`
void copy_store(const std::filesystem::path &from, const std::filesystem::path &to, size_t log_size){
	std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing);
	const gfs::Bytes log = gfs::read_file(std::filesystem::path(from) += ".log").value();
	const std::array<gfs::ByteView, 1> part{gfs::ByteView(log).first(log_size)};
	REQUIRE(gfs::replace_file(std::filesystem::path(to) += ".log", part).ok());
}

gfs::Bytes only(gfs::LocalStore &store, const char *key){
	const auto v = store.get(text(key)).value();
	REQUIRE(v.siblings.size() == 1);
	return v.siblings.front();
}

}  // namespace

TEST_CASE("local_store: a log cut anywhere in its last record keeps every put before it"){
	const gfs::test::ScratchDir dir;
	const auto file = dir.path() / "records";
	size_t before_last = 0;
	{
		auto store = gfs::LocalStore::open(file).value();
		REQUIRE(store->put(text("a"), text("1"), {}).ok());  // the first put writes the state
		REQUIRE(store->put(text("b"), text("2"), {}).ok());
		before_last = gfs::read_file(std::filesystem::path(file) += ".log").value().size();
		REQUIRE(store->put(text("c"), text("3"), {}).ok());
	}
	const size_t whole = gfs::read_file(std::filesystem::path(file) += ".log").value().size();
	REQUIRE(before_last > 0);
	REQUIRE(whole > before_last);
	for (size_t cut = before_last; cut <= whole; ++cut){
		CAPTURE(cut);
		copy_store(file, dir.path() / "cut", cut);
		{
			auto store = gfs::LocalStore::open(dir.path() / "cut").value();
			CHECK(only(*store, "a") == text("1"));
			CHECK(only(*store, "b") == text("2"));
			CHECK(store->get(text("c")).value().siblings.size() == (cut == whole ? 1U : 0U));
			REQUIRE(store->put(text("d"), text("4"), {}).ok());  // never appended after a partial record
		}
		auto store = gfs::LocalStore::open(dir.path() / "cut").value();
		CHECK(only(*store, "d") == text("4"));
		CHECK(keys(*store).size() == (cut == whole ? 4U : 3U));
	}
}

TEST_CASE("local_store: a damaged log record is dropped if last, refused if not"){
	const gfs::test::ScratchDir dir;
	const auto file = dir.path() / "records";
	{
		auto store = gfs::LocalStore::open(file).value();
		REQUIRE(store->put(text("a"), text("1"), {}).ok());
		REQUIRE(store->put(text("b"), text("2"), {}).ok());
		REQUIRE(store->put(text("c"), text("3"), {}).ok());
	}
	const auto log_file = std::filesystem::path(file) += ".log";
	gfs::Bytes log = gfs::read_file(log_file).value();
	log[log.size() - 1] ^= std::byte{1};  // the last record's hash
	const std::array<gfs::ByteView, 1> last{log};
	REQUIRE(gfs::replace_file(log_file, last).ok());
	{
		auto store = gfs::LocalStore::open(file).value();
		CHECK(store->get(text("c")).value().siblings.empty());
		CHECK(only(*store, "b") == text("2"));
	}
	log[log.size() - 1] ^= std::byte{1};
	log[log.size() / 4] ^= std::byte{1};  // inside the first record
	const std::array<gfs::ByteView, 1> first{log};
	REQUIRE(gfs::replace_file(log_file, first).ok());
	const auto r = gfs::LocalStore::open(file);
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("records.log") != std::string::npos);
}

TEST_CASE("local_store: a crash between the state replace and the log reset loses nothing"){
	const gfs::test::ScratchDir dir;
	const auto file = dir.path() / "records";
	const auto log_file = std::filesystem::path(file) += ".log";
	gfs::Bytes old_log;
	{
		auto store = gfs::LocalStore::open(file).value();
		REQUIRE(store->put(text("k"), text("a"), {}).ok());
		REQUIRE(store->put(text("k"), text("b"), store->get(text("k")).value().context).ok());
		REQUIRE(store->put(text("other"), text("x"), {}).ok());
		REQUIRE(store->put(text("k"), text("c"), store->get(text("k")).value().context).ok());
		old_log = gfs::read_file(log_file).value();
		REQUIRE_FALSE(old_log.empty());
		// a log as large as the fold's floor is folded by the next put: the state holds all
		REQUIRE(store->put(text("pad"), gfs::Bytes(4 * gfs::MiB), {}).ok());
		REQUIRE(store->put(text("last"), text("z"), {}).ok());
		CHECK(gfs::read_file(log_file).value().empty());
	}
	// the log as it was before the fold, over the state the fold wrote: replaying it, again and again,
	// changes nothing
	const std::array<gfs::ByteView, 1> parts{old_log};
	REQUIRE(gfs::replace_file(log_file, parts).ok());
	for (int reopen = 0; reopen < 2; ++reopen){
		auto store = gfs::LocalStore::open(file).value();
		CHECK(only(*store, "k") == text("c"));
		CHECK(only(*store, "other") == text("x"));
	}
	auto store = gfs::LocalStore::open(file).value();
	const auto seen = store->get(text("k")).value();
	REQUIRE(store->put(text("k"), text("d"), seen.context).ok());
	CHECK(only(*store, "k") == text("d"));  // sequences continue past the replayed ones
}

TEST_CASE("local_store: a log without a state file opens to what the log holds"){
	const gfs::test::ScratchDir dir;
	const auto file = dir.path() / "records";
	{
		auto store = gfs::LocalStore::open(file).value();
		REQUIRE(store->put(text("in-state"), text("1"), {}).ok());
		REQUIRE(store->put(text("in-log"), text("2"), {}).ok());
	}
	std::filesystem::remove(file);
	auto store = gfs::LocalStore::open(file).value();
	CHECK(keys(*store) == std::vector<gfs::Bytes>{text("in-log")});
	CHECK(only(*store, "in-log") == text("2"));
}

TEST_CASE("local_store: many puts fold the log and keep every key across a reopen"){
	constexpr int PUTS = 6000;
	constexpr int KEYS = PUTS / 2;
	const gfs::test::ScratchDir dir;
	const auto file = dir.path() / "records";
	const auto key = [](int i) { return text("key-" + std::to_string(i % KEYS)); };
	{
		auto store = gfs::LocalStore::open(file).value();
		for (int i = 0; i < PUTS; ++i){
			gfs::Bytes v(gfs::KiB, static_cast<std::byte>(i / KEYS));
			REQUIRE(store->put(key(i), v, store->get(key(i)).value().context).ok());
		}
	}
	// 6 MB of records pass the 4 MiB floor, so the state was rewritten at least once
	CHECK(std::filesystem::file_size(file) > gfs::MiB);
	CHECK(std::filesystem::file_size(std::filesystem::path(file) += ".log") < 4 * gfs::MiB);
	auto store = gfs::LocalStore::open(file).value();
	CHECK(keys(*store).size() == KEYS);
	for (int i = 0; i < KEYS; ++i){
		const auto v = store->get(key(i)).value();
		REQUIRE(v.siblings.size() == 1);
		CHECK(v.siblings.front().front() == std::byte{1});
	}
}

namespace{

// writes `bytes` as the file `path`
void write_bytes(const std::filesystem::path &path, const gfs::Bytes &bytes){
	const std::array<gfs::ByteView, 1> parts{bytes};
	REQUIRE(gfs::replace_file(path, parts).ok());
}

// writes `bytes`, then their hash, as a state file holds them
void write_hashed(const std::filesystem::path &path, gfs::Bytes bytes){
	const gfs::Hash h = gfs::hash_bytes(bytes);
	gfs::Writer(bytes).fixed(gfs::view(h.bytes));
	write_bytes(path, bytes);
}

}  // namespace

TEST_CASE("local_store: a file whose checksum holds but which is cut inside a list is refused"){
	const gfs::test::ScratchDir dir;
	gfs::Bytes records;
	gfs::Writer r(records);
	r.u8(gfs::LOCAL_STORE_FORMAT);
	r.varint(5);
	r.varint(2);  // two records, of which one is there
	r.blob(text("k"));
	r.varint(3);  // three siblings, of which one is there
	r.varint(1);
	r.blob(text("v"));
	write_hashed(dir.path() / "records", records);
	CHECK(gfs::LocalStore::open(dir.path() / "records").error().message.find("truncated") !=
	      std::string::npos);
	gfs::Bytes layout;
	gfs::Writer l(layout);
	l.u8(gfs::LOCAL_STORE_FORMAT);
	l.varint(5);
	l.varint(0);
	l.u64(4);     // epoch
	l.varint(3);  // three peers, none there
	write_hashed(dir.path() / "layout", layout);
	CHECK(gfs::LocalStore::open(dir.path() / "layout").error().message.find("truncated") !=
	      std::string::npos);
}

TEST_CASE("local_store: a log record whose hash matches but holds more than a record is damaged"){
	const gfs::test::ScratchDir dir;
	gfs::Bytes body;
	gfs::Writer b(body);
	b.varint(1);
	b.blob(text("k"));
	b.varint(1);
	b.varint(0);
	b.blob(text("v"));
	b.u8(0);  // past the record
	gfs::Bytes log;
	gfs::Writer w(log);
	w.u32(static_cast<uint32_t>(body.size()));
	w.fixed(body);
	const gfs::Hash h = gfs::hash_bytes(body);
	w.fixed(std::as_bytes(std::span(h.bytes)));
	write_bytes(dir.path() / "records.log", log);
	CHECK(gfs::LocalStore::open(dir.path() / "records").error().message.find("damaged") != std::string::npos);
}

TEST_CASE("local_store: a path whose existence cannot be told is an error, never a new store"){
	const gfs::test::ScratchDir dir;
	std::error_code linked;
	std::filesystem::create_symlink("records", dir.path() / "records", linked);  // a loop
	if (linked){
		MESSAGE("no symbolic links here: case skipped");
		return;
	}
	const auto r = gfs::LocalStore::open(dir.path() / "records");
	REQUIRE_FALSE(r.ok());
	CHECK(r.error().message.find("records") != std::string::npos);
}

TEST_CASE("local_store: a fold whose log cannot be emptied is an error that keeps the put"){
	for (int after = 1; after <= 3; ++after){
		CAPTURE(after);
		const gfs::test::ScratchDir dir;
		const auto file = dir.path() / "records";
		auto store = gfs::LocalStore::open(file).value();
		if (!gfs::test::fail_next(gfs::test::Syscall::fsync, EIO, after)){
			MESSAGE("no faults in this build: case skipped");
			return;
		}
		const auto r = store->put(text("k"), text("v"), {});  // the first put folds
		REQUIRE_FALSE(r.ok());
		CHECK(r.error().message.find("cannot save") != std::string::npos);
		CHECK(only(*store, "k") == text("v"));  // the state file holds it
		REQUIRE(store->put(text("next"), text("w"), {}).ok());
		store.reset();
		auto reopened = gfs::LocalStore::open(file).value();
		CHECK(only(*reopened, "k") == text("v"));
		CHECK(only(*reopened, "next") == text("w"));
	}
}

TEST_CASE("local_store: a log append that fails is undone, and the next put folds"){
	const gfs::test::ScratchDir dir;
	const auto file = dir.path() / "records";
	auto store = gfs::LocalStore::open(file).value();
	REQUIRE(store->put(text("a"), text("1"), {}).ok());  // folds; the next put appends
	if (!gfs::test::fail_next(gfs::test::Syscall::write, ENOSPC)){
		MESSAGE("no faults in this build: case skipped");
		return;
	}
	CHECK(store->put(text("b"), text("2"), {}).error().message.find("cannot save") != std::string::npos);
	CHECK(store->get(text("b")).value().siblings.empty());
	REQUIRE(store->put(text("c"), text("3"), {}).ok());
	store.reset();
	auto reopened = gfs::LocalStore::open(file).value();
	CHECK(keys(*reopened) == std::vector<gfs::Bytes>{text("a"), text("c")});
}
