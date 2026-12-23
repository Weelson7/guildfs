#include <doctest/doctest.h>

#include <array>
#include <filesystem>
#include <string>
#include <utility>

#include "file/api.hpp"
#include "support/fixtures.hpp"
#include "support/os.hpp"
#include "support/scratch_dir.hpp"

namespace{

size_t entries(const std::filesystem::path &dir){
	size_t n = 0;
	for (const auto &e : std::filesystem::directory_iterator(dir)){
		n += e.is_regular_file() ? 1 : 0;
	}
	return n;
}

}  // namespace

TEST_CASE("a file is replaced whole and no temporary is left behind"){
	const gfs::test::ScratchDir dir;
	const auto path = dir.path() / "state";
	const gfs::Bytes head = gfs::test::text("head:");
	const gfs::Bytes body = gfs::test::pattern(5000);
	const std::array<gfs::ByteView, 2> parts{head, body};
	REQUIRE(gfs::replace_file(path, parts).ok());
	REQUIRE(gfs::sync_directory(dir.path()).ok());
	gfs::Bytes expected = head;
	expected.insert(expected.end(), body.begin(), body.end());
	CHECK(gfs::read_file(path).value() == expected);
	const std::array<gfs::ByteView, 1> again{head};
	REQUIRE(gfs::replace_file(path, again).ok());
	CHECK(gfs::read_file(path).value() == head);
	CHECK(entries(dir.path()) == 1);
	CHECK(gfs::sync_directory("").ok());  // the current directory
}

TEST_CASE("a file written for its owner alone stays its owner's when replaced"){
	const gfs::test::ScratchDir dir;
	const gfs::Bytes key = gfs::test::text("secret");
	const std::array<gfs::ByteView, 1> parts{key};
	REQUIRE(gfs::replace_file(dir.path() / "key", parts, gfs::SECRET_FILE_MODE).ok());
	CHECK(gfs::test::owner_only(dir.path() / "key"));
	REQUIRE(gfs::replace_file(dir.path() / "key", parts, gfs::SECRET_FILE_MODE).ok());
	CHECK(gfs::test::owner_only(dir.path() / "key"));
	CHECK(gfs::read_file(dir.path() / "key").value() == key);
}

TEST_CASE("file errors name the step and the path, and leave the target unchanged"){
	const gfs::test::ScratchDir dir;
	const auto missing = gfs::read_file(dir.path() / "absent");
	REQUIRE_FALSE(missing.ok());
	CHECK(missing.error().message.find("cannot open") != std::string::npos);
	CHECK(missing.error().message.find("absent") != std::string::npos);
	const auto flushed = gfs::sync_directory(dir.path() / "no-such-dir");
	REQUIRE_FALSE(flushed.ok());
	CHECK(flushed.error().message.find("cannot flush") != std::string::npos);
	const std::array<gfs::ByteView, 0> none{};
	const auto nowhere = gfs::replace_file(dir.path() / "no-such-dir" / "state", none);
	REQUIRE_FALSE(nowhere.ok());
	CHECK(nowhere.error().message.find("cannot create") != std::string::npos);
	// a directory in the way makes the rename fail, and the temporary file goes with it
	std::filesystem::create_directories(dir.path() / "taken" / "child");
	const auto blocked = gfs::replace_file(dir.path() / "taken", none);
	REQUIRE_FALSE(blocked.ok());
	CHECK(blocked.error().message.find("cannot rename") != std::string::npos);
	CHECK(entries(dir.path()) == 0);
}

TEST_CASE("a file lock admits one holder at a time"){
	const gfs::test::ScratchDir dir;
	const auto path = dir.path() / "lock";
	auto first = gfs::FileLock::acquire(path);
	REQUIRE(first.ok());
	const auto second = gfs::FileLock::acquire(path);
	REQUIRE_FALSE(second.ok());
	CHECK(second.error().message.find("another process holds") != std::string::npos);
	{
		gfs::FileLock moved = std::move(first).value();
		gfs::FileLock other = gfs::FileLock::acquire(dir.path() / "other").value();
		other = std::move(moved);  // `other` now holds the first lock; its own is released on exit
	}
	CHECK(gfs::FileLock::acquire(path).ok());
	CHECK_FALSE(gfs::FileLock::acquire(dir.path() / "no-such-dir" / "lock").ok());
}
