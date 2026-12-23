// the file module where only Linux can test it: a sysfs file shorter than its stated size, and
// system calls failing through tests/support/faults.hpp
#include <doctest/doctest.h>

#include <array>
#include <cerrno>
#include <filesystem>
#include <string>

#include "file/api.hpp"
#include "support/faults.hpp"
#include "support/fixtures.hpp"
#include "support/scratch_dir.hpp"

TEST_CASE("a file that ends before its stated size is an error, not short data"){
	// a sysfs attribute states 4096 bytes and holds a few
	const std::filesystem::path sysfs = "/sys/kernel/uevent_seqnum";
	if (!std::filesystem::exists(sysfs)){
		MESSAGE("no sysfs here: case skipped");
		return;
	}
	CHECK(gfs::read_file(sysfs).error().message.find("shrank while reading") != std::string::npos);
}

TEST_CASE("the step of a durable write or a read that fails is named, and no temporary is left"){
	using gfs::test::Syscall;
	const gfs::test::Faults faults;
	const gfs::test::ScratchDir dir;
	const auto path = dir.path() / "state";
	const gfs::Bytes body = gfs::test::text("body");
	const std::array<gfs::ByteView, 1> parts{body};
	const auto fails_with = [](const gfs::Result<void> &r, const std::string &text){
		return !r.ok() && r.error().message.find(text) != std::string::npos;
	};
	faults.fail_next(Syscall::write, ENOSPC);
	CHECK(fails_with(gfs::replace_file(path, parts), "cannot write"));
	faults.fail_next(Syscall::fsync, EIO);
	CHECK(fails_with(gfs::replace_file(path, parts), "cannot flush"));
	CHECK(std::filesystem::is_empty(dir.path()));
	REQUIRE(gfs::replace_file(path, parts).ok());
	faults.fail_next(Syscall::fstat, EIO);
	CHECK(gfs::read_file(path, 0, UINT64_MAX).error().message.find("cannot stat") != std::string::npos);
	CHECK(gfs::read_file(path, 0, UINT64_MAX).value() == body);
	faults.fail_next(Syscall::fsync, EIO);
	CHECK(fails_with(gfs::sync_directory(dir.path()), "cannot flush"));
	CHECK(gfs::sync_directory(dir.path()).ok());
	faults.fail_next(Syscall::write, ENOSPC);
	CHECK(fails_with(gfs::append_file(path, body), "cannot write"));
	faults.fail_next(Syscall::fsync, EIO);
	CHECK(fails_with(gfs::append_file(path, body), "cannot flush"));
	CHECK(fails_with(gfs::append_file(dir.path() / "absent", body), "cannot open"));
}
