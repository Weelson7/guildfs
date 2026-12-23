#include <windows.h>
// after windows.h, whose types it uses
#include <sddl.h>

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "common/crypto.hpp"
#include "file/api.hpp"

namespace gfs{

namespace{

namespace fs = std::filesystem;

constexpr DWORD MESSAGE_CHARS = 256;
constexpr size_t UTF8_PER_CHAR = 3;  // utf-8 bytes for one utf-16 unit, at most
constexpr DWORD SHARE_ALL = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr unsigned GROUP_AND_OTHERS = 077;  // the mode bits an owner-only file leaves empty

// the step, the path and GetLastError's reason, if it has one
Error os_error(std::string_view what, const fs::path &path){
	const DWORD code = ::GetLastError();
	return Error{std::string(what) + " " + path.string() + (code == 0 ? "" : ": " + system_reason(code))};
}

// shared with every other handle, so a reader never stops a rename over its file
HANDLE open_file(const fs::path &path, DWORD access, DWORD disposition, DWORD flags = FILE_ATTRIBUTE_NORMAL){
	return ::CreateFileW(path.c_str(), access, SHARE_ALL, nullptr, disposition, flags, nullptr);
}

// what one ReadFile or WriteFile call can move
DWORD chunk(size_t size) { return static_cast<DWORD>(std::min<size_t>(size, MAXDWORD)); }

bool write_all(HANDLE file, ByteView bytes){
	size_t done = 0;
	for (DWORD n = 1; n > 0 && done < bytes.size(); done += n){
		if (::WriteFile(file, bytes.data() + done, chunk(bytes.size() - done), &n, nullptr) == 0){
			n = 0;
		}
	}
	return done == bytes.size();
}

void close_if_open(HANDLE file){
	if (file != INVALID_HANDLE_VALUE){
		::CloseHandle(file);
	}
}

// `<path>.<pid>-<16 random hex digits>.tmp`: unique to this process and call with no shared counter
fs::path temporary_for(const fs::path &path){
	std::array<uint8_t, sizeof(uint64_t)> nonce{};
	random_bytes(nonce);
	return fs::path(path) += "." + std::to_string(::GetCurrentProcessId()) + "-" +
	                         to_hex(std::as_bytes(std::span(nonce))) + std::string(TEMP_SUFFIX);
}

// a descriptor granting the current user alone every right and inheriting nothing (SDDL: a
// protected DACL, one allow ACE for the user's SID), or null; LocalFree frees it
PSECURITY_DESCRIPTOR owner_only(){
	HANDLE token = nullptr;
	alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user{};
	DWORD size = 0;
	LPWSTR sid = nullptr;
	const bool known = ::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) != 0 &&
	                   ::GetTokenInformation(token, TokenUser, user.data(), sizeof(user), &size) != 0 &&
	                   ::ConvertSidToStringSidW(
						   static_cast<TOKEN_USER *>(static_cast<void *>(user.data()))->User.Sid, &sid) != 0;
	PSECURITY_DESCRIPTOR out = nullptr;
	const bool made = known && ::ConvertStringSecurityDescriptorToSecurityDescriptorW(
								   (L"D:P(A;;FA;;;" + std::wstring(sid) + L")").c_str(), SDDL_REVISION_1,
								   &out, nullptr) != 0;
	::LocalFree(sid);
	::CloseHandle(token);
	return made ? out : nullptr;
}

}  // namespace

std::string system_reason(uint32_t code){
	std::array<wchar_t, MESSAGE_CHARS> wide{};
	std::array<char, MESSAGE_CHARS * UTF8_PER_CHAR> utf8{};
	const DWORD n = ::FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
	                                 code, 0, wide.data(), MESSAGE_CHARS, nullptr);
	const int size = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(n), utf8.data(),
	                                       static_cast<int>(utf8.size()), nullptr, nullptr);
	const std::string_view text(utf8.data(), static_cast<size_t>(std::max(size, 0)));
	return std::string(text.substr(0, text.find_last_not_of("\r\n .") + 1));
}

// the first step that fails names the error; each read gives its offset, as pread does, and one
// at or past the end fails with ERROR_HANDLE_EOF, which here means the file shrank
Result<Bytes> read_file(const fs::path &path, uint64_t offset, uint64_t size){
	const HANDLE file = open_file(path, GENERIC_READ, OPEN_EXISTING);
	LARGE_INTEGER info{};
	const char *failed = file == INVALID_HANDLE_VALUE ? "cannot open" : nullptr;
	failed = failed != nullptr || ::GetFileSizeEx(file, &info) != 0 ? failed : "cannot stat";
	const auto length = static_cast<uint64_t>(info.QuadPart);
	Bytes out(failed == nullptr && offset < length ? std::min(size, length - offset) : 0);
	size_t done = 0;
	while (failed == nullptr && done < out.size()){
		OVERLAPPED at{};
		at.Offset = static_cast<DWORD>(offset + done);
		at.OffsetHigh = static_cast<DWORD>((offset + done) >> std::numeric_limits<DWORD>::digits);
		DWORD n = 0;
		const bool ok = ::ReadFile(file, out.data() + done, chunk(out.size() - done), &n, &at) != 0;
		if (!ok || n == 0){
			failed = ok || ::GetLastError() == ERROR_HANDLE_EOF ? "shrank while reading" : "cannot read";
		}
		done += n;
	}
	Error error = os_error(failed == nullptr ? "" : failed, path);  // before CloseHandle
	close_if_open(file);
	return failed == nullptr ? Result<Bytes>(std::move(out)) : Result<Bytes>(std::move(error));
}

