#include <fcntl.h>
#include <malloc.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "common/crypto.hpp"
#include "file/api.hpp"

namespace gfs{

namespace{

namespace fs = std::filesystem;

// the step, the path and errno's reason, if errno has one
Error os_error(std::string_view what, const fs::path &path){
	const int code = errno;
	return Error{std::string(what) + " " + path.string() +
	             (code == 0 ? "" : ": " + std::error_code(code, std::generic_category()).message())};
}

bool write_all(int fd, ByteView bytes){
	size_t done = 0;
	for (ssize_t n = 1; n > 0 && done < bytes.size(); done += n > 0 ? static_cast<size_t>(n) : 0){
		n = ::write(fd, bytes.data() + done, bytes.size() - done);
	}
	return done == bytes.size();
}

void close_if_open(int fd){
	if (fd >= 0){
		::close(fd);
	}
}

// `<path>.<pid>-<16 random hex digits>.tmp`: unique to this process and call with no shared counter
fs::path temporary_for(const fs::path &path){
	std::array<uint8_t, sizeof(uint64_t)> nonce{};
	random_bytes(nonce);
	return fs::path(path) += "." + std::to_string(::getpid()) + "-" +
	                         to_hex(std::as_bytes(std::span(nonce))) + std::string(TEMP_SUFFIX);
}

}  // namespace

// the first step that fails names the error
Result<Bytes> read_file(const fs::path &path, uint64_t offset, uint64_t size){
	const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);  // NOLINT(*-vararg): POSIX
	struct stat info {};
	const char *failed = fd < 0 ? "cannot open" : nullptr;
	failed = failed != nullptr || ::fstat(fd, &info) == 0 ? failed : "cannot stat";
	const auto length = static_cast<uint64_t>(info.st_size);
	Bytes out(failed == nullptr && offset < length ? std::min(size, length - offset) : 0);
	size_t done = 0;
	while (failed == nullptr && done < out.size()){
		errno = 0;
		const ssize_t n =
			::pread(fd, out.data() + done, out.size() - done, static_cast<off_t>(offset + done));
		if (n <= 0){
			failed = n == 0 ? "shrank while reading" : "cannot read";
		}
		done += n > 0 ? static_cast<size_t>(n) : 0;
	}
	Error error = os_error(failed == nullptr ? "" : failed, path);  // before close() changes errno
	close_if_open(fd);
	return failed == nullptr ? Result<Bytes>(std::move(out)) : Result<Bytes>(std::move(error));
}

Result<void> sync_directory(const fs::path &dir){
	const fs::path target = dir.empty() ? fs::path(".") : dir;
	// NOLINTNEXTLINE(*-vararg): open() is variadic, POSIX has no other form
	const int fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	const bool ok = fd >= 0 && ::fsync(fd) == 0;
	Error error = os_error("cannot flush", target);
	close_if_open(fd);
	return ok ? Result<void>() : Result<void>(std::move(error));
}

// the first step that fails names the error, the temporary file never outlives a failure
Result<void> replace_file(const fs::path &path, std::span<const ByteView> parts, unsigned mode){
	const fs::path temp = temporary_for(path);
	// NOLINTNEXTLINE(*-vararg): open() is variadic, POSIX has no other form
	const int fd = ::open(temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
	const char *failed = fd < 0 ? "cannot create" : nullptr;
	const auto write_part = [fd](ByteView part) { return write_all(fd, part); };
	failed = failed != nullptr || std::ranges::all_of(parts, write_part) ? failed : "cannot write";
	failed = failed != nullptr || ::fsync(fd) == 0 ? failed : "cannot flush";
	Error error = os_error(failed == nullptr ? "" : failed, temp);  // before close() changes errno
	close_if_open(fd);
	if (failed == nullptr && ::rename(temp.c_str(), path.c_str()) != 0){
		failed = "cannot rename";
		error = os_error(failed, temp);
	}
	if (failed != nullptr){
		std::error_code ec;
		fs::remove(temp, ec);
	}
	return failed == nullptr ? Result<void>() : Result<void>(std::move(error));
}

// the first step that fails names the error
Result<void> append_file(const fs::path &path, ByteView bytes){
	const int fd = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CLOEXEC);  // NOLINT(*-vararg): POSIX
	const char *failed = fd < 0 ? "cannot open" : nullptr;
	failed = failed != nullptr || write_all(fd, bytes) ? failed : "cannot write";
	failed = failed != nullptr || ::fsync(fd) == 0 ? failed : "cannot flush";
	Error error = os_error(failed == nullptr ? "" : failed, path);  // before close() changes errno
	close_if_open(fd);
	return failed == nullptr ? Result<void>() : Result<void>(std::move(error));
}

Result<FileLock> FileLock::acquire(const fs::path &path){
	// NOLINTNEXTLINE(*-vararg): open() is variadic, POSIX has no other form
	const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, FILE_MODE);
	if (fd < 0 || ::flock(fd, LOCK_EX | LOCK_NB) != 0){
		const Error error = os_error(fd < 0 ? "cannot open lock" : "another process holds", path);
		close_if_open(fd);
		return error;
	}
	return FileLock(fd);
}

// glibc raises the size from which it maps a buffer of its own as larger ones are freed, up to
// 32 MiB, and keeps what is smaller: segments of 16 to 64 MiB then stay with the process
void release_freed_buffers(){
#ifdef __GLIBC__
	// NOLINTNEXTLINE(concurrency-mt-unsafe) called as a role opens, before it starts a thread
	(void)mallopt(M_MMAP_THRESHOLD, static_cast<int>(RELEASED_ABOVE_BYTES));
#endif
}

FileLock::~FileLock() { close_if_open(static_cast<int>(handle_)); }

}  // namespace gfs
