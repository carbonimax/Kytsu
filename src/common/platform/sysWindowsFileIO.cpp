#include "common/common.h"

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
// #error "KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS"
#else

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // IWYU pragma: keep

#include "common/logging/log.h"
#include "common/platform/sysFileIO.h"
#include "common/stringUtils.h"

#include <cerrno>

// NOLINTNEXTLINE(readability-identifier-naming)
struct sys_file_t {
	HANDLE handle;
};

// IWYU pragma: no_include <fileapi.h>
// IWYU pragma: no_include <handleapi.h>
// IWYU pragma: no_include <minwinbase.h>
// IWYU pragma: no_include <minwindef.h>
// IWYU pragma: no_include <winbase.h>

constexpr DWORD FILE_SHARE_POSIX  = static_cast<DWORD>(FILE_SHARE_READ) |
                                    static_cast<DWORD>(FILE_SHARE_WRITE) |
                                    static_cast<DWORD>(FILE_SHARE_DELETE);
constexpr DWORD READ_WRITE_DELETE = static_cast<DWORD>(GENERIC_READ) |
                                    static_cast<DWORD>(GENERIC_WRITE) | static_cast<DWORD>(DELETE);

// ReadFile and WriteFile do not report a fault in the caller's buffer with a single code: the cached
// fast path returns ERROR_NOACCESS, while a transfer that the file system serves through an IRP (cold
// cache, page locking) can return ERROR_INVALID_USER_BUFFER or a quota error instead.
static bool IsBufferFaultError(DWORD native_error) {
	switch (native_error) {
		case ERROR_NOACCESS:
		case ERROR_INVALID_USER_BUFFER:
		case ERROR_INVALID_ADDRESS:
		case ERROR_WORKING_SET_QUOTA:
		case ERROR_NOT_ENOUGH_QUOTA: return true;
		default: return false;
	}
}

constexpr DWORD PAGE_ANY_WRITABLE = static_cast<DWORD>(PAGE_READWRITE) | static_cast<DWORD>(PAGE_WRITECOPY) |
                                    static_cast<DWORD>(PAGE_EXECUTE_READWRITE) |
                                    static_cast<DWORD>(PAGE_EXECUTE_WRITECOPY);
constexpr DWORD PAGE_ANY_READABLE = PAGE_ANY_WRITABLE | static_cast<DWORD>(PAGE_READONLY) |
                                    static_cast<DWORD>(PAGE_EXECUTE_READ);

// True when [data, data + size) contains a page without any of the `allowed` protections: a store
// (PAGE_ANY_WRITABLE) or a load (PAGE_ANY_READABLE) there would fault.
static bool HasFaultingPage(const void* data, uint32_t size, DWORD allowed) {
	auto       address = reinterpret_cast<uintptr_t>(data);
	const auto end     = address + size;
	while (address < end) {
		MEMORY_BASIC_INFORMATION info {};
		if (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)) == 0) {
			return true;
		}
		if (info.State != MEM_COMMIT || (info.Protect & allowed) == 0 ||
		    (info.Protect & PAGE_GUARD) != 0) {
			return true;
		}
		address = reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize;
	}
	return false;
}

void SysFileRead(void* data, uint32_t size, sys_file_t& f, uint32_t* bytes_read, int* error) {
	if (error != nullptr) {
		*error = 0;
	}
	DWORD      r  = 0;
	const bool ok = ReadFile(f.handle, data, size, &r, nullptr) != 0;
	if (!ok && error != nullptr) {
		const auto native_error = GetLastError();
		const bool buffer_fault =
		    native_error != ERROR_HANDLE_EOF &&
		    (IsBufferFaultError(native_error) ||
		     HasFaultingPage(static_cast<const uint8_t*>(data) + r, size - r, PAGE_ANY_WRITABLE));
		*error = buffer_fault ? EFAULT : EIO;
		LOGF("FILE read error: native=%u size=%u got=%u -> %s\n", static_cast<uint32_t>(native_error),
		     size, static_cast<uint32_t>(r), buffer_fault ? "EFAULT" : "EIO");
	}
	if (bytes_read != nullptr) {
		*bytes_read = r;
	}
}

