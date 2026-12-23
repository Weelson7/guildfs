// whole-file reads, crash-safe replacement and flushed appends, for every module with state on disk
// a replacement is flushed and renamed over the target; once the caller flushes the directory, a
// crash leaves the old file or the new one, never a mix
// a FileLock keeps a second process away; errors name the step and the path
// an OS module: one implementation per OS (posix/, windows/), chosen by the build
#pragma once

#include <cstdint>
#include <filesystem>
#include <span>
#include <string>

#include "common/result.hpp"
#include "common/types.hpp"

namespace gfs{

// up to `size` bytes at `offset`, fewer at the end of the file, by default all of it
[[nodiscard]] Result<Bytes> read_file(const std::filesystem::path &path, uint64_t offset = 0,
                                      uint64_t size = UINT64_MAX);

// replaces `path` with the concatenation of `parts`, created with `mode`; on error `path` is
// unchanged and no temporary file is left; durable only once sync_directory(path.parent_path()) succeeds
[[nodiscard]] Result<void> replace_file(const std::filesystem::path &path, std::span<const ByteView> parts,
                                        unsigned mode = FILE_MODE);

// appends `bytes` to existing `path` and flushes it; a crash may leave part of them at the end.
// No directory flush is needed, since no entry changes.
[[nodiscard]] Result<void> append_file(const std::filesystem::path &path, ByteView bytes);

// flushes a directory's entries, so files created or renamed in it survive a crash; an empty path
// is the current directory
[[nodiscard]] Result<void> sync_directory(const std::filesystem::path &dir);

// has the allocator give a freed buffer of RELEASED_ABOVE_BYTES or more back to the system at
// once, so what a role holds does not grow with the files it moves; once per process is enough
void release_freed_buffers();

// an exclusive advisory lock on a file, created if needed, held until destruction
class FileLock{
public:
	[[nodiscard]] static Result<FileLock> acquire(const std::filesystem::path &path);
	FileLock(FileLock &&other) noexcept : handle_(std::exchange(other.handle_, -1)) {}
	FileLock &operator=(FileLock &&other) noexcept{
		std::swap(handle_, other.handle_);
		return *this;
	}
	FileLock(const FileLock &) = delete;
	FileLock &operator=(const FileLock &) = delete;
	~FileLock();

private:
	explicit FileLock(intptr_t handle) : handle_(handle) {}
	intptr_t handle_ = -1;  // the OS's handle of the open file, -1 for none
};

// the system's message for an error code, in utf-8, without the final period and line break: what
// the Windows implementations of file and net tell an error with; the POSIX ones need none
[[nodiscard]] std::string system_reason(uint32_t code);

}  // namespace gfs
