#include "support/os.hpp"

#include <windows.h>
// after windows.h, whose types it uses
#include <aclapi.h>

#include <array>
#include <cstddef>
#include <span>

namespace gfs::test{

uint64_t process_id() { return ::GetCurrentProcessId(); }

// a process that exited may still be open somewhere: then it is known by its exit code
bool process_gone(uint64_t pid){
	const HANDLE process = ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, static_cast<DWORD>(pid));
	if (process == nullptr){
		return ::GetLastError() == ERROR_INVALID_PARAMETER;
	}
	DWORD code = 0;
	const bool gone = ::GetExitCodeProcess(process, &code) != 0 && code != STILL_ACTIVE;
	::CloseHandle(process);
	return gone;
}

// files carry access lists here, which a test cannot narrow with std::filesystem::permissions
bool permission_bits_apply() { return false; }

// the current user's sid, in `buffer`
PSID current_user(std::span<std::byte> buffer){
	HANDLE token = nullptr;
	DWORD size = 0;
	const bool ok =
		::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token) != 0 &&
		::GetTokenInformation(token, TokenUser, buffer.data(), static_cast<DWORD>(buffer.size()), &size) != 0;
	::CloseHandle(token);
	return ok ? static_cast<TOKEN_USER *>(static_cast<void *>(buffer.data()))->User.Sid : nullptr;
}

bool owner_only(const std::filesystem::path &path){
	PACL dacl = nullptr;
	PSECURITY_DESCRIPTOR descriptor = nullptr;
	if (::GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
	                            &dacl, nullptr, &descriptor) != ERROR_SUCCESS){
		return false;
	}
	SECURITY_DESCRIPTOR_CONTROL control = 0;
	DWORD revision = 0;
	ACL_SIZE_INFORMATION size{};
	void *ace = nullptr;
	alignas(TOKEN_USER) std::array<std::byte, sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE> user{};
	const PSID self = current_user(user);
	const bool only = ::GetSecurityDescriptorControl(descriptor, &control, &revision) != 0 &&
	                  (control & SE_DACL_PROTECTED) != 0 && dacl != nullptr &&
	                  ::GetAclInformation(dacl, &size, sizeof(size), AclSizeInformation) != 0 &&
	                  size.AceCount == 1 && ::GetAce(dacl, 0, &ace) != 0 &&
	                  static_cast<ACE_HEADER *>(ace)->AceType == ACCESS_ALLOWED_ACE_TYPE && self != nullptr &&
	                  ::EqualSid(&static_cast<ACCESS_ALLOWED_ACE *>(ace)->SidStart, self) != 0;
	::LocalFree(descriptor);
	return only;
}

}  // namespace gfs::test