void SysFileWrite(const void* data, uint32_t size, sys_file_t& f, uint32_t* bytes_written, int* error) {
	if (error != nullptr) {
		*error = 0;
	}
	DWORD      w  = 0;
	const bool ok = WriteFile(f.handle, data, size, &w, nullptr) != 0;
	if (!ok && error != nullptr) {
		const auto native_error = GetLastError();
		if (native_error == ERROR_DISK_FULL || native_error == ERROR_HANDLE_DISK_FULL) {
			*error = ENOSPC;
		} else if (IsBufferFaultError(native_error) ||
		           HasFaultingPage(static_cast<const uint8_t*>(data) + w, size - w, PAGE_ANY_READABLE)) {
			*error = EFAULT;
		} else {
			*error = EIO;
		}
		LOGF("FILE write error: native=%u size=%u put=%u errno=%d\n", static_cast<uint32_t>(native_error),
		     size, static_cast<uint32_t>(w), *error);
	}
	if (bytes_written != nullptr) {
		*bytes_written = w;
	}
}

// Win32 rejects plain paths of MAX_PATH (260) characters or more, and directory names from 248,
// unless long paths are enabled system-wide. Extended-length paths ("\\?\") have no such limit
// but are passed to the file system unparsed, so they must already be absolute and normalized.
static std::wstring HostPath(const std::filesystem::path& path) {
	constexpr size_t MAX_PLAIN_PATH = 248;

	const auto& native = path.native();
	if (native.size() < MAX_PLAIN_PATH || native.starts_with(L"\\\\?\\") ||
	    native.starts_with(L"\\\\.\\")) {
		return native;
	}

	std::wstring full(native.size() + MAX_PATH, L'\0');
	for (;;) {
		const DWORD size =
		    GetFullPathNameW(native.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
		if (size == 0) {
			return native;
		}
		if (size < full.size()) {
			full.resize(size);
			break;
		}
		full.resize(size);
	}

	if (full.starts_with(L"\\\\")) {
		return L"\\\\?\\UNC" + full.substr(1);
	}
	return L"\\\\?\\" + full;
}

static sys_file_t* OpenHostFile(const std::filesystem::path& file_name, DWORD access,
                                DWORD disposition) {
	HANDLE handle = CreateFileW(HostPath(file_name).c_str(), access, FILE_SHARE_POSIX, nullptr,
	                            disposition, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		return nullptr;
	}
	return new sys_file_t {handle};
}

sys_file_t* SysFileCreate(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, READ_WRITE_DELETE, CREATE_ALWAYS);
}

sys_file_t* SysFileOpenR(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, GENERIC_READ, OPEN_EXISTING);
}

sys_file_t* SysFileOpenW(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, static_cast<DWORD>(GENERIC_WRITE) | static_cast<DWORD>(DELETE),
	                    OPEN_EXISTING);
}

sys_file_t* SysFileOpenRw(const std::filesystem::path& file_name) {
	return OpenHostFile(file_name, READ_WRITE_DELETE, OPEN_EXISTING);
}

void SysFileClose(sys_file_t* f) {
	CloseHandle(f->handle);
	delete f;
}

uint64_t SysFileSize(sys_file_t& f) {
	LARGE_INTEGER s;
	GetFileSizeEx(f.handle, &s);
	return s.QuadPart;
}