// NTFS flushes a directory through a handle opened for writing; MOVEFILE_WRITE_THROUGH already
// made the renames durable, so this mostly checks the directory is there
Result<void> sync_directory(const fs::path &dir){
	const fs::path target = dir.empty() ? fs::path(".") : dir;
	const HANDLE handle =
		open_file(target, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
	const bool ok = handle != INVALID_HANDLE_VALUE && ::FlushFileBuffers(handle) != 0;
	Error error = os_error("cannot flush", target);
	close_if_open(handle);
	return ok ? Result<void>() : Result<void>(std::move(error));
}

// the first step that fails names the error, the temporary file never outlives a failure; with no
// mode bits on Windows, a mode without group and others gives an owner-only access list, any other
// takes the directory's
Result<void> replace_file(const fs::path &path, std::span<const ByteView> parts, unsigned mode){
	const fs::path temp = temporary_for(path);
	const bool secret = (mode & GROUP_AND_OTHERS) == 0;
	const PSECURITY_DESCRIPTOR descriptor = secret ? owner_only() : nullptr;
	// no descriptor is the default one, which the directory's access list gives
	SECURITY_ATTRIBUTES security{
		.nLength = sizeof(SECURITY_ATTRIBUTES), .lpSecurityDescriptor = descriptor, .bInheritHandle = 0};
	const HANDLE file = secret && descriptor == nullptr
	                        ? INVALID_HANDLE_VALUE
	                        : ::CreateFileW(temp.c_str(), GENERIC_WRITE, SHARE_ALL, &security, CREATE_NEW,
	                                        FILE_ATTRIBUTE_NORMAL, nullptr);
	const char *failed = file == INVALID_HANDLE_VALUE ? "cannot create" : nullptr;
	const auto write_part = [file](ByteView part) { return write_all(file, part); };
	failed = failed != nullptr || std::ranges::all_of(parts, write_part) ? failed : "cannot write";
	failed = failed != nullptr || ::FlushFileBuffers(file) != 0 ? failed : "cannot flush";
	Error error = os_error(failed == nullptr ? "" : failed, temp);  // before CloseHandle
	close_if_open(file);
	::LocalFree(descriptor);
	if (failed == nullptr &&
	    ::MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0){
		failed = "cannot rename";
		error = os_error(failed, temp);
	}
	if (failed != nullptr){
		std::error_code ec;
		fs::remove(temp, ec);
	}
	return failed == nullptr ? Result<void>() : Result<void>(std::move(error));
}

// the first step that fails names the error; FILE_APPEND_DATA alone makes every write go to the end
Result<void> append_file(const fs::path &path, ByteView bytes){
	const HANDLE file = open_file(path, FILE_APPEND_DATA, OPEN_EXISTING);
	const char *failed = file == INVALID_HANDLE_VALUE ? "cannot open" : nullptr;
	failed = failed != nullptr || write_all(file, bytes) ? failed : "cannot write";
	failed = failed != nullptr || ::FlushFileBuffers(file) != 0 ? failed : "cannot flush";
	Error error = os_error(failed == nullptr ? "" : failed, path);  // before CloseHandle
	close_if_open(file);
	return failed == nullptr ? Result<void>() : Result<void>(std::move(error));
}

// LockFileEx on the whole range: like flock, a second handle is refused even in this process
Result<FileLock> FileLock::acquire(const fs::path &path){
	const HANDLE file = open_file(path, GENERIC_READ | GENERIC_WRITE, OPEN_ALWAYS);
	OVERLAPPED all{};
	if (file == INVALID_HANDLE_VALUE ||
	    ::LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD,
	                 &all) == 0){
		const Error error =
			os_error(file == INVALID_HANDLE_VALUE ? "cannot open lock" : "another process holds", path);
		close_if_open(file);
		return error;
	}
	return FileLock(std::bit_cast<intptr_t>(file));
}

// the Windows heap maps a large buffer of its own and unmaps it when freed
void release_freed_buffers() {}

FileLock::~FileLock() { close_if_open(std::bit_cast<HANDLE>(handle_)); }

}  // namespace gfs