bool SysFileGetInfo(const std::filesystem::path& name, bool* is_file, uint64_t* size) {
	const bool directory_path = !name.empty() && !name.has_filename() && name != name.root_path();
	WIN32_FILE_ATTRIBUTE_DATA info {};
	if (GetFileAttributesExW(HostPath(directory_path ? name.parent_path() : name).c_str(),
	                         GetFileExInfoStandard, &info) == 0) {
		return false;
	}
	const bool file = (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
	if (directory_path && file) {
		return false;
	}
	*is_file = file;
	*size = *is_file ? ((static_cast<uint64_t>(info.nFileSizeHigh) << 32u) | info.nFileSizeLow) : 0;
	return true;
}

bool SysFileTruncate(sys_file_t& f, uint64_t size) {
	LARGE_INTEGER s {};
	LARGE_INTEGER r {};
	s.QuadPart = 0;
	SetFilePointerEx(f.handle, s, &r, FILE_CURRENT);
	s.QuadPart = static_cast<LONGLONG>(size);
	const bool ok =
	    (SetFilePointerEx(f.handle, s, nullptr, FILE_BEGIN) != 0 && SetEndOfFile(f.handle) != 0);
	SetFilePointerEx(f.handle, r, nullptr, FILE_BEGIN);
	return ok;
}

bool SysFileUnlink(sys_file_t& f, const std::filesystem::path& name) {
	FILE_DISPOSITION_INFO info {};
	info.DeleteFile = TRUE;
	if (SetFileInformationByHandle(f.handle, FileDispositionInfo, &info, sizeof(info)) != 0) {
		return true;
	}

	return SysFileDeleteFile(name);
}

bool SysFileSeek(sys_file_t& f, uint64_t offset) {
	LARGE_INTEGER s;
	s.QuadPart = static_cast<LONGLONG>(offset);
	return SetFilePointerEx(f.handle, s, nullptr, FILE_BEGIN) != 0;
}

uint64_t SysFileTell(sys_file_t& f) {
	LARGE_INTEGER s {};
	LARGE_INTEGER r {};
	s.QuadPart = 0;
	SetFilePointerEx(f.handle, s, &r, FILE_CURRENT);
	return r.QuadPart;
}

bool SysFileCreateDirectory(const std::filesystem::path& path) {
	return CreateDirectoryW(HostPath(path).c_str(), nullptr) != 0;
}

bool SysFileDeleteFile(const std::filesystem::path& name) {
	return DeleteFileW(HostPath(name).c_str()) != 0;
}

bool SysFileFlush(sys_file_t& f) {
	return FlushFileBuffers(f.handle) != 0;
}

SysFileTimeStruct SysFileGetLastWriteTimeUtc(const std::filesystem::path& name) {
	SysFileTimeStruct a {};
	SysFileTimeStruct w {};
	SysFileGetLastAccessAndWriteTimeUtc(name, a, w);
	return w;
}

void SysFileGetLastAccessAndWriteTimeUtc(const std::filesystem::path& name, SysFileTimeStruct& a,
                                         SysFileTimeStruct& w) {
	// A backup-semantics handle follows symbolic links (GetFileAttributesExW would report the
	// link itself) and can also open directories, whose timestamps the guest reads too.
	const HANDLE handle = CreateFileW(HostPath(name).c_str(), GENERIC_READ, FILE_SHARE_POSIX, nullptr,
	                                  OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		a.is_invalid = w.is_invalid = true;
		return;
	}
	a.is_invalid = w.is_invalid = (GetFileTime(handle, nullptr, &a.time, &w.time) == 0);
	CloseHandle(handle);
}

void SysFileGetLastAccessAndWriteTimeUtc(sys_file_t& f, SysFileTimeStruct& a,
                                         SysFileTimeStruct& w) {
	a.is_invalid = w.is_invalid = (GetFileTime(f.handle, nullptr, &a.time, &w.time) == 0);
}

void SysFileGetDents(const std::filesystem::path& path, std::vector<sys_dir_entry_t>& out) {
	const auto pattern = path / L"*";

	WIN32_FIND_DATAW data {};
	HANDLE           h = FindFirstFileW(HostPath(pattern).c_str(), &data);

	if (h == INVALID_HANDLE_VALUE) {
		return;
	}

	do {
		std::filesystem::path file_name(data.cFileName);

		sys_dir_entry_t r {};

		r.is_file = ((data.dwFileAttributes & static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY)) == 0u);
		r.name    = Common::PathToString(file_name);

		out.push_back(std::move(r));

	} while (FindNextFileW(h, &data) != 0);

	FindClose(h);
}

bool SysFileRenameFile(const std::filesystem::path& src, const std::filesystem::path& dst) {
	return MoveFileW(HostPath(src).c_str(), HostPath(dst).c_str()) != 0;
}

#endif
