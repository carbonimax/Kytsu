#include "kernel/fileSystem.h"
#include "kernel/syncTrace.h"
#include "kernel/ioStats.h"
#include "graphics/host_gpu/renderer/mipStats.h"

#include <functional>

#include "common/archive.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "kernel/descriptors.h"
#include "kernel/memory.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "libs/network.h"
#include "libs/saveDataMountSlots.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <optional>
#include <random>
#include <string_view>
#include <system_error>
#include <string>
#include <vector>
#include <array>
#include <memory>
#include <mutex>
#include <new>

#if defined(__APPLE__) && defined(KYTY_FEX_GUEST)
#include "common/platform/sysTimer.h"
#include <cerrno>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(O_NOFOLLOW_ANY) && defined(O_RESOLVE_BENEATH) && defined(AT_SYMLINK_NOFOLLOW_ANY) && defined(AT_RESOLVE_BENEATH)
#define KYTY_FEX_HOST_FS 1
#endif
#endif

namespace Libs::AprShared { void RetireGuestFiles(); }

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#include <windows.h> // IWYU pragma: keep
#include <winternl.h>
// common/file.h declares members with these names and removes the aliases before doing so;
// including windows.h afterwards would put them back.
#ifdef CreateDirectory
#undef CreateDirectory
#endif
#ifdef DeleteFile
#undef DeleteFile
#endif
#else
#include <sys/time.h>
#endif

namespace Libs::LibKernel::FileSystem {

LIB_NAME("libkernel", "libkernel");

using Descriptors::DESCRIPTOR_MIN;
constexpr uint64_t DIR_BLOCK_SIZE = 512;

enum class SpecialFile {
	None,
	Random,
};

#if defined(KYTY_FEX_HOST_FS)
struct GuestRoot {
	int fd = -1;
	int open_error = 0;
	std::atomic<bool> live {true};
	bool private_save = false;
	~GuestRoot() { if (fd >= 0) ::close(fd); }
};
struct GuestDescriptor {
	int host = -1;
	uint64_t offset = 0;
	bool reading = false;
	bool random = false;
	bool readable = true;
	bool writable = false;
	bool append = false;
	std::shared_ptr<GuestRoot> root;
	std::optional<std::vector<uint8_t>> directory;
	std::mutex directory_mutex;
	~GuestDescriptor() { if (host >= 0) ::close(host); }
};
struct ReadOnlyFile {
	std::shared_ptr<GuestDescriptor> descriptor;
	uint64_t size = 0;
};
static std::recursive_mutex g_guest_fs_lifecycle;
// Mount writers must not wait on descriptor reads that call back into guest memory.
// When both lifecycle locks are needed, take the descriptor lock first.
static std::mutex g_guest_fs_mount_lifecycle;
#endif

class MountPoints {
public:
	struct MountPair {
		std::filesystem::path dir;
		std::filesystem::path real_dir; // dir with every host link followed
		std::string           point;
		std::shared_ptr<Common::ArchiveReader> archive;
		bool                                   read_only;
#if defined(KYTY_FEX_HOST_FS)
		std::shared_ptr<GuestRoot> root;
#endif
	};

	MountPoints() { EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread()); }
	virtual ~MountPoints() {
#if defined(KYTY_FEX_HOST_FS)
		RetireRoots();
#endif
	}

	KYTY_CLASS_NO_COPY(MountPoints);

	bool Mount(const std::filesystem::path& folder, const std::string& point, bool read_only, bool private_save = false, int verified_fd = -1);
	void Umount(const std::string& folder_or_point);

	[[nodiscard]] std::filesystem::path ResolvePath(std::string_view mounted_name,
	                                                bool*            read_only = nullptr);
	[[nodiscard]] bool                  IsMountPoint(const std::string& point);
#if defined(KYTY_FEX_HOST_FS)
	void RetireRoots() { Common::LockGuard lock(m_mutex); for (const auto& p: m_mount_pairs) if (p.root) p.root->live.store(false,std::memory_order_release); }
	std::shared_ptr<GuestRoot> PinRoot(const std::string& point) { Common::LockGuard lock(m_mutex); for (const auto& p: m_mount_pairs) if (p.point == point) return p.root; return {}; }
	bool MountedGuest(const std::string& path) { Common::LockGuard lock(m_mutex); const auto fixed = Common::FixDirectorySlash(path); for (const auto& p: m_mount_pairs) if (fixed.starts_with(p.point)) return true; return false; }
#endif

private:
	std::vector<MountPair> m_mount_pairs;
	Common::Mutex          m_mutex;
};

struct File {
	Common::File                        f;
#if defined(KYTY_FEX_HOST_FS)
	std::shared_ptr<GuestDescriptor> guest_descriptor;
#endif
	std::string                         name;
	std::filesystem::path               real_name;
	std::atomic_bool                    opened;
	std::atomic_bool                    directory;
	std::atomic_bool                    readable;
	std::atomic_bool                    writable;
	std::atomic_bool                    append;
	std::atomic_bool                    sync_writes;
	std::atomic_bool                    close_on_exec;
	SpecialFile                         special;
	Common::Mutex                       mutex;
	std::vector<uint8_t>                dirents;
	uint64_t                            dents_offset;
};

class FileDescriptors {
public:
	FileDescriptors() { EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread()); }
	virtual ~FileDescriptors() = default;

	KYTY_CLASS_NO_COPY(FileDescriptors);

	// A file is closed when its last reference goes: a call that still uses it keeps it open after
	// its descriptor is closed, as on FreeBSD. A descriptor still being opened is not found.
	int                   CreateDescriptor(std::shared_ptr<File> file);
	void                  DeleteDescriptor(int d);
	std::shared_ptr<File> GetFile(int d);
	std::shared_ptr<File> GetFile(const std::filesystem::path& real_name);
	std::shared_ptr<File> TakeFile(int d); // Also releases the descriptor.
	void                  CloseAll();
#if defined(KYTY_FEX_HOST_FS)
	int AdoptGuest(std::shared_ptr<GuestDescriptor> descriptor);
	int64_t SeekGuest(int descriptor,int64_t offset,int whence);
	KernelResult FindDirectory(int descriptor, std::shared_ptr<GuestDescriptor>* out,bool allow_regular=false);
#if defined(KYTY_FEX_GUEST)
	ReadResult ReadFex(int descriptor, uint64_t count, GuestValidate validate, GuestCopy copy, void* context,const uint64_t* position,PrepareGuest prepare,bool fiber_active);
#endif
#if defined(KYTY_FEX_GUEST)
	CloseResult CloseGuest(int descriptor,bool fiber_active,bool legacy_regular);
#endif
#endif

private:
	std::shared_ptr<File> FindLocked(int d) const;

	std::vector<std::shared_ptr<File>> m_files;
	Common::Mutex                      m_mutex;
};

static MountPoints*     g_mount_points = nullptr;
static FileDescriptors* g_files        = nullptr;

static bool IsRandomDevice(const std::string& path) {
	return path == "/dev/random" || path == "/dev/urandom";
}

// POSIX reports ENOTDIR when a path walks through a file ("file/child"); Windows reports
// ERROR_PATH_NOT_FOUND, which std::filesystem maps to no_such_file_or_directory.
static bool HasNonDirectoryAncestor(const std::filesystem::path& path) {
	for (auto parent = path.parent_path(); !parent.empty() && parent != parent.parent_path();
	     parent = parent.parent_path()) {
		std::error_code error;
		const auto      status = std::filesystem::status(parent, error);
		if (!error && std::filesystem::exists(status)) {
			return !std::filesystem::is_directory(status);
		}
	}
	return false;
}

static void FillRandomBuffer(void* buf, size_t nbytes) {
	auto*              out = reinterpret_cast<uint8_t*>(buf);
	std::random_device random;

	// All 32 bits of each draw, not 8: a draw can cost thousands of cycles (RDSEED on some hosts).
	for (size_t i = 0; i < nbytes; i += 4) {
		const uint32_t value = random();
		std::memcpy(out + i, &value, std::min<size_t>(4, nbytes - i));
	}
}

// Without times (directories, devices) the current time is reported.
static void SetStatTimes(FileStat* stat, std::optional<Common::File::Times> times) {
	if (!times) {
		const int64_t now =
		    std::chrono::nanoseconds(std::chrono::system_clock::now().time_since_epoch()).count();
		times = {now, now};
	}
	constexpr int64_t NANOS_PER_SEC = 1000000000;
	// Truncating division rounds negative values toward zero, so normalize the remainder.
	const auto split = [](int64_t nanos) {
		auto seconds     = nanos / NANOS_PER_SEC;
		auto nanoseconds = nanos % NANOS_PER_SEC;
		if (nanoseconds < 0) {
			--seconds;
			nanoseconds += NANOS_PER_SEC;
		}
		return KernelTimespec {seconds, nanoseconds};
	};
	stat->st_atim     = split(times->access_ns);
	stat->st_mtim     = split(times->write_ns);
	stat->st_ctim     = stat->st_atim;
	stat->st_birthtim = stat->st_mtim;
}

// Directories report a 64 KiB st_blksize; games size one whole-directory getdents from it.
static void SetStatSize(FileStat* stat, uint64_t size, bool directory) {
	stat->st_size    = static_cast<int64_t>(size);
	stat->st_blksize = directory ? 0x10000 : 512;
	stat->st_blocks  = static_cast<int64_t>((size + 511) / 512);
}

static uint64_t AlignDown(uint64_t value, uint64_t alignment) {
	return (alignment != 0 ? value & ~(alignment - 1) : value);
}

static uint64_t AlignUp(uint64_t value, uint64_t alignment) {
	return (alignment != 0 ? (value + alignment - 1) & ~(alignment - 1) : value);
}

#if defined(KYTY_FEX_HOST_FS)
static void FillDirectoryStat(FileStat& stat, size_t bytes) {
	stat.st_mode = 0040777u;
	stat.st_size = static_cast<int64_t>(bytes);
	stat.st_blksize = DIR_BLOCK_SIZE;
	stat.st_blocks = stat.st_size / DIR_BLOCK_SIZE;
}
#endif

static std::vector<uint8_t> PackDirents(const std::vector<Common::File::DirEntry>& entries) {
	std::vector<uint8_t> dirents;
	uint64_t             offset             = 0;
	uint64_t             last_reclen_offset = 0;
	for (const auto& entry: entries) {
		const auto& name = entry.name;
		EXIT_NOT_IMPLEMENTED(name.size() > 255);
		const auto reclen = AlignUp(8 + name.size() + 1, 4);
		if (offset + reclen > dirents.size()) {
			if (!dirents.empty()) {
				auto* last_reclen =
				    reinterpret_cast<uint16_t*>(dirents.data() + last_reclen_offset);
				*last_reclen += static_cast<uint16_t>(dirents.size() - offset);
			}
			offset = dirents.size();
			dirents.resize(offset + DIR_BLOCK_SIZE);
		}
		*reinterpret_cast<uint32_t*>(dirents.data() + offset) =
		    static_cast<uint32_t>(std::hash<std::string_view> {}(name));
		*reinterpret_cast<uint16_t*>(dirents.data() + offset + 4) = static_cast<uint16_t>(reclen);
		dirents[offset + 6]                                       = entry.is_file ? 8 : 4;
		dirents[offset + 7] = static_cast<uint8_t>(name.size());
		memcpy(dirents.data() + offset + 8, name.c_str(), name.size() + 1);
		last_reclen_offset = offset + 4;
		offset += reclen;
	}
	if (!dirents.empty()) {
		auto* last_reclen = reinterpret_cast<uint16_t*>(dirents.data() + last_reclen_offset);
		*last_reclen += static_cast<uint16_t>(dirents.size() - offset);
	}
	return dirents;
}

// Lists a host directory with the names the guest created, undoing EncodeHostFilename.
static std::vector<Common::File::DirEntry> GetGuestDirEntries(const std::filesystem::path& path) {
	auto entries = Common::File::GetDirEntries(path);
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	if (!Common::IsArchivePath(path)) {
		for (auto& entry: entries) {
			entry.name = DecodeHostFilename(entry.name);
		}
	}
#endif
	return entries;
}

static uint64_t ReadDirectory(File* file, void* buf, uint64_t count) {
	const auto remaining =
	    file->dents_offset < file->dirents.size() ? file->dirents.size() - file->dents_offset : 0;
	const auto bytes = std::min(count, remaining);
	if (bytes != 0) {
		Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buf), bytes);
		memcpy(buf, file->dirents.data() + file->dents_offset, bytes);
		file->dents_offset += bytes;
	}
	return bytes;
}

static int PosixToKernel(int posix_errno) {
	return KERNEL_ERROR_UNKNOWN + posix_errno;
}

int FileDescriptors::CreateDescriptor(std::shared_ptr<File> file) {
	Common::LockGuard lock(m_mutex);

	const int  d     = Descriptors::Allocate();
	const auto index = static_cast<size_t>(d - DESCRIPTOR_MIN);
	if (index >= m_files.size()) {
		m_files.resize(index + 1);
	}
	m_files[index] = std::move(file);
	return d;
}

void FileDescriptors::DeleteDescriptor(int d) {
	Common::LockGuard lock(m_mutex);

	auto index = static_cast<size_t>(d - DESCRIPTOR_MIN);

	EXIT_IF(index >= m_files.size());
	EXIT_IF(m_files[index] == nullptr);
	EXIT_IF(m_files[index]->opened);

	m_files[index].reset();
	Descriptors::Release(d);
}

std::shared_ptr<File> FileDescriptors::FindLocked(int d) const {
	const auto index = static_cast<size_t>(d - DESCRIPTOR_MIN);

	if (index >= m_files.size() || m_files[index] == nullptr || !m_files[index]->opened) {
		return nullptr;
	}

#if defined(KYTY_FEX_HOST_FS)
	// Private descriptors cannot enter native file operations without their authority.
	if (m_files[index]->guest_descriptor) return nullptr;
#endif

	return m_files[index];
}

std::shared_ptr<File> FileDescriptors::GetFile(int d) {
	Common::LockGuard lock(m_mutex);

	return FindLocked(d);
}

std::shared_ptr<File> FileDescriptors::TakeFile(int d) {
	Common::LockGuard lock(m_mutex);

	auto file = FindLocked(d);
	if (file != nullptr) {
		m_files[static_cast<size_t>(d - DESCRIPTOR_MIN)].reset();
		Descriptors::Release(d);
	}
	return file;
}

std::shared_ptr<File> FileDescriptors::GetFile(const std::filesystem::path& real_name) {
	Common::LockGuard lock(m_mutex);

	for (const auto& f: m_files) {
#if defined(KYTY_FEX_HOST_FS)
		if (f != nullptr && f->guest_descriptor) continue;
#endif
		if (f != nullptr && f->opened && f->real_name == real_name) {
			return f;
		}
	}

	return nullptr;
}

void FileDescriptors::CloseAll() {
	Common::LockGuard lock(m_mutex);

	for (size_t index=0; index<m_files.size(); ++index) {
		if (!m_files[index]) continue;
		m_files[index].reset();
		Descriptors::Release(int(index)+DESCRIPTOR_MIN);
	}
}

#if defined(KYTY_FEX_HOST_FS)
static bool SaveMountName(std::string_view name) {
	if (!name.starts_with("/savedata")) return false;
	name.remove_prefix(sizeof("/savedata") - 1);
	if (name.empty() || (name.size() > 1 && name.front() == '0')) return false;
	size_t slot = 0;
	const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), slot);
	return error == std::errc{} && end == name.data() + name.size() && slot < SaveData::SaveDataMountSlots::COUNT;
}

static constexpr int SAVE_OPEN_CONFINEMENT = O_CLOEXEC | O_NOFOLLOW_ANY | O_RESOLVE_BENEATH;
static constexpr int SAVE_LOOKUP_CONFINEMENT = AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH;
static constexpr char SAVE_ROOT_RETIRED[] = "KERNEL_SAVE_ROOT_RETIRED";
#endif

bool MountPoints::Mount(const std::filesystem::path& folder, const std::string& point, bool read_only, bool private_save, int verified_fd) {
	Common::LockGuard lock(m_mutex);
	const auto point_str = Common::FixDirectorySlash(point);
	MountPair p;
	std::error_code ec;
	p.dir = folder;
	p.real_dir = std::filesystem::weakly_canonical(folder, ec);
	p.point = point_str;
#if defined(KYTY_FEX_HOST_FS)
	if (private_save) {
		std::error_code error;
		const auto cwd = std::filesystem::current_path(error);
		if (error || !SaveMountName(point)) return false;
		const auto relative = folder.lexically_relative(cwd);
		if (relative.empty() || *relative.begin() != "_SaveData" || relative == "_SaveData" ||
		    std::ranges::any_of(relative, [](const auto& part) { return part.empty() || part == "." || part == ".."; })) return false;
		GuestRoot working_directory;
		working_directory.fd = ::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (working_directory.fd < 0) return false;
		p.root = std::make_shared<GuestRoot>();
		p.root->fd = ::openat(working_directory.fd, relative.c_str(), O_RDONLY | O_DIRECTORY | SAVE_OPEN_CONFINEMENT);
		if (p.root->fd < 0) return false;
		if (verified_fd >= 0) {
			struct stat opened {}, verified {};
			if (::fstat(p.root->fd, &opened) != 0 || ::fstat(verified_fd, &verified) != 0 ||
			    opened.st_dev != verified.st_dev || opened.st_ino != verified.st_ino) return false;
		}
		p.root->private_save = true;
	}
#else
	(void)verified_fd;
	if (private_save) return false;
#endif
	Umount(point_str);
	if (!private_save) p.archive = Common::OpenArchive(folder);
	p.read_only = read_only || (!private_save && Common::IsArchivePath(folder));
#if defined(KYTY_FEX_HOST_FS)
	// The private ARM64 frontend mounts this directory relative to its run directory.
	const bool private_temp = p.point == "/temp0/" && folder == "_TempData" && !p.read_only;
	if (p.point == "/app0/" || p.point == "/download0/" || private_temp) {
		p.root = std::make_shared<GuestRoot>();
		if (!p.archive) {
			p.root->fd = ::open(folder.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW_ANY);
			if (p.root->fd < 0) p.root->open_error = errno;
		}
		// /temp0 is writable like a save mount: its file operations take the confined save paths.
		p.root->private_save = private_temp && p.root->fd >= 0;
	}
#endif
	m_mount_pairs.push_back(std::move(p));
	return true;
}

void MountPoints::Umount(const std::string& folder_or_point) {
	Common::LockGuard lock(m_mutex);

	auto folder_or_point_str = Common::FixDirectorySlash(folder_or_point);

	const auto it = std::find_if(
	    m_mount_pairs.begin(), m_mount_pairs.end(), [&folder_or_point_str](const MountPair& p) {
		    return Common::FixDirectorySlash(Common::PathToGenericString(p.dir)) == folder_or_point_str ||
		           p.point == folder_or_point_str;
	    });
	if (it != m_mount_pairs.end()) {
#if defined(KYTY_FEX_HOST_FS)
		if (it->root) it->root->live.store(false,std::memory_order_release);
#endif
		m_mount_pairs.erase(it);
	}
}

// Guests join mount points and names with extra slashes (e.g. "/addcont0//file"). Resolve
// dot segments in the guest namespace so parent traversal cannot cross a mount boundary:
// ".." at the guest root stays at the root, which no mount matches.
static std::string NormalizeGuestPath(std::string_view mounted_name) {
	const std::string normalized = Common::FixFilenameSlash(mounted_name);
	const bool        absolute   = !normalized.empty() && normalized[0] == '/';
	const bool        trailing   = !normalized.empty() && normalized.back() == '/';
	std::vector<std::string_view> components;
	for (size_t pos = 0; pos < normalized.size();) {
		while (pos < normalized.size() && normalized[pos] == '/') {
			++pos;
		}
		const size_t start = pos;
		while (pos < normalized.size() && normalized[pos] != '/') {
			++pos;
		}
		const std::string_view component(normalized.data() + start, pos - start);
		if (component.empty() || component == ".") {
			continue;
		}
		if (component == "..") {
			if (!components.empty()) {
				components.pop_back();
			}
			continue;
		}
		components.push_back(component);
	}
	std::string result = absolute ? "/" : "";
	for (size_t i = 0; i < components.size(); ++i) {
		if (i != 0) {
			result.push_back('/');
		}
		result.append(components[i]);
	}
	if (trailing && !result.empty() && result.back() != '/') {
		result.push_back('/');
	}
	return result;
}

bool MountPoints::IsMountPoint(const std::string& point) {
	Common::LockGuard lock(m_mutex);

	return std::ranges::any_of(m_mount_pairs,
	                           [&point](const MountPair& p) { return p.point == point; });
}

#if KYTY_PLATFORM != KYTY_PLATFORM_WINDOWS
// Resolve guest paths case-insensitively on case-sensitive hosts.
static std::filesystem::path ResolvePathIgnoringCase(const std::filesystem::path& path) {
	std::error_code ec;
	if (std::filesystem::exists(path, ec)) {
		return path;
	}

	// Preserve unmatched components for the caller's ENOENT path.
	std::filesystem::path resolved =
	    path.has_root_path() ? path.root_path() : std::filesystem::path(".");
	bool matched = true;

	for (const auto& component: path.relative_path()) {
		if (component.empty()) {
			continue;
		}

		auto candidate = resolved / component;
		if (!matched || std::filesystem::exists(candidate, ec)) {
			resolved = std::move(candidate);
			continue;
		}

		bool found = false;
		for (std::filesystem::directory_iterator entry(resolved, ec), end; entry != end;
		     entry.increment(ec)) {
			if (ec) {
				break;
			}
			if (Common::EqualNoCase(entry->path().filename().string(), component.string())) {
				resolved = entry->path();
				found    = true;
				break;
			}
		}

		if (!found) {
			resolved = std::move(candidate);
			matched  = false;
		}
	}

	return resolved;
}
#endif

static bool IsHostForbiddenFilenameCharacter(unsigned char ch) {
	constexpr std::string_view Forbidden = "<>:\"|?*";
	return (ch != 0 && ch < 0x20) ||
	       Forbidden.find(static_cast<char>(ch)) != std::string_view::npos;
}

// Characters EncodeHostFilename may store as %XX: forbidden ones, a '%' that would otherwise read
// as an escape, and a trailing '.' or ' ' that Windows would strip from a path component.
static bool IsHostEscapedCharacter(unsigned char ch) {
	return IsHostForbiddenFilenameCharacter(ch) || ch == '%' || ch == '.' || ch == ' ';
}

static int HexDigitValue(char ch) {
	if (ch >= '0' && ch <= '9') {
		return ch - '0';
	}
	if (ch >= 'A' && ch <= 'F') {
		return ch - 'A' + 10;
	}
	if (ch >= 'a' && ch <= 'f') {
		return ch - 'a' + 10;
	}
	return -1;
}

// Returns the character that the escape at text[pos] stands for, or -1 if there is none there.
// Hex digits match in either case because NTFS compares names case-insensitively.
static int DecodeHostEscape(std::string_view text, size_t pos) {
	if (text[pos] != '%' || pos + 2 >= text.size()) {
		return -1;
	}
	const int high = HexDigitValue(text[pos + 1]);
	const int low  = HexDigitValue(text[pos + 2]);
	if (high < 0 || low < 0) {
		return -1;
	}
	const auto ch = static_cast<unsigned char>((high << 4) | low);
	return IsHostEscapedCharacter(ch) ? ch : -1;
}

std::string EncodeHostFilename(std::string_view guest_name) {
	constexpr char Hex[] = "0123456789ABCDEF";

	std::string out;
	out.reserve(guest_name.size());
	size_t component_begin = 0;
	for (size_t i = 0; i < guest_name.size(); i++) {
		const auto ch     = static_cast<unsigned char>(guest_name[i]);
		bool       escape = IsHostForbiddenFilenameCharacter(ch);
		if (ch == '%') {
			escape = DecodeHostEscape(guest_name, i) >= 0;
		} else if (ch == '.' || ch == ' ') {
			const bool component_end = i + 1 == guest_name.size() || guest_name[i + 1] == '/';
			const auto component     = guest_name.substr(component_begin, i + 1 - component_begin);
			escape                   = component_end && component != "." && component != "..";
		} else if (ch == '/') {
			component_begin = i + 1;
		}

		if (escape) {
			out += '%';
			out += Hex[ch >> 4u];
			out += Hex[ch & 0xfu];
		} else {
			out += static_cast<char>(ch);
		}
	}
	return out;
}

std::string DecodeHostFilename(std::string_view host_name) {
	std::string out;
	out.reserve(host_name.size());
	for (size_t i = 0; i < host_name.size(); i++) {
		if (const int ch = DecodeHostEscape(host_name, i); ch >= 0) {
			out += static_cast<char>(ch);
			i += 2;
		} else {
			out += host_name[i];
		}
	}
	return out;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// Whether one query proves that path is below dir without any link on the way, up to its first
// missing part. False means "not proven". Nothing is remembered, so later links are seen.
static bool IsBelowWithoutLinks(const std::filesystem::path& dir, const std::filesystem::path& path) {
	struct NetworkOpenInformation { // FILE_NETWORK_OPEN_INFORMATION
		LARGE_INTEGER times_and_sizes[6];
		ULONG         attributes;
		ULONG         reserved;
	};
	using QueryFunc = NTSTATUS(NTAPI*)(const OBJECT_ATTRIBUTES*, NetworkOpenInformation*);
	static const auto query = reinterpret_cast<QueryFunc>(
	    ::GetProcAddress(::GetModuleHandleW(L"ntdll.dll"), "NtQueryFullAttributesFile"));
	constexpr ULONG DontReparse  = 0x1000; // OBJ_DONT_REPARSE: fail on a path that goes through a link.
	constexpr auto  NameNotFound = static_cast<NTSTATUS>(0xc0000034);
	constexpr auto  PathNotFound = static_cast<NTSTATUS>(0xc000003a);

	// The names Win32 opens: absolute, and elsewhere when a name stands for a device such as NUL.
	const auto full_name = [](const std::filesystem::path& name) {
		std::array<wchar_t, 1024> buffer; // NOLINT: filled below
		const auto length = ::GetFullPathNameW(name.c_str(), static_cast<DWORD>(buffer.size()),
		                                       buffer.data(), nullptr);
		std::wstring full(buffer.data(), length < buffer.size() ? length : 0);
		while (full.ends_with(L'\\')) {
			full.pop_back();
		}
		return full;
	};
	const auto root = full_name(dir);
	const auto name = full_name(path);
	if (query == nullptr || root.size() < 2 || root[1] != L':' || !name.starts_with(root) ||
	    (name.size() > root.size() && name[root.size()] != L'\\')) {
		return false;
	}

	// The drive letter is itself a link, so the query needs the device it stands for.
	std::array<wchar_t, MAX_PATH> device {};
	if (::QueryDosDeviceW(root.substr(0, 2).c_str(), device.data(), MAX_PATH) == 0 ||
	    !std::wstring_view(device.data()).starts_with(L"\\Device\\")) {
		return false;
	}
	std::wstring   object = device.data() + name.substr(2);
	UNICODE_STRING text {};
	text.Buffer        = object.data();
	text.Length        = static_cast<USHORT>(object.size() * sizeof(wchar_t));
	text.MaximumLength = text.Length;
	OBJECT_ATTRIBUTES attributes {};
	InitializeObjectAttributes(&attributes, &text, OBJ_CASE_INSENSITIVE | DontReparse, nullptr, nullptr);
	NetworkOpenInformation info {};
	const auto             status = query(&attributes, &info);
	// A link in the last part is not followed, so it is reported by its attribute.
	return status == 0 ? (info.attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0
	                   : status == NameNotFound || status == PathNotFound;
}
#endif

// Whether a host path is still inside the mounted folder once every host link is followed. depth is
// the number of components below the mount, so a folder missing on the host is not an escape.
static bool StaysInMount(const std::filesystem::path& real_dir, std::filesystem::path path,
                         ptrdiff_t depth) {
	if (real_dir.empty()) {
		return true; // some virtual disks cannot name the real path of any file
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::HostLinkWalks);
	for (; depth > 0; --depth, path = path.parent_path()) {
		std::error_code ec;
		const auto      real = std::filesystem::canonical(path, ec);
		if (!ec) {
			return std::mismatch(real_dir.begin(), real_dir.end(), real.begin(), real.end()).first ==
			       real_dir.end();
		}
		// It exists but leads nowhere: creating it would write through a dangling link.
		if (std::filesystem::exists(std::filesystem::symlink_status(path, ec))) {
			return false;
		}
	}
	return true;
}

std::filesystem::path MountPoints::ResolvePath(std::string_view mounted_name, bool* read_only) {
	Common::LockGuard lock(m_mutex);

	const std::string normalized = NormalizeGuestPath(mounted_name);

	// Match the entire guest path so a mount root works with or without a trailing slash.
	const auto mounted_path = Common::FixDirectorySlash(normalized);
	const auto it           = std::find_if(
	    m_mount_pairs.begin(), m_mount_pairs.end(),
	    [&mounted_path](const MountPair& p) { return mounted_path.starts_with(p.point); });
	if (it != m_mount_pairs.end()) {
		const auto& p = *it;
		if (read_only != nullptr) {
			*read_only = p.read_only;
		}
		auto rel_path = Common::RemoveFirst(normalized, p.point.size());
		while (rel_path.starts_with('/')) {
			rel_path = Common::RemoveFirst(rel_path, 1);
		}

		const auto native_rel_path = Common::PathFromUtf8(rel_path);
		if (Common::IsArchivePath(p.dir)) {
			return p.dir / native_rel_path;
		}

		auto host_path = p.dir / native_rel_path;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		const auto host_rel_path = EncodeHostFilename(rel_path);
		if (host_rel_path != rel_path) {
			static std::atomic_bool s_reported {false};
			if (!s_reported.exchange(true)) {
				::printf("FileSystem: Windows-incompatible guest filename stored escaped: %.*s\n",
				         static_cast<int>(mounted_name.size()), mounted_name.data());
			}
			host_path = p.dir / Common::PathFromUtf8(host_rel_path);
		}
#else
		host_path = ResolvePathIgnoringCase(host_path);
#endif
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
		// The folder as resolved when mounted: a link mounted then and replaced since is not proven here.
		if (IsBelowWithoutLinks(p.real_dir, host_path)) {
			return host_path;
		}
#endif
		if (!StaysInMount(p.real_dir, host_path,
		                  std::distance(native_rel_path.begin(), native_rel_path.end()))) {
			static std::atomic_bool s_reported {false};
			if (!s_reported.exchange(true)) {
				::printf("FileSystem: refused a link that leads out of its folder: %.*s\n",
				         static_cast<int>(mounted_name.size()), mounted_name.data());
			}
			return {};
		}
		return host_path;
	}

	// Unmounted guest paths must not fall through to the host filesystem.
	return {};
}

void Initialize() {
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
#endif
	g_mount_points = new MountPoints;
	g_files        = new FileDescriptors;
}

void EmergencyShutdown() {
	{
#if defined(KYTY_FEX_HOST_FS)
		std::lock_guard lifecycle(g_guest_fs_lifecycle);
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (g_mount_points != nullptr) g_mount_points->RetireRoots();
#endif
		if (g_files != nullptr) g_files->CloseAll();
	}
	AprShared::RetireGuestFiles();
}

void Shutdown() {
	{
#if defined(KYTY_FEX_HOST_FS)
		std::lock_guard lifecycle(g_guest_fs_lifecycle);
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
#endif
		if (g_files != nullptr) g_files->CloseAll();
		delete g_files;
		delete g_mount_points;
		g_files = nullptr;
		g_mount_points = nullptr;
	}
	AprShared::RetireGuestFiles();
}

void Mount(const std::filesystem::path& folder, const std::string& point, bool read_only) {
	{
#if defined(KYTY_FEX_HOST_FS)
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
#endif
		g_mount_points->Mount(folder, point, read_only);
	}
	AprShared::RetireGuestFiles();
}

#if defined(KYTY_FEX_GUEST)
bool MountPrivateSave(const std::filesystem::path& folder, const std::string& point, int verified_fd) {
#if defined(KYTY_FEX_HOST_FS)
	{
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (!g_mount_points || !g_mount_points->Mount(folder, point, false, true, verified_fd)) return false;
	}
	AprShared::RetireGuestFiles();
	return true;
#else
	return false;
#endif
}

bool WithPrivateSaveRoot(const std::string& point, const std::function<bool(int)>& operation) {
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	const auto root = g_mount_points ? g_mount_points->PinRoot(Common::FixDirectorySlash(point)) : nullptr;
	return root && root->private_save && root->live.load(std::memory_order_acquire) && operation(root->fd);
#else
	return false;
#endif
}

// Private writable roots: save mounts and /temp0.
bool IsSaveDataPath(std::string_view path) { return path.starts_with("/savedata") || path == "/temp0" || path.starts_with("/temp0/"); }

bool KernelResult::SaveRootCurrent() const {
#if defined(KYTY_FEX_HOST_FS)
	return !save_root || save_root->live.load(std::memory_order_acquire);
#else
	return !save_root;
#endif
}
#endif

void Umount(const std::string& folder_or_point) {
	{
#if defined(KYTY_FEX_HOST_FS)
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
#endif
		g_mount_points->Umount(folder_or_point);
	}
	AprShared::RetireGuestFiles();
}

std::filesystem::path GetRealFilename(const std::string& mounted_file_name) {

	return g_mount_points->ResolvePath(mounted_file_name);
}

bool IsOpenDescriptor(int d) {
	return g_files->GetFile(d) != nullptr;
}

bool IsUnrealCommandLinePath(const std::string& guest_path) {
	std::string lower(guest_path.size(), '\0');
	std::ranges::transform(guest_path, lower.begin(),
	                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	return lower == "/app0/ue4commandline.txt" || lower == "/app0/uecommandline.txt";
}

std::string AppendUnrealScreenPercentage(std::string command_line, uint32_t percentage) {
	while (!command_line.empty() && (command_line.back() == '\n' || command_line.back() == '\r' ||
	                                 command_line.back() == '\0')) {
		command_line.pop_back();
	}
	// The engine takes the console variable from either form, depending on its version.
	const auto option = "r.ScreenPercentage=" + std::to_string(percentage);
	return command_line + " -ini:Engine:[SystemSettings]:" + option + " -dpcvars=" + option;
}

// With --unreal-screen-percentage, what an Unreal Engine game reads from its command line file: the
// file's text with r.ScreenPercentage appended (KernelOpen serves it through a host temp copy), so
// that the engine renders its scene at that share of its output and upscales it, as its own
// settings would. Nothing when the option is off, the path is another file, or the file can't be
// read whole.
static std::optional<std::string> UnrealCommandLine(const std::string&           guest_path,
                                                    const std::filesystem::path& real_name) {
	constexpr uint64_t MaxSize    = 64 * 1024;
	const auto         percentage = Config::UnrealScreenPercentage();
	if (percentage == 0 || !IsUnrealCommandLinePath(guest_path)) {
		return std::nullopt;
	}
	Common::File original;
	if (!original.Open(real_name, Common::File::Mode::Read)) {
		return std::nullopt;
	}
	const auto size = original.Size();
	if (size > MaxSize) {
		return std::nullopt;
	}
	std::string content(size, '\0');
	uint32_t    bytes_read = 0;
	original.Read(content.data(), static_cast<uint32_t>(size), &bytes_read);
	if (bytes_read != size) {
		return std::nullopt;
	}
	return AppendUnrealScreenPercentage(std::move(content), percentage);
}
#if defined(KYTY_FEX_HOST_FS)
int FileDescriptors::AdoptGuest(std::shared_ptr<GuestDescriptor> descriptor) {
	Common::LockGuard lock(m_mutex);
	size_t count = 0;
	for (const auto& f: m_files) if (f != nullptr && f->guest_descriptor) ++count;
	if (count >= 64) return -1;
	int fd=-1;
	try {
		auto file = std::make_unique<File>();
		fd=Descriptors::Allocate();
		const auto index=size_t(fd-DESCRIPTOR_MIN);
		if (index>=m_files.size()) m_files.resize(index+1);
		EXIT_IF(m_files[index]!=nullptr);
		file->guest_descriptor = std::move(descriptor);
		m_files[index] = std::move(file);
	} catch (const std::bad_alloc&) {
		if (fd>=DESCRIPTOR_MIN) Descriptors::Release(fd);
		return -2;
	}
	return fd;
}

int64_t FileDescriptors::SeekGuest(int descriptor,int64_t offset,int whence) {
 Common::LockGuard lock(m_mutex);
 const auto index=size_t(descriptor-DESCRIPTOR_MIN);
 if(index>=m_files.size() || !m_files[index]) return KERNEL_ERROR_EBADF;
 const auto& file=m_files[index]->guest_descriptor;
 if(file && file->random) return KERNEL_ERROR_ESPIPE;
 if(!file || !file->root || (!file->directory && file->host<0)) return KERNEL_ERROR_EBADF;
 if(file->root->private_save && !file->root->live.load(std::memory_order_acquire)) return KERNEL_ERROR_EBADF;
 if(file->reading) return KERNEL_ERROR_EBUSY;
 if(whence<0 || whence>2) return KERNEL_ERROR_EINVAL;
 std::lock_guard cursor(file->directory_mutex);
 uint64_t base=whence==1 ? file->offset : 0;
 if(whence==2) {
  if(file->directory) base=file->directory->size();
  else {
   struct stat info{};
   if(::fstat(file->host,&info)!=0 || !S_ISREG(info.st_mode) || info.st_size<0) return KERNEL_ERROR_EIO;
   base=uint64_t(info.st_size);
  }
 }
 if(offset<0 && base<uint64_t{0}-uint64_t(offset)) return KERNEL_ERROR_EINVAL;
 if(offset>=0 && base>uint64_t(INT64_MAX-offset)) return KERNEL_ERROR_EOVERFLOW;
 const uint64_t position=base+uint64_t(offset);
 file->offset=position;
 return int64_t(position);
}

KernelResult FileDescriptors::FindDirectory(int descriptor, std::shared_ptr<GuestDescriptor>* out,bool allow_regular) {
	Common::LockGuard lock(m_mutex);
	const auto index = size_t(descriptor - DESCRIPTOR_MIN);
	if (index >= m_files.size() || m_files[index] == nullptr) return {KERNEL_ERROR_EBADF};
	const auto& file = m_files[index]->guest_descriptor;
	if (!file || (!file->directory && (!allow_regular || (file->host<0 && !file->random)))) return {0, "KERNEL_DIRECTORY_DESCRIPTOR_KIND"};
	*out = file;
	return {OK};
}

static KernelResult FindDirectory(int descriptor, std::shared_ptr<GuestDescriptor>* out) {
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	if (g_files == nullptr) return {0, "KERNEL_DIRECTORY_LIFECYCLE"};
	return g_files->FindDirectory(descriptor, out);
}

static OpenResult HostError(int error) {
	switch (error) {
		case ENOENT: return {-1, Posix::POSIX_ENOENT};
		case EACCES: return {-1, Posix::POSIX_EACCES};
		case EPERM: return {-1, Posix::POSIX_EPERM};
		case ENOTDIR: return {-1, Posix::POSIX_ENOTDIR};
		case EMFILE: return {-1, Posix::POSIX_EMFILE};
		case ENFILE: return {-1, Posix::POSIX_ENFILE};
		case ENOMEM: return {-1, Posix::POSIX_ENOMEM};
		case EIO: return {-1, Posix::POSIX_EIO};
		case EINTR: return {-1, Posix::POSIX_EINTR};
		case EAGAIN: return {-1, Posix::POSIX_EAGAIN};
		case ENAMETOOLONG: return {-1, Posix::POSIX_ENAMETOOLONG};
		case ELOOP: return {-1, 0, "OPEN_SYMLINK"};
		case EXDEV: case ENOTCAPABLE: return {-1, 0, "OPEN_ESCAPE"};
		default: return {-1, 0, "OPEN_HOST_ERROR_UNQUALIFIED"};
	}
}

static bool ValidateRelative(const std::string& relative, bool allow_root = false) {
	if (relative.empty()) return allow_root;
	if (relative.front() == '/' || relative.back() == '/' || relative.find('\\') != std::string::npos || relative.find('\0') != std::string::npos) return false;
	for (size_t begin = 0; begin < relative.size();) {
		const auto end = relative.find('/', begin);
		const auto part = relative.substr(begin, end == std::string::npos ? end : end - begin);
		if (part.empty() || part == "." || part == "..") return false;
		if (end == std::string::npos) break;
		begin = end + 1;
	}
	return true;
}

static int Confine(const std::string& path, std::string* point, std::string* relative) {
	*point = path.starts_with("/app0/") ? "/app0/" : path.starts_with("/download0/") ? "/download0/" : "";
	if (point->empty()) return 1;
	*relative = path.substr(point->size());
	return ValidateRelative(*relative) ? 0 : 2;
}

#if defined(KYTY_FEX_GUEST)
static int ConfineSave(const std::string& path, std::string* point, std::string* relative) {
	if (path == "/temp0" || path.starts_with("/temp0/")) {
		// Native resolution collapses the extra slashes guests join names with.
		const auto normalized = NormalizeGuestPath(path);
		*point = "/temp0/";
		*relative = normalized.size() > point->size() ? normalized.substr(point->size()) : "";
		return ValidateRelative(*relative, true) ? 0 : 2;
	}
	const auto slash = path.find('/', 1);
	const auto name = std::string_view(path).substr(0, slash);
	if (!SaveMountName(name)) return 1;
	*point = std::string(name) + '/';
	*relative = slash == std::string::npos ? "" : path.substr(slash + 1);
	return ValidateRelative(*relative, true) ? 0 : 2;
}

static KernelResult SaveHostError(int error, const std::shared_ptr<GuestRoot>& root) {
	if (error == ELOOP) return {0, "KERNEL_SAVE_SYMLINK", root};
	if (error == EBADMSG) return {0, "KERNEL_SAVE_CASE_AMBIGUOUS", root}; // FoldSavePath
	if (error == EXDEV || error == ENOTCAPABLE) return {0, "KERNEL_SAVE_ESCAPE", root};
	if (error == EEXIST) return {KERNEL_ERROR_EEXIST, nullptr, root};
	if (error == EISDIR) return {KERNEL_ERROR_EISDIR, nullptr, root};
	if (error == EROFS) return {KERNEL_ERROR_EROFS, nullptr, root};
	if (error == ENOSPC) return {KERNEL_ERROR_ENOSPC, nullptr, root};
	if (error == EDQUOT) return {KERNEL_ERROR_EDQUOT, nullptr, root};
	if (error == EFBIG) return {KERNEL_ERROR_EFBIG, nullptr, root};
	const auto mapped = HostError(error);
	return mapped.refusal ? KernelResult{0, "KERNEL_SAVE_HOST_ERROR", root} :
	                        KernelResult{PosixToKernel(mapped.error), nullptr, root};
}

// Match native's case-insensitive lookup on case-sensitive volumes, without following a link.
static int FoldSavePath(int root, std::string& relative) {
	if (relative.empty() || ::fpathconf(root, _PC_CASE_SENSITIVE) == 0) return 0;
	struct stat info {};
	if (::fstatat(root, relative.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) == 0) return 0;
	if (errno != ENOENT) return errno;
	std::filesystem::path parent = ".";
	const auto path = Common::PathFromUtf8(relative);
	for (auto part = path.begin(); part != path.end(); ++part) {
		auto candidate = parent / *part;
		if (::fstatat(root, candidate.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) != 0) {
			if (errno != ENOENT) return errno;
			GuestRoot directory;
			directory.fd = ::openat(root, parent.c_str(), O_RDONLY | O_DIRECTORY | SAVE_OPEN_CONFINEMENT);
			if (directory.fd < 0) return errno;
			std::unique_ptr<DIR, decltype(&::closedir)> listing(::fdopendir(directory.fd), ::closedir);
			if (!listing) return errno;
			directory.fd = -1;
			const dirent* entry;
			do {
				errno = 0;
				entry = ::readdir(listing.get());
			} while (entry && !Common::EqualNoCase(entry->d_name, part->native()));
			if (!entry) {
				if (errno) return errno;
				for (; part != path.end(); ++part) parent /= *part;
				break;
			}
			candidate = parent / entry->d_name;
			// Two names that differ only by case are ambiguous: refused (a named host error), never resolved by listing order.
			do {
				errno = 0;
				entry = ::readdir(listing.get());
			} while (entry && !Common::EqualNoCase(entry->d_name, part->native()));
			if (entry) return EBADMSG;
			if (errno) return errno;
		}
		parent = std::move(candidate);
	}
	relative = parent.lexically_relative(".").native();
	return 0;
}

// mkdirat has no resolution flags. Only pass it one component below a confined directory fd.
static int MkdirSaveAt(int root, const std::filesystem::path& path) {
	const auto parent = path.parent_path();
	GuestRoot directory;
	directory.fd = ::openat(root, parent.empty() ? "." : parent.c_str(), O_RDONLY | O_DIRECTORY | SAVE_OPEN_CONFINEMENT);
	if (directory.fd < 0) return errno;
	const auto name = path.filename();
	return ::mkdirat(directory.fd, name.c_str(), 0777) == 0 ? 0 : errno;
}

static int CreateSaveParents(int root, const std::string& relative) {
	std::filesystem::path directory;
	for (const auto& part: Common::PathFromUtf8(relative).parent_path()) {
		directory /= part;
		struct stat info {};
		if (::fstatat(root, directory.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) == 0) {
			if (!S_ISDIR(info.st_mode)) return ENOTDIR;
		} else {
			if (errno != ENOENT) return errno;
			const int error = MkdirSaveAt(root, directory);
			if (error) return error;
		}
	}
	return 0;
}
#endif

// Caller holds g_guest_fs_mount_lifecycle. A remount publishes a different root before its lock is released.
static bool MountIdentityCurrent(const std::string& point, const std::shared_ptr<GuestRoot>& root) {
	return g_mount_points != nullptr && root && root->live.load(std::memory_order_acquire) && g_mount_points->PinRoot(point) == root;
}
#endif

RetainedFile RetainReadOnly(const std::string& path) try {
#if defined(KYTY_FEX_HOST_FS)
	std::string point, relative;
	const int confined = Confine(path, &point, &relative);
	if (confined != 0) return {{}, 0, 0, confined == 1 ? "OPEN_MOUNT" : "OPEN_PATH"};
	std::shared_ptr<GuestRoot> root;
	{
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (g_mount_points == nullptr || g_files == nullptr) return {{}, 0, 0, "OPEN_LIFECYCLE"};
		root = g_mount_points->PinRoot(point);
	}
	const bool live = root && root->live.load(std::memory_order_acquire);
	if (!live || root->fd < 0) return {{}, 0, 0, "OPEN_ROOT"};
	// Host errors and the not-regular classification are published only while this root is still the mount.
	const auto commit = [&](RetainedFile result) {
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (!MountIdentityCurrent(point, root)) return RetainedFile{{}, 0, 0, "OPEN_ROOT_RETIRED"};
		return result;
	};
	const auto host_error = [&](int error) { const auto e=HostError(error); return commit({{},0,e.error,e.refusal}); };
	// Allocate the descriptor owner before opening; I/O and last-owner close hold no filesystem lock.
	auto descriptor = std::make_shared<GuestDescriptor>();
	descriptor->root = root;
	descriptor->host = ::openat(root->fd, relative.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW_ANY | O_RESOLVE_BENEATH);
	if (descriptor->host < 0) return host_error(errno);
	struct stat info {};
	if (::fstat(descriptor->host, &info) != 0) return host_error(errno);
	if (!S_ISREG(info.st_mode)) {
		::close(descriptor->host);
		descriptor->host = -1;
		auto held = std::make_shared<ReadOnlyFile>();
		held->descriptor = std::move(descriptor);
		return commit({std::move(held), 0, 0, "OPEN_NOT_REGULAR"});
	}
	if (info.st_size < 0) return commit({{}, 0, 0, "OPEN_SIZE"});
	auto file = std::make_shared<ReadOnlyFile>();
	file->descriptor = std::move(descriptor);
	file->size = uint64_t(info.st_size);
	return commit({std::move(file), uint64_t(info.st_size), 0});
#else
	return {{}, 0, 0, "OPEN_PLATFORM_CONFINEMENT"};
#endif
} catch (const std::bad_alloc&) { return {{},0,0,"OPEN_ALLOC_REFUSED"}; } // shortcut: the pinned mount is out of scope here, so refuse instead of an errno that a remount could make wrong

bool IsRetainedReadOnly(const std::shared_ptr<const ReadOnlyFile>& file) {
#if defined(KYTY_FEX_HOST_FS)
	return file && file->descriptor && file->descriptor->root && file->descriptor->root->live.load(std::memory_order_acquire);
#else
	return false;
#endif
}

ReadResult ReadAtGuest(std::shared_ptr<const ReadOnlyFile> file, uint64_t offset, uint64_t count, GuestValidate validate, GuestCopy copy, void* context) {
#if defined(KYTY_FEX_HOST_FS)
	if (!file || !file->descriptor || file->descriptor->host < 0 || !file->descriptor->root) return {-1, Posix::POSIX_EBADF};
	if (count > 0x10000) return {-1, 0, "READ_AT_COUNT_LIMIT"};
	if (offset > uint64_t(INT64_MAX) - count) return {-1, 0, "READ_AT_OFFSET_LIMIT"};
	if (!validate || !copy) return {-1, 0, "READ_AT_CALLBACK_MISSING"};
	if (const char* error = validate(context)) return {-1, 0, error};
	if (count == 0 || offset >= file->size) return {0, 0};
	count = std::min(count,file->size-offset);
	std::array<uint8_t,0x10000> bounce;
	const auto got = ::pread(file->descriptor->host,bounce.data(),size_t(count),off_t(offset));
	if (got < 0) {
		switch (errno) {
			case EBADF: return {-1, Posix::POSIX_EBADF};
			case EINTR: return {-1, Posix::POSIX_EINTR};
			case EIO: return {-1, Posix::POSIX_EIO};
			case EAGAIN: return {-1, Posix::POSIX_EAGAIN};
			case EINVAL: return {-1, Posix::POSIX_EINVAL};
			case ENOMEM: return {-1, Posix::POSIX_ENOMEM};
			case EOVERFLOW: return {-1, Posix::POSIX_EOVERFLOW};
			default: return {-1, 0, "READ_AT_HOST_ERROR_UNQUALIFIED"};
		}
	}
	if (uint64_t(got) > count) return {-1, 0, "READ_AT_HOST_COUNT"};
	if (got != 0) if (const char* error = copy(bounce.data(),uint64_t(got),context)) return {-1, 0, error};
	return {int64_t(got), 0};
#else
	return {-1, 0, "READ_AT_PLATFORM_CONFINEMENT"};
#endif
}

#if defined(KYTY_FEX_GUEST)
#if defined(KYTY_FEX_HOST_FS)
static KernelResult OpenDirectoryWithRoot(const std::string& point, const std::string& relative, const std::shared_ptr<GuestRoot>& root) {
	if (!root || root->fd < 0 || !root->live.load(std::memory_order_acquire)) return {0, "KERNEL_OPEN_ROOT"};
	const auto commit = [&](KernelResult result) {
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (!MountIdentityCurrent(point, root)) return KernelResult{0, "KERNEL_OPEN_ROOT_RETIRED"};
		return result;
	};
	auto descriptor = std::make_shared<GuestDescriptor>();
	descriptor->root = root;
	std::vector<Common::File::DirEntry> entries;
	{
		const int host = ::openat(root->fd, relative.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW_ANY | O_RESOLVE_BENEATH);
		if (host < 0) {
			const int error = errno;
			if (error == ENOENT && ::fpathconf(root->fd, _PC_CASE_SENSITIVE) != 0) return commit({0, "KERNEL_OPEN_CASE"});
			// Native open reports ENOENT when an intermediate component is not a directory.
			if (error == ENOTDIR) {
				struct stat info {};
				if (::fstatat(root->fd, relative.c_str(), &info, AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH) != 0 && errno == ENOTDIR) return commit({KERNEL_ERROR_ENOENT});
			}
			const auto mapped = HostError(error);
			return commit({mapped.refusal ? 0 : PosixToKernel(mapped.error), mapped.refusal});
		}
		DIR* listing = ::fdopendir(host);
		if (listing == nullptr) { ::close(host); return commit({0, "KERNEL_OPEN_LISTING"}); }
		std::unique_ptr<DIR, decltype(&::closedir)> owner(listing, ::closedir);
		for (;;) {
			errno = 0;
			const auto* entry = ::readdir(listing);
			if (entry == nullptr) {
				if (errno != 0) return commit({0, "KERNEL_OPEN_LISTING"});
				break;
			}
			if (entry->d_namlen > 255 || entries.size() == 4096) return commit({0, "KERNEL_OPEN_LISTING_LIMIT"});
			bool is_file = entry->d_type != DT_DIR;
			if (entry->d_type == DT_UNKNOWN) {
				struct stat info {};
				is_file = ::fstatat(host, entry->d_name, &info, AT_SYMLINK_NOFOLLOW | AT_RESOLVE_BENEATH) == 0 && S_ISREG(info.st_mode);
			}
			entries.push_back({entry->d_name, is_file});
		}
	}
	descriptor->directory = PackDirents(entries);
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (g_files == nullptr || !MountIdentityCurrent(point, root)) return {0, "KERNEL_OPEN_ROOT_RETIRED"};
	const int fd = g_files->AdoptGuest(std::move(descriptor));
	if (fd < 0) return {fd == -2 ? KERNEL_ERROR_ENOMEM : KERNEL_ERROR_EMFILE};
	return {fd};
}
#endif
OpenResult OpenReadOnly(const std::string& path,int flags,bool fiber_active,bool legacy_regular) try {
#if defined(KYTY_FEX_HOST_FS)
	const bool directory = flags == 0x20000;
	const bool random = !directory && IsRandomDevice(path);
	const auto open_directory = [&](const std::shared_ptr<GuestRoot>& pinned) -> OpenResult {
		if (fiber_active) return {-1,0,"OPEN_FIBER"};
		KernelResult opened;
		if (pinned) {
			std::string point, relative;
			if (Confine(path, &point, &relative) != 0) return {-1, 0, "OPEN_ROOT_RETIRED"};
			opened = OpenDirectoryWithRoot(point, relative, pinned);
		} else opened = OpenDirectory(path);
		return OpenResult{opened.result < 0 ? -1 : opened.result, opened.result < 0 ? KernelToPosix(opened.result) : 0, opened.refusal};
	};
	if (directory) return open_directory({});
	if (fiber_active && (random || !legacy_regular)) return {-1,0,"OPEN_FIBER"};
	{
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (!g_mount_points || !g_files) return {-1, 0, "OPEN_LIFECYCLE"};
		if (!random && !g_mount_points->MountedGuest(path)) return {-1, Posix::POSIX_ENOENT};
	}
	if (flags != 0) return {-1, 0, "OPEN_FLAGS"};
	const bool mount_root = path=="/app0" || path=="/app0/" || path=="/download0" || path=="/download0/";
	if (mount_root) return open_directory({});
	const auto retained = random ? RetainedFile{} : RetainReadOnly(path);
	if (!random && retained.refusal && std::string_view(retained.refusal)=="OPEN_NOT_REGULAR") {
		const std::shared_ptr<GuestRoot> classified = retained.file && retained.file->descriptor ? retained.file->descriptor->root : nullptr;
		if (!classified) return {-1, 0, "OPEN_ROOT_RETIRED"};
		return open_directory(classified);
	}
	if (!random && !retained.file) return {-1, retained.error, retained.refusal};
	auto file = random ? std::make_shared<GuestDescriptor>() : retained.file->descriptor;
	if (random) file->random = true;
	int descriptor;
	std::string point, relative;
	const bool confined = !random && Confine(path, &point, &relative)==0 && !relative.empty();
	{
		std::lock_guard lifecycle(g_guest_fs_lifecycle);
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		const std::shared_ptr<GuestRoot> classified = confined && retained.file && retained.file->descriptor ? retained.file->descriptor->root : nullptr;
		if (g_files == nullptr || (!random && !MountIdentityCurrent(point, classified))) return {-1, 0, "OPEN_ROOT_RETIRED"};
		descriptor = g_files->AdoptGuest(std::move(file));
	}
	if (descriptor < 0) return {-1, descriptor == -2 ? Posix::POSIX_ENOMEM : Posix::POSIX_EMFILE};
	return {descriptor, 0};
#else
	return {-1, 0, "OPEN_PLATFORM_CONFINEMENT"};
#endif
} catch (const std::bad_alloc&) {
	return {-1, 0, "OPEN_ALLOC_REFUSED"};
}

KernelResult OpenDirectory(const std::string& path) try {
#if defined(KYTY_FEX_HOST_FS)
	std::string point, relative;
	const bool mount_root = path=="/app0" || path=="/app0/" || path=="/download0" || path=="/download0/";
	const int confined = mount_root ? 0 : Confine(path, &point, &relative);
	if (mount_root) {
		point = path.starts_with("/app0") ? "/app0/" : "/download0/";
		relative = ".";
	}
	if (confined != 0) {
		if (confined != 1) return {0,"KERNEL_OPEN_PATH"};
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (!g_mount_points) return {0,"KERNEL_OPEN_LIFECYCLE"};
		if (!g_mount_points->MountedGuest(path)) return {KERNEL_ERROR_ENOENT};
		return {0,"KERNEL_OPEN_MOUNT"};
	}
	std::shared_ptr<GuestRoot> root;
	{
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (g_mount_points == nullptr || g_files == nullptr) return {0, "KERNEL_OPEN_LIFECYCLE"};
		root = g_mount_points->PinRoot(point);
	}
	return OpenDirectoryWithRoot(point, relative, root);
#else
	return {0, "KERNEL_OPEN_PLATFORM_CONFINEMENT"};
#endif
} catch (const std::bad_alloc&) { return {0, "KERNEL_OPEN_ALLOC_REFUSED"}; }

KernelResult OpenSaveData(const std::string& path, int flags) try {
#if defined(KYTY_FEX_HOST_FS)
	std::string point, relative;
	if (ConfineSave(path, &point, &relative) != 0) return {0, "KERNEL_SAVE_OPEN_PATH"};
	constexpr int access_mask = 3, append = 0x8, sync = 0x80, create = 0x200, truncate = 0x400, exclusive = 0x800;
	constexpr int dsync = 0x1000, direct = 0x10000, directory = 0x20000, close_on_exec = 0x100000;
	const int access = flags & access_mask;
	if (access == 3 || (flags & ~(access_mask | append | sync | create | truncate | exclusive | dsync | direct | directory | close_on_exec))) return {0, "KERNEL_SAVE_OPEN_FLAGS"};
	std::shared_ptr<GuestRoot> root;
	{
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (!g_mount_points) return {0, "KERNEL_SAVE_LIFECYCLE"};
		root = g_mount_points->PinRoot(point);
	}
	std::unique_lock lifecycle(g_guest_fs_lifecycle);
	std::unique_lock mounts(g_guest_fs_mount_lifecycle);
	if (!g_files || !root || !root->private_save || !MountIdentityCurrent(point, root)) return {0, SAVE_ROOT_RETIRED};
	if (const int error = FoldSavePath(root->fd, relative)) return SaveHostError(error, root);
	struct stat info {};
	const bool exists = relative.empty() || ::fstatat(root->fd, relative.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) == 0;
	if (!exists && errno != ENOENT) return SaveHostError(errno, root);
	if (exists && S_ISLNK(info.st_mode)) return {0, "KERNEL_SAVE_SYMLINK", root};
	if (!exists && !(flags & create)) return {KERNEL_ERROR_ENOENT, nullptr, root};
	if (exists && (flags & create) && (flags & exclusive)) return {KERNEL_ERROR_EEXIST, nullptr, root};
	if ((flags & truncate) && access == 0) return {KERNEL_ERROR_EACCES, nullptr, root};
	if (relative.empty() || (exists && S_ISDIR(info.st_mode))) {
		if (access != 0 || (flags & (create | truncate))) return {KERNEL_ERROR_EISDIR, nullptr, root};
		mounts.unlock();
		lifecycle.unlock();
		auto opened = OpenDirectoryWithRoot(point, relative.empty() ? "." : relative, root);
		opened.save_root = root;
		return opened;
	}
	if (flags & directory) return {KERNEL_ERROR_ENOTDIR, nullptr, root};
	if (exists && (!S_ISREG(info.st_mode) || info.st_nlink != 1)) return {0, "KERNEL_SAVE_FILE_KIND", root};

	auto file = std::make_shared<GuestDescriptor>();
	file->root = root;
	file->readable = access != 1;
	file->writable = access != 0;
	file->append = (flags & append) != 0;
	const int fd = g_files->AdoptGuest(file);
	if (fd < 0) return {fd == -2 ? KERNEL_ERROR_ENOMEM : KERNEL_ERROR_EMFILE, nullptr, root};
	const auto failed = [&](KernelResult result) {
		g_files->DeleteDescriptor(fd);
		return result;
	};
	if (!exists) {
		try {
			if (const int error = CreateSaveParents(root->fd, relative)) return failed(SaveHostError(error, root));
		} catch (const std::bad_alloc&) {
			return failed({0, "KERNEL_SAVE_OPEN_ALLOC", root});
		}
	}
	int host_flags = (access == 0 ? O_RDONLY : access == 1 ? O_WRONLY : O_RDWR) | O_NONBLOCK | SAVE_OPEN_CONFINEMENT;
	if (flags & create) host_flags |= O_CREAT | ((flags & exclusive) ? O_EXCL : 0);
	if (file->append) host_flags |= O_APPEND;
	if (flags & (sync | dsync)) host_flags |= O_SYNC;
	// Delay truncation until fstat has checked the actual opened inode.
	file->host = ::openat(root->fd, relative.c_str(), host_flags, 0666);
	if (file->host < 0) return failed(SaveHostError(errno, root));
	if (::fstat(file->host, &info) != 0) return failed(SaveHostError(errno, root));
	if (!S_ISREG(info.st_mode) || info.st_nlink != 1 || info.st_size < 0) return failed({0, "KERNEL_SAVE_FILE_KIND", root});
	if ((flags & truncate) && ::ftruncate(file->host, 0) != 0) return failed(SaveHostError(errno, root));
	if (file->append && !(flags & truncate)) file->offset = uint64_t(info.st_size);
	return {fd, nullptr, root};
#else
	return {0, "KERNEL_SAVE_PLATFORM_CONFINEMENT"};
#endif
} catch (const std::bad_alloc&) {
	return {0, "KERNEL_SAVE_OPEN_ALLOC"};
}

std::weak_ptr<const void> DescriptorOwner(int descriptor) {
	if (descriptor < DESCRIPTOR_MIN) return {};
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	std::shared_ptr<GuestDescriptor> file;
	if (g_files) (void)g_files->FindDirectory(descriptor, &file, true);
	return file;
#else
	return {};
#endif
}

KernelResult WriteSaveData(int descriptor, const void* bytes, size_t count, const int64_t* position, const std::weak_ptr<const void>* owner) {
	if (descriptor < DESCRIPTOR_MIN) return {position ? KERNEL_ERROR_EPERM : KERNEL_ERROR_EBADF};
	if (!bytes) return {KERNEL_ERROR_EFAULT};
	if (position && *position < 0) return {KERNEL_ERROR_EINVAL};
	if (count > SAVE_WRITE_LIMIT) return {0, "KERNEL_WRITE_SIZE"};
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (!g_files) return {0, "KERNEL_SAVE_LIFECYCLE"};
	std::shared_ptr<GuestDescriptor> file;
	(void)g_files->FindDirectory(descriptor, &file, true);
	if (owner && (owner->owner_before(file) || file.owner_before(*owner))) return {KERNEL_ERROR_EBADF};
	if (!file || !file->root || !file->root->private_save) return {0, "KERNEL_WRITE_DESCRIPTOR"};
	const auto& root = file->root;
	if (!root->live.load(std::memory_order_acquire)) return {0, SAVE_ROOT_RETIRED};
	if (!file->writable || file->host < 0) return {KERNEL_ERROR_EBADF, nullptr, root};
	struct stat info {};
	if (::fstat(file->host, &info) != 0) return SaveHostError(errno, root);
	if (!S_ISREG(info.st_mode) || info.st_nlink > 1 || info.st_size < 0) return {0, "KERNEL_SAVE_FILE_KIND", root};
	const uint64_t offset = position ? uint64_t(*position) : file->offset;
	if (!file->append && offset > uint64_t(INT64_MAX) - count) return {KERNEL_ERROR_EFBIG, nullptr, root};
	const auto written = file->append ? ::write(file->host, bytes, count) : ::pwrite(file->host, bytes, count, off_t(offset));
	if (written < 0) return SaveHostError(errno, root);
	if (!position && written != 0) {
		const auto end = file->append ? ::lseek(file->host, 0, SEEK_CUR) : off_t(offset + uint64_t(written));
		if (end < 0) return {0, "KERNEL_SAVE_WRITE_CURSOR", root};
		file->offset = uint64_t(end);
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileWriteBytes, uint64_t(written));
	return {int(written), nullptr, root};
#else
	return {0, "KERNEL_SAVE_PLATFORM_CONFINEMENT"};
#endif
}

KernelResult FsyncGuest(int descriptor, bool save_allowed) {
	if (descriptor < DESCRIPTOR_MIN) return {KERNEL_ERROR_EBADF};
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	if (g_files == nullptr) return {0,"KERNEL_FSYNC_LIFECYCLE"};
	std::shared_ptr<GuestDescriptor> file;
	const auto found = g_files->FindDirectory(descriptor, &file, true);
	if (!file || !file->root || !file->root->private_save) return found;
	if (!save_allowed) return {0, "KERNEL_FSYNC_SAVE_EPOCH"};
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	const auto& root = file->root;
	if (!root->live.load(std::memory_order_acquire)) return {0, SAVE_ROOT_RETIRED};
	return {file->writable && ::fsync(file->host) != 0 ? KERNEL_ERROR_EIO : OK, nullptr, root};
#else
	return {0,"KERNEL_FSYNC_PLATFORM_CONFINEMENT"};
#endif
}

KernelResult Fstat(int descriptor, FileStat* sb) {
	if (descriptor < DESCRIPTOR_MIN) return {KERNEL_ERROR_EPERM};
	if (sb == nullptr) return {KERNEL_ERROR_EFAULT};
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	if (g_files == nullptr) return {0, "KERNEL_DIRECTORY_LIFECYCLE"};
	std::shared_ptr<GuestDescriptor> file;
	const auto found = g_files->FindDirectory(descriptor, &file,true);
	if (!file) return found;
	const auto root = file->root && file->root->private_save ? file->root : nullptr;
	if (root && !root->live.load(std::memory_order_acquire)) return {0, SAVE_ROOT_RETIRED};
	FileStat stat {};
	if (file->random) {
		stat.st_mode=0020644u;
		SetStatSize(&stat,0,false);
		SetStatTimes(&stat,std::nullopt);
	} else if (file->directory) {
		FillDirectoryStat(stat, file->directory->size());
		SetStatTimes(&stat, std::nullopt);
	} else {
		struct stat host {};
		if (::fstat(file->host,&host)!=0) return {KERNEL_ERROR_EIO};
		if (!S_ISREG(host.st_mode) || host.st_size<0 || host.st_size>INT64_MAX-511) return {0,"KERNEL_FSTAT_REGULAR_FILE"};
		stat.st_mode=0100777u;
		stat.st_size=host.st_size;
		stat.st_blksize=512;
		stat.st_blocks=(stat.st_size+511)/512;
		stat.st_atim = {host.st_atimespec.tv_sec, host.st_atimespec.tv_nsec};
		stat.st_mtim = {host.st_mtimespec.tv_sec, host.st_mtimespec.tv_nsec};
		stat.st_ctim = {host.st_ctimespec.tv_sec, host.st_ctimespec.tv_nsec};
		stat.st_birthtim = {host.st_birthtimespec.tv_sec, host.st_birthtimespec.tv_nsec};
	}
	if (root && !root->live.load(std::memory_order_acquire)) return {0, SAVE_ROOT_RETIRED};
	*sb = stat;
	return {OK, nullptr, root};
#else
	return {0, "KERNEL_FSTAT_PLATFORM_CONFINEMENT"};
#endif
}

KernelResult ReadDirectoryGuest(int descriptor, int nbytes, GuestCopy copy, void* context, bool* save_snapshot) {
	if (descriptor < DESCRIPTOR_MIN) return {KERNEL_ERROR_EBADF};
#if defined(KYTY_FEX_HOST_FS)
	std::shared_ptr<GuestDescriptor> file;
	const auto found = FindDirectory(descriptor, &file);
	if (!file) return found;
	const auto root = file->root && file->root->private_save ? file->root : nullptr;
	std::unique_lock mounts(g_guest_fs_mount_lifecycle, std::defer_lock);
	if (save_snapshot) {
		*save_snapshot = bool(root);
		if (!root) return {};
		mounts.lock(); // The save callback copies to a host snapshot with the epoch released.
	} else if (root) return {0, "KERNEL_GETDENTS_SAVE_EPOCH"};
	if (root && !root->live.load(std::memory_order_acquire)) return {0, SAVE_ROOT_RETIRED};
	if (nbytes < int(DIR_BLOCK_SIZE)) return {KERNEL_ERROR_EINVAL, nullptr, root};
	// Close can retire the slot independently. This reference keeps an in-flight read on its original directory.
	std::lock_guard cursor(file->directory_mutex);
	const auto& bytes = *file->directory;
	if (file->offset > bytes.size() || file->offset % DIR_BLOCK_SIZE) return {KERNEL_ERROR_EINVAL, nullptr, root};
	const auto count = std::min(AlignDown(uint64_t(nbytes), DIR_BLOCK_SIZE), bytes.size() - file->offset);
	if (count == 0) return {0, nullptr, root};
	if (const char* error = copy(bytes.data() + file->offset, count, context)) return {0, error};
	file->offset += count;
	return {int(count), nullptr, root};
#else
	return {0, "KERNEL_GETDENTS_PLATFORM_CONFINEMENT"};
#endif
}

int64_t SeekGuest(int descriptor,int64_t offset,int whence) {
 if(descriptor<DESCRIPTOR_MIN) return KERNEL_ERROR_EBADF;
#if defined(KYTY_FEX_HOST_FS)
 std::lock_guard lifecycle(g_guest_fs_lifecycle);
 if(!g_files) return KERNEL_ERROR_EBADF;
 return g_files->SeekGuest(descriptor,offset,whence);
#else
 (void)offset; (void)whence;
 return KERNEL_ERROR_EBADF;
#endif
}

#if defined(KYTY_FEX_HOST_FS)
static KernelResult StatAt(const std::shared_ptr<GuestRoot>& root, const std::string& relative, bool root_only, FileStat* sb) {
	const auto named = [](int error) { return error == ELOOP ? "KERNEL_STAT_SYMLINK" : error == EXDEV || error == ENOTCAPABLE ? "KERNEL_STAT_ESCAPE" : "KERNEL_STAT_HOST_ERROR_UNQUALIFIED"; };
	// Inspect regular-file metadata without requiring read access or opening devices/FIFOs.
	struct stat info {};
	if ((root_only ? ::fstat(root->fd, &info) : ::fstatat(root->fd, relative.c_str(), &info, AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH)) != 0) {
		const int error = errno;
		if (!root->private_save && error == ENOENT && ::fpathconf(root->fd, _PC_CASE_SENSITIVE) != 0) return {0, "KERNEL_STAT_CASE"};
		if (error == ENOENT || error == ENOTDIR || error == ENAMETOOLONG || error == EACCES) return {KERNEL_ERROR_ENOENT};
		return {0, named(error)};
	}
	FileStat out {};
	if (S_ISREG(info.st_mode)) {
		if (root->private_save && info.st_nlink != 1) return {0, "KERNEL_SAVE_FILE_KIND"};
		if (info.st_size < 0 || info.st_size > INT64_MAX - 511) return {0, "KERNEL_STAT_SIZE"};
		out.st_mode = 0100777u; out.st_size = info.st_size; out.st_blksize = 512; out.st_blocks = (out.st_size + 511) / 512;
		out.st_atim = {info.st_atimespec.tv_sec, info.st_atimespec.tv_nsec};
		out.st_mtim = {info.st_mtimespec.tv_sec, info.st_mtimespec.tv_nsec};
		out.st_ctim = out.st_atim;
		out.st_birthtim = out.st_mtim;
	} else if (S_ISDIR(info.st_mode)) {
		// Resolve once more with O_DIRECTORY: a renamed replacement cannot become a device open.
		const int host = ::openat(root->fd, root_only ? "." : relative.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW_ANY | O_RESOLVE_BENEATH);
		if (host < 0) return {0, named(errno)};
		DIR* listing = ::fdopendir(host);
		if (listing == nullptr) { ::close(host); return {0, "KERNEL_STAT_LISTING"}; }
		std::unique_ptr<DIR, decltype(&::closedir)> owner(listing, ::closedir);
		std::vector<Common::File::DirEntry> entries;
		for (;;) {
			errno = 0;
			const auto* entry = ::readdir(listing);
			if (entry == nullptr) { if (errno != 0) return {0, "KERNEL_STAT_LISTING"}; break; }
			if (entry->d_namlen > 255) return {0, "KERNEL_STAT_LISTING"};
			entries.push_back({entry->d_name, false});
		}
		FillDirectoryStat(out, PackDirents(entries).size());
		SetStatTimes(&out, std::nullopt);
	} else { return {0, S_ISLNK(info.st_mode) ? "KERNEL_STAT_SYMLINK" : "KERNEL_STAT_NOT_REGULAR"}; }
	*sb = out;
	return {OK};
}
#endif

KernelResult StatGuest(const std::string& path, FileStat* sb) try {
	if (sb == nullptr) return {KERNEL_ERROR_EINVAL};
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (g_mount_points == nullptr) return {0, "KERNEL_STAT_LIFECYCLE"};
	if (IsSaveDataPath(path)) {
		std::string point, relative;
		if (ConfineSave(path, &point, &relative) != 0) return {0, "KERNEL_STAT_PATH"};
		const auto root = g_mount_points->PinRoot(point);
		if (!root || !root->private_save || !MountIdentityCurrent(point, root)) return {0, SAVE_ROOT_RETIRED};
		if (const int error = FoldSavePath(root->fd, relative)) return SaveHostError(error, root);
		auto result = StatAt(root, relative, relative.empty(), sb);
		result.save_root = root;
		return result;
	}
	if (!g_mount_points->MountedGuest(path)) return {KERNEL_ERROR_ENOENT};
	const bool root_only = path == "/app0" || path == "/app0/" || path == "/download0" || path == "/download0/";
	std::string point = path.starts_with("/app0") ? "/app0/" : "/download0/", relative;
	if (!root_only) {
		const int confined = Confine(path, &point, &relative);
		if (confined != 0) return {0, confined == 1 ? "KERNEL_STAT_MOUNT" : "KERNEL_STAT_PATH"};
	}
	const auto root = g_mount_points->PinRoot(point);
	if (!root || root->fd < 0) return {0, "KERNEL_STAT_ROOT"};
	return StatAt(root, relative, root_only, sb);
#else
	return {0, "KERNEL_STAT_PLATFORM_CONFINEMENT"};
#endif
} catch (const std::bad_alloc&) {
	return {0, "KERNEL_STAT_ALLOC"};
}

KernelResult MkdirGuest(const std::string& path) try {
#if defined(KYTY_FEX_HOST_FS)
	if (IsSaveDataPath(path)) {
		std::string point, relative;
		if (ConfineSave(path, &point, &relative) != 0) return {0, "KERNEL_MKDIR_PATH"};
		std::lock_guard mounts(g_guest_fs_mount_lifecycle);
		if (!g_mount_points) return {0, "KERNEL_SAVE_LIFECYCLE"};
		const auto root = g_mount_points->PinRoot(point);
		if (!root || !root->private_save || !MountIdentityCurrent(point, root)) return {0, SAVE_ROOT_RETIRED};
		if (relative.empty()) return {KERNEL_ERROR_EEXIST, nullptr, root};
		if (const int error = FoldSavePath(root->fd, relative)) return SaveHostError(error, root);
		struct stat info {};
		if (::fstatat(root->fd, relative.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) == 0) {
			if (S_ISLNK(info.st_mode)) return {0, "KERNEL_SAVE_SYMLINK", root};
			return {KERNEL_ERROR_EEXIST, nullptr, root};
		}
		if (errno != ENOENT) return SaveHostError(errno, root);
		const int error = MkdirSaveAt(root->fd, Common::PathFromUtf8(relative));
		return error ? SaveHostError(error, root) : KernelResult{OK, nullptr, root};
	}
#endif
	FileStat stat{};
	const auto existing = StatGuest(path,&stat);
	if (existing.refusal) return existing;
	if (existing.result == OK) return {KERNEL_ERROR_EEXIST};
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (!g_mount_points) return {0,"KERNEL_MKDIR_LIFECYCLE"};
	if (g_mount_points->MountedGuest(path)) return {KERNEL_ERROR_EROFS};
#endif
	return existing;
} catch (const std::bad_alloc&) {
	return {0, "KERNEL_SAVE_PATH_ALLOC"};
}

KernelResult UnlinkSaveData(const std::string& path) try {
#if defined(KYTY_FEX_HOST_FS)
	std::string point, relative;
	if (ConfineSave(path, &point, &relative) != 0) return {0, "KERNEL_UNLINK_PATH"};
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (!g_mount_points) return {0, "KERNEL_SAVE_LIFECYCLE"};
	const auto root = g_mount_points->PinRoot(point);
	if (!root || !root->private_save || !MountIdentityCurrent(point, root)) return {0, SAVE_ROOT_RETIRED};
	if (relative.empty()) return {KERNEL_ERROR_EPERM, nullptr, root};
	if (const int error = FoldSavePath(root->fd, relative)) return SaveHostError(error, root);
	struct stat info {};
	if (::fstatat(root->fd, relative.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) != 0) return SaveHostError(errno, root);
	if (S_ISLNK(info.st_mode)) return {0, "KERNEL_SAVE_SYMLINK", root};
	if (S_ISDIR(info.st_mode)) return {KERNEL_ERROR_EPERM, nullptr, root};
	if (!S_ISREG(info.st_mode) || info.st_nlink != 1) return {0, "KERNEL_SAVE_FILE_KIND", root};
	if (::unlinkat(root->fd, relative.c_str(), SAVE_LOOKUP_CONFINEMENT) != 0) return SaveHostError(errno, root);
	return {OK, nullptr, root};
#else
	return {0, "KERNEL_SAVE_PLATFORM_CONFINEMENT"};
#endif
} catch (const std::bad_alloc&) {
	return {0, "KERNEL_SAVE_PATH_ALLOC"};
}

// Same results as KernelRmdir, on private writable roots only.
KernelResult RmdirSaveData(const std::string& path) try {
	if (path.size() > 255) return {KERNEL_ERROR_ENAMETOOLONG};
#if defined(KYTY_FEX_HOST_FS)
	std::string point, relative;
	if (ConfineSave(path, &point, &relative) != 0) return {0, "KERNEL_RMDIR_PATH"};
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (!g_mount_points) return {0, "KERNEL_SAVE_LIFECYCLE"};
	const auto root = g_mount_points->PinRoot(point);
	if (!root || !root->private_save || !MountIdentityCurrent(point, root)) return {0, SAVE_ROOT_RETIRED};
	if (relative.empty()) return {KERNEL_ERROR_EBUSY, nullptr, root};
	if (const int error = FoldSavePath(root->fd, relative)) return SaveHostError(error, root);
	struct stat info {};
	if (::fstatat(root->fd, relative.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) != 0) return SaveHostError(errno, root);
	if (S_ISLNK(info.st_mode)) return {0, "KERNEL_SAVE_SYMLINK", root};
	if (!S_ISDIR(info.st_mode)) return {KERNEL_ERROR_ENOTDIR, nullptr, root};
	if (::unlinkat(root->fd, relative.c_str(), AT_REMOVEDIR | SAVE_LOOKUP_CONFINEMENT) == 0) return {OK, nullptr, root};
	if (errno == ENOTEMPTY) return {KERNEL_ERROR_ENOTEMPTY, nullptr, root};
	const auto failed = SaveHostError(errno, root);
	return failed.refusal ? failed : KernelResult{KERNEL_ERROR_EIO, nullptr, root};
#else
	return {0, "KERNEL_SAVE_PLATFORM_CONFINEMENT"};
#endif
} catch (const std::bad_alloc&) {
	return {0, "KERNEL_SAVE_PATH_ALLOC"};
}

// Same results as KernelTruncate, on private writable roots only.
KernelResult TruncateSaveData(const std::string& path, int64_t length) try {
	if (path.empty() || path.front() != '/' || length < 0) return {KERNEL_ERROR_EINVAL};
	for (size_t i = 0, component = 0; i < path.size(); ++i) {
		component = path[i] == '/' ? 0 : component + 1;
		if (i >= 1023 || component > 255) return {KERNEL_ERROR_ENAMETOOLONG};
	}
#if defined(KYTY_FEX_HOST_FS)
	std::string point, relative;
	if (ConfineSave(path, &point, &relative) != 0) return {0, "KERNEL_TRUNCATE_PATH"};
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (!g_mount_points) return {0, "KERNEL_SAVE_LIFECYCLE"};
	const auto root = g_mount_points->PinRoot(point);
	if (!root || !root->private_save || !MountIdentityCurrent(point, root)) return {0, SAVE_ROOT_RETIRED};
	if (relative.empty()) return {KERNEL_ERROR_EISDIR, nullptr, root};
	if (const int error = FoldSavePath(root->fd, relative)) return SaveHostError(error, root);
	struct stat info {};
	if (::fstatat(root->fd, relative.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) != 0) return SaveHostError(errno, root);
	if (S_ISLNK(info.st_mode)) return {0, "KERNEL_SAVE_SYMLINK", root};
	if (S_ISDIR(info.st_mode)) return {KERNEL_ERROR_EISDIR, nullptr, root};
	if (!S_ISREG(info.st_mode) || info.st_nlink != 1) return {0, "KERNEL_SAVE_FILE_KIND", root};
	// As open does, resize only the inode fstat has checked.
	GuestRoot file;
	file.fd = ::openat(root->fd, relative.c_str(), O_WRONLY | O_NONBLOCK | SAVE_OPEN_CONFINEMENT);
	if (file.fd < 0) return SaveHostError(errno, root);
	if (::fstat(file.fd, &info) != 0) return SaveHostError(errno, root);
	if (!S_ISREG(info.st_mode) || info.st_nlink != 1) return {0, "KERNEL_SAVE_FILE_KIND", root};
	if (::ftruncate(file.fd, off_t(length)) != 0) return SaveHostError(errno, root);
	return {OK, nullptr, root};
#else
	return {0, "KERNEL_SAVE_PLATFORM_CONFINEMENT"};
#endif
} catch (const std::bad_alloc&) {
	return {0, "KERNEL_SAVE_PATH_ALLOC"};
}

// Same results as KernelFtruncate, on private writable root descriptors only.
KernelResult FtruncateSaveData(int descriptor, int64_t length) {
	if (descriptor < DESCRIPTOR_MIN) return {KERNEL_ERROR_EBADF};
	if (length < 0 || ::Libs::Network::Net::IsSocket(descriptor)) return {KERNEL_ERROR_EINVAL};
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (!g_files) return {0, "KERNEL_SAVE_LIFECYCLE"};
	std::shared_ptr<GuestDescriptor> file;
	const auto found = g_files->FindDirectory(descriptor, &file, true);
	if (!file && !found.refusal) return found;
	if (!file || !file->root || !file->root->private_save) return {0, "KERNEL_FTRUNCATE_DESCRIPTOR"};
	const auto& root = file->root;
	if (!root->live.load(std::memory_order_acquire)) return {0, SAVE_ROOT_RETIRED};
	if (!file->writable) return {KERNEL_ERROR_EBADF, nullptr, root};
	if (file->directory || file->host < 0) return {KERNEL_ERROR_EINVAL, nullptr, root};
	struct stat info {};
	if (::fstat(file->host, &info) != 0) return SaveHostError(errno, root);
	if (!S_ISREG(info.st_mode) || info.st_nlink > 1) return {0, "KERNEL_SAVE_FILE_KIND", root};
	return {::ftruncate(file->host, off_t(length)) == 0 ? OK : KERNEL_ERROR_EIO, nullptr, root};
#else
	return {0, "KERNEL_SAVE_PLATFORM_CONFINEMENT"};
#endif
}

KernelResult RenameSaveData(const std::string& from, const std::string& to) try {
#if defined(KYTY_FEX_HOST_FS) && defined(RENAME_NOFOLLOW_ANY) && defined(RENAME_RESOLVE_BENEATH)
	std::string point, to_point, source, destination;
	if (ConfineSave(from, &point, &source) != 0 || ConfineSave(to, &to_point, &destination) != 0 || point != to_point) return {0, "KERNEL_SAVE_RENAME_PATH"};
	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (!g_mount_points) return {0, "KERNEL_SAVE_LIFECYCLE"};
	const auto root = g_mount_points->PinRoot(point);
	if (!root || !root->private_save || !MountIdentityCurrent(point, root)) return {0, SAVE_ROOT_RETIRED};
	if (source.empty()) return {KERNEL_ERROR_ENOENT, nullptr, root};
	if (destination.empty()) return {KERNEL_ERROR_EIO, nullptr, root};
	if (const int error = FoldSavePath(root->fd, source)) return SaveHostError(error, root);
	if (const int error = FoldSavePath(root->fd, destination)) return SaveHostError(error, root);
	struct stat info {};
	if (::fstatat(root->fd, source.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) != 0) return SaveHostError(errno, root);
	if (S_ISLNK(info.st_mode)) return {0, "KERNEL_SAVE_SYMLINK", root};
	if (S_ISDIR(info.st_mode)) return {KERNEL_ERROR_ENOENT, nullptr, root};
	if (!S_ISREG(info.st_mode) || info.st_nlink != 1) return {0, "KERNEL_SAVE_FILE_KIND", root};
	if (::fstatat(root->fd, destination.c_str(), &info, SAVE_LOOKUP_CONFINEMENT) == 0) {
		if (S_ISLNK(info.st_mode)) return {0, "KERNEL_SAVE_SYMLINK", root};
		if (S_ISDIR(info.st_mode)) return {KERNEL_ERROR_EIO, nullptr, root};
		if (!S_ISREG(info.st_mode) || info.st_nlink != 1) return {0, "KERNEL_SAVE_FILE_KIND", root};
	} else if (errno != ENOENT) return SaveHostError(errno, root);
	if (const int error = CreateSaveParents(root->fd, destination)) return SaveHostError(error, root);
	if (::renameatx_np(root->fd, source.c_str(), root->fd, destination.c_str(), RENAME_NOFOLLOW_ANY | RENAME_RESOLVE_BENEATH) != 0) return SaveHostError(errno, root);
	return {OK, nullptr, root};
#else
	return {0, "KERNEL_SAVE_RENAME_PLATFORM_CONFINEMENT"};
#endif
} catch (const std::bad_alloc&) {
	return {0, "KERNEL_SAVE_PATH_ALLOC"};
}

KernelResult UnlinkTemp(const std::string& path) {
#if defined(KYTY_FEX_HOST_FS)
	const auto normalized = NormalizeGuestPath(path);
	if (!normalized.starts_with("/temp0/")) return {0, "KERNEL_UNLINK_MOUNT"};
	auto relative = Common::PathFromUtf8(normalized.substr(sizeof("/temp0/") - 1));
	if (relative.empty() || !relative.has_filename() ||
	    std::ranges::any_of(relative, [](const auto& part) { return part == "." || part == ".."; })) {
		return {0, "KERNEL_UNLINK_PATH"};
	}

	if (Common::IsArchivePath(relative)) return {0, "KERNEL_UNLINK_ARCHIVE_PATH"};

	std::lock_guard mounts(g_guest_fs_mount_lifecycle);
	if (!g_mount_points) return {0, "KERNEL_UNLINK_LIFECYCLE"};
	const auto root = g_mount_points->PinRoot("/temp0/");
	if (!MountIdentityCurrent("/temp0/", root) || root->fd < 0) return {0, "KERNEL_UNLINK_PRIVATE_ROOT"};

	constexpr int lookup_flags = AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH;
	const auto refusal = [](int error) -> const char* {
		if (error == ELOOP) return "KERNEL_UNLINK_SYMLINK";
		if (error == EXDEV || error == ENOTCAPABLE) return "KERNEL_UNLINK_ESCAPE";
		return nullptr;
	};
	const auto lookup_error = [&](int error) -> KernelResult {
		const auto* reason = refusal(error);
		return {reason ? 0 : KERNEL_ERROR_ENOENT, reason};
	};
	struct stat info {};
	int status = ::fstatat(root->fd, relative.c_str(), &info, lookup_flags);
	if (status != 0 && errno == ENOENT && ::fpathconf(root->fd, _PC_CASE_SENSITIVE) != 0) {
		// Native also folds case on a miss. Browse from the pinned root so a differently spelled symlink cannot escape.
		std::filesystem::path parent = ".";
		for (const auto& part: relative) {
			auto candidate = parent / part;
			if (::fstatat(root->fd, candidate.c_str(), &info, lookup_flags) != 0) {
				if (errno != ENOENT) return lookup_error(errno);
				const int fd = ::openat(root->fd, parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW_ANY | O_RESOLVE_BENEATH);
				if (fd < 0) return lookup_error(errno);
				std::unique_ptr<DIR, decltype(&::closedir)> listing(::fdopendir(fd), ::closedir);
				if (!listing) {
					const int error = errno;
					::close(fd);
					return lookup_error(error);
				}
				const dirent* entry = nullptr;
				do {
					entry = ::readdir(listing.get());
				} while (entry && !Common::EqualNoCase(entry->d_name, part.native()));
				if (!entry) return {KERNEL_ERROR_ENOENT};
				candidate = parent / entry->d_name;
			}
			parent = std::move(candidate);
		}
		relative = std::move(parent);
		if (Common::IsArchivePath(relative)) return {0, "KERNEL_UNLINK_ARCHIVE_PATH"};
		status = ::fstatat(root->fd, relative.c_str(), &info, lookup_flags);
	}
	if (status != 0) return lookup_error(errno);
	if (S_ISLNK(info.st_mode)) return {0, "KERNEL_UNLINK_SYMLINK"};
	if (S_ISDIR(info.st_mode)) return {KERNEL_ERROR_EPERM};

	// On Darwin both native unlink paths remove the directory entry, even for an open file.
	if (::unlinkat(root->fd, relative.c_str(), lookup_flags) != 0) {
		if (const auto* reason = refusal(errno)) return {0, reason};
		return {KERNEL_ERROR_EIO};
	}
	return {OK};
#else
	(void)path;
	return {0, "KERNEL_UNLINK_PLATFORM_CONFINEMENT"};
#endif
}

#endif

#if defined(KYTY_FEX_GUEST)
ReadResult ReadFex(int descriptor, uint64_t count, GuestValidate validate, GuestCopy copy, void* context,const uint64_t* position,PrepareGuest prepare,bool fiber_active) {
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	if (g_files == nullptr) return {-1, 0, "READ_LIFECYCLE"};
	if (Network::Net::IsSocket(descriptor)) return {-1, Posix::POSIX_EBADF};
	return g_files->ReadFex(descriptor, count, validate, copy, context,position,prepare,fiber_active);
#else
	return {-1, 0, "READ_PLATFORM_CONFINEMENT"};
#endif
}
#if defined(KYTY_FEX_HOST_FS)
ReadResult FileDescriptors::ReadFex(int descriptor, uint64_t count, GuestValidate validate, GuestCopy copy, void* context,const uint64_t* position,PrepareGuest prepare,bool fiber_active) {
	Common::LockGuard lock(m_mutex);
	if (descriptor < DESCRIPTOR_MIN || size_t(descriptor - DESCRIPTOR_MIN) >= m_files.size()) return {-1, Posix::POSIX_EBADF};
	const auto& slot = m_files[size_t(descriptor - DESCRIPTOR_MIN)];
	const auto file = slot != nullptr ? slot->guest_descriptor : nullptr;
	if (!file || (!file->random && (!file->root || (!file->directory && file->host < 0)))) return {-1, Posix::POSIX_EBADF};
	const bool save = file->root && file->root->private_save;
	if (save && !file->root->live.load(std::memory_order_acquire)) return {-1, 0, SAVE_ROOT_RETIRED};
	if (!file->readable || (file->directory && position)) return {-1, Posix::POSIX_EBADF};
	if (file->random && position) return {-1, 0, "READ_DEVICE_POSITION"};
	if (file->reading) return {-1, 0, "READ_REENTRANT"};
	if ((position || !prepare) && count > 0x10000) return {-1, 0, "READ_COUNT_LIMIT"};
	if (count > INT_MAX) return {-1, Posix::POSIX_EINVAL};
	if (count == 0) return {0, 0};
	if (file->directory && fiber_active) return {-1, 0, "KERNEL_DIRECTORY_FIBER"};
	std::unique_lock cursor(file->directory_mutex,std::defer_lock);
	if (file->directory) cursor.lock();
	const uint64_t offset=position ? *position : file->offset;
	if (offset > uint64_t(INT64_MAX) - count) return {-1, 0, "READ_OFFSET_LIMIT"};
	if (validate == nullptr) return {-1, 0, "READ_VALIDATION_MISSING"};
	if (copy == nullptr) return {-1, 0, "READ_COPY_MISSING"};
	file->reading = true;
	struct Reading { GuestDescriptor& file; ~Reading() { file.reading = false; } } reading {*file};
	std::array<uint8_t, 0x10000> bounce;
	uint64_t total = 0;
	while (total < count) {
		const auto chunk = std::min<uint64_t>(count-total,bounce.size());
		int64_t got = int64_t(chunk);
		if (file->random) {
			::arc4random_buf(bounce.data(), size_t(chunk));
		} else if (file->directory) {
			const auto& packed=*file->directory;
			if (offset+total>=packed.size()) break;
			got=int64_t(std::min<uint64_t>(chunk,packed.size()-(offset+total)));
			std::memcpy(bounce.data(),packed.data()+offset+total,size_t(got));
		} else {
			if (file->host < 0) return {-1, 0, "READ_DESCRIPTOR_RETIRED"};
			got = ::pread(file->host,bounce.data(),size_t(chunk),off_t(offset+total));
			if (got < 0) {
				int error=0;
				switch (errno) {
					case EBADF: error=Posix::POSIX_EBADF; break;
					case EINTR: error=Posix::POSIX_EINTR; break;
					case EIO: error=Posix::POSIX_EIO; break;
					case EAGAIN: error=Posix::POSIX_EAGAIN; break;
					case EINVAL: error=Posix::POSIX_EINVAL; break;
					case ENOMEM: error=Posix::POSIX_ENOMEM; break;
					case EOVERFLOW: error=Posix::POSIX_EOVERFLOW; break;
					default: return {-1,0,"READ_HOST_ERROR_UNQUALIFIED"};
				}
				if (total != 0) break;
				return {-1,error};
			}
		}
		if (uint64_t(got) > chunk) return {-1, 0, "READ_HOST_COUNT"};
		if (got == 0) break;
		if (prepare) prepare(total,uint64_t(got),context);
		if (const char* error = validate(context)) return {-1, 0, error};
		if (save && !file->root->live.load(std::memory_order_acquire)) return {-1, 0, SAVE_ROOT_RETIRED};
		if (const char* error = copy(bounce.data(),uint64_t(got),context)) return {-1, 0, error};
		if (!file->random && !file->directory && file->host < 0) return {-1, 0, "READ_DESCRIPTOR_RETIRED"};
		total += uint64_t(got);
		if (!position && !file->random) file->offset=offset+total;
		if (uint64_t(got) < chunk) break;
	}
	if (save && !file->root->live.load(std::memory_order_acquire)) return {-1, 0, SAVE_ROOT_RETIRED};
	return {int64_t(total), 0};
}
#endif
#endif

#if defined(KYTY_FEX_GUEST)
CloseResult CloseGuest(int descriptor,bool fiber_active,bool legacy_regular) {
#if defined(KYTY_FEX_HOST_FS)
	std::lock_guard lifecycle(g_guest_fs_lifecycle);
	if (g_files == nullptr) return {-1, 0, "CLOSE_LIFECYCLE"};
	if (Network::Net::IsSocket(descriptor)) return {-1, Posix::POSIX_EBADF};
	return g_files->CloseGuest(descriptor,fiber_active,legacy_regular);
#else
	return {-1, 0, "CLOSE_PLATFORM_CONFINEMENT"};
#endif
}
#if defined(KYTY_FEX_HOST_FS)
CloseResult FileDescriptors::CloseGuest(int descriptor,bool fiber_active,bool legacy_regular) {
	Common::LockGuard lock(m_mutex);
	if (descriptor < DESCRIPTOR_MIN || size_t(descriptor - DESCRIPTOR_MIN) >= m_files.size()) return {-1, Posix::POSIX_EBADF};
	const auto index = size_t(descriptor - DESCRIPTOR_MIN);
	const auto file = m_files[index];
	if (file == nullptr) return {-1, Posix::POSIX_EBADF};
	const auto& descriptor_owner = file->guest_descriptor;
	if (!descriptor_owner || (!descriptor_owner->random && (!descriptor_owner->root || (!descriptor_owner->directory && descriptor_owner->host < 0)))) return {-1, Posix::POSIX_EBADF};
	if (fiber_active && (descriptor_owner->random || (!descriptor_owner->directory && !legacy_regular))) return {-1,0,"CLOSE_FIBER"};
	m_files[index].reset();
	Descriptors::Release(descriptor);
	if (descriptor_owner->directory || descriptor_owner->random) return {0, 0};
	const int host = file->guest_descriptor->host;
	file->guest_descriptor->host = -1;
	if (::close(host) == 0) return {0, 0};
	if (errno == EINTR) return {-1, 0, "CLOSE_EINTR_UNQUALIFIED"};
	if (errno == EIO) return {-1, 0, "CLOSE_EIO_UNQUALIFIED"};
	return {-1, 0, "CLOSE_HOST_ERROR_UNQUALIFIED"};
}
#endif
#endif

// NOLINTNEXTLINE(readability-function-cognitive-complexity)
int KYTY_SYSV_ABI KernelOpen(const char* path, int flags, uint16_t mode) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	auto flags_u = static_cast<uint32_t>(flags);

	LOGF("\t path = %s\n"
	     "\t flags = %08" PRIx32 "\n"
	     "\t mode = %04" PRIx16 "\n",
	     path, flags_u, mode);

	bool append    = (flags_u & 0x0008u) != 0;
	bool fsync     = (flags_u & 0x0080u) != 0;
	bool sync      = (flags_u & 0x0080u) != 0;
	bool creat     = (flags_u & 0x0200u) != 0;
	bool trunc     = (flags_u & 0x0400u) != 0;
	bool excl      = (flags_u & 0x0800u) != 0;
	bool dsync     = (flags_u & 0x1000u) != 0;
	bool direct    = (flags_u & 0x00010000u) != 0;
	bool directory = (flags_u & 0x00020000u) != 0;

	if (direct) {
		LOGF("\t O_DIRECT ignored on host file backend\n");
	}

	flags_u &= 0x3u;

	Common::File::Mode rw_mode = Common::File::Mode::Read;

	switch (flags_u) {
		case 0: rw_mode = Common::File::Mode::Read; break;
		case 1: rw_mode = Common::File::Mode::Write; break;
		case 2: rw_mode = Common::File::Mode::ReadWrite; break;
		default: EXIT("invalid flag_u: %u\n", flags_u);
	}

	EXIT_NOT_IMPLEMENTED(directory && rw_mode != Common::File::Mode::Read);
	EXIT_NOT_IMPLEMENTED(directory && (trunc || creat));

	const auto file       = std::make_shared<File>();
	const int  descriptor = g_files->CreateDescriptor(file);

	file->name          = path;
	file->readable      = rw_mode != Common::File::Mode::Write;
	file->writable      = rw_mode != Common::File::Mode::Read;
	file->append        = append;
	file->sync_writes   = fsync || sync || dsync;
	file->close_on_exec = (static_cast<uint32_t>(flags) & 0x00100000u) != 0;

	if (!directory && IsRandomDevice(file->name)) {
		file->real_name = file->name;
		file->special   = SpecialFile::Random;
		file->opened    = true;

		LOGF_COLOR(Log::Color::Green, "\tOpen device: %s, [ok]\n",
		           Common::PathToString(file->real_name).c_str());

		return descriptor;
	}

	IoStats::Timer io(IoStats::Api::Open);
	bool read_only  = false;
	file->real_name = g_mount_points->ResolvePath(file->name, &read_only);
	if (file->real_name.empty()) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_ENOENT;
	}

	const auto info = Common::File::GetInfo(file->real_name);
	const bool dir_exist = info && !info->is_file;
	const bool file_exist = info && info->is_file;

	// A missing path opened without O_CREAT is ENOENT
	if (!creat && !dir_exist && !file_exist) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_ENOENT;
	}

	if (excl && creat && info) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_EEXIST;
	}

	// Only O_CREAT of a missing path writes.
	if (read_only && (rw_mode != Common::File::Mode::Read || trunc || !info)) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_EROFS;
	}

	if (trunc && rw_mode == Common::File::Mode::Read) {
		g_files->DeleteDescriptor(descriptor);
		return KERNEL_ERROR_EACCES;
	}

	if (directory || dir_exist) {
		if (!dir_exist) {
			g_files->DeleteDescriptor(descriptor);
			return KERNEL_ERROR_ENOTDIR;
		}

		// Games open a folder for writing, take the error and go on (FreeBSD open(2): EISDIR).
		if (rw_mode != Common::File::Mode::Read) {
			LOGF_COLOR(Log::Color::Red, "\tOpen dir for writing: %s, [fail]\n",
			           Common::PathToString(file->real_name).c_str());
			g_files->DeleteDescriptor(descriptor);
			return KERNEL_ERROR_EISDIR;
		}

		const auto entries = GetGuestDirEntries(file->real_name);
		file->dirents      = PackDirents(entries);
		file->dents_offset = 0;
		file->directory    = true;

		LOGF_COLOR(Log::Color::Green, "\tOpen dir: %s, entries = %" PRIu32 ", [ok]\n",
		           Common::PathToString(file->real_name).c_str(),
		           static_cast<uint32_t>(entries.size()));

		for (const auto& f: entries) {
			LOGF("\t\t%s %s\n", f.is_file ? "[file]" : "[dir ]", f.name.c_str());
		}
	} else {
		bool result = false;

		if (creat && (!file_exist || trunc)) {
			Common::File::CreateDirectories(file->real_name.parent_path());
			result = file->f.Create(file->real_name);

			LOGF_COLOR(result ? Log::Color::Green : Log::Color::Red, "\tCreate: %s, %s\n",
			           Common::PathToString(file->real_name).c_str(), result ? "[ok]" : "[fail]");
		} else if (auto served = rw_mode == Common::File::Mode::Read
		                             ? UnrealCommandLine(file->name, file->real_name)
		                             : std::nullopt) {
			// Common::File has no in-memory mode: serve a host temp copy, one per descriptor.
			const auto copy_path = std::filesystem::temp_directory_path() /
			                       ("kyty-" + std::to_string(descriptor) + "-" +
			                        Common::PathToString(file->real_name.filename()));
			Common::File copy;
			if (copy.Create(copy_path)) {
				copy.Write(served->data(), static_cast<uint32_t>(served->size()));
				copy.Close();
				result = file->f.Open(copy_path, rw_mode);
			}
			if (!result) {
				result = file->f.Open(file->real_name, rw_mode);
			}

			LOGF_COLOR(result ? Log::Color::Green : Log::Color::Red,
			           "\tOpen: %s, served command line: %s, %s\n",
			           Common::PathToString(file->real_name).c_str(), served->c_str(),
			           result ? "[ok]" : "[fail]");
		} else {
			result = file->f.Open(file->real_name, rw_mode);
			if (result && IoStats::Enabled()) {
				IoStats::NoteOpenedPath(IoStats::Api::Open, std::filesystem::hash_value(file->real_name));
			}

			LOGF_COLOR(result ? Log::Color::Green : Log::Color::Red, "\tOpen: %s, %s\n",
			           Common::PathToString(file->real_name).c_str(), result ? "[ok]" : "[fail]");
			if (SyncTrace::Enabled()) {
				const auto name = Common::PathToString(file->real_name);
				SyncTrace::Note("OPEN %s %s", result ? "ok" : "fail", name.c_str());
			}
		}

		if (result && trunc) {
			result = file->f.Truncate(0);
		}

		if (result && append) {
			file->f.Seek(file->f.Size());
		}

		if (!result || file->f.IsInvalid()) {
			g_files->DeleteDescriptor(descriptor);
			return KERNEL_ERROR_EACCES;
		}
	}

	file->opened = true;
	return descriptor;
}

int KYTY_SYSV_ABI KernelClose(int d) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (::Libs::Network::Net::IsSocket(d)) {
		const auto result = ::Libs::Network::Net::SocketClose(d);
		return (result == OK ? OK : PosixToKernel(::Libs::Network::NetToPosix(result)));
	}

	auto file = g_files->TakeFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	LOGF("\tClose: %s\n", Common::PathToString(file->real_name).c_str());

	IoStats::Timer io(IoStats::Api::Close);
	file.reset();

	return OK;
}

int KYTY_SYSV_ABI KernelFcntl(int d, int command, int arg) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	const auto file = g_files->GetFile(d);
	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	switch (command) {
		case 1: return file->close_on_exec.load(std::memory_order_relaxed); // F_GETFD
		case 2: // F_SETFD, FD_CLOEXEC
			file->close_on_exec.store((arg & 1) != 0, std::memory_order_relaxed);
			return OK;
		default: return KERNEL_ERROR_EINVAL;
	}
}

int64_t KYTY_SYSV_ABI KernelRead(int d, void* buf, size_t nbytes) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (::Libs::Network::Net::IsSocket(d)) {
		const auto result = ::Libs::Network::Net::Recv(d, buf, nbytes, 0);
		return (result >= 0 ? result : PosixToKernel(*Posix::GetErrorAddr()));
	}

	const auto file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	if (nbytes > INT_MAX) {
		return KERNEL_ERROR_EINVAL;
	}
	if (file->directory) {
		Common::LockGuard lock(file->mutex);
		const auto        bytes = ReadDirectory(file.get(), buf, nbytes);
		LOGF("\tRead %" PRIu64 " directory bytes from: %s\n", bytes,
		     Common::PathToString(file->real_name).c_str());
		return static_cast<int64_t>(bytes);
	}

	if (file->special == SpecialFile::Random) {
		FillRandomBuffer(buf, nbytes);

		LOGF("\tRead %" PRIu64 " random bytes from: %s\n", static_cast<uint64_t>(nbytes),
		     Common::PathToString(file->real_name).c_str());

		return static_cast<int64_t>(nbytes);
	}

	IoStats::Timer io(IoStats::Api::Read);
	file->mutex.Lock();
	io.Locked();

	bool       is_invalid = file->f.IsInvalid();
	const auto pos        = file->f.Tell();
	const auto file_size  = file->f.Size();
	const auto remaining  = pos < file_size ? file_size - pos : 0;
	Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buf),
	                         std::min<uint64_t>(nbytes, remaining));
	uint32_t bytes_read = 0;
	const bool read_ok = file->f.ReadIntoGuest(buf, static_cast<uint32_t>(nbytes), &bytes_read);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileReadBytes, bytes_read);

	file->mutex.Unlock();
	io.Done(bytes_read);

	if (is_invalid || (!read_ok && bytes_read == 0)) {
		LOGF("\tfile read failed\n");
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tRead %u bytes from: %s\n", bytes_read, Common::PathToString(file->real_name).c_str());
	if (Graphics::MipStats::Reporting()) {
		Graphics::MipStats::NoteFileRead(
		    std::hash<std::string> {}(Common::PathToString(file->real_name)),
		    static_cast<uint64_t>(pos), reinterpret_cast<uint64_t>(buf), bytes_read);
	}
	if (SyncTrace::Enabled()) {
		const auto name = Common::PathToString(file->real_name);
		SyncTrace::Note("READ fd=%d want=%llu got=%u pos=%lld %s", d,
		                static_cast<unsigned long long>(nbytes), bytes_read,
		                static_cast<long long>(pos), name.c_str());
	}

	return bytes_read;
}

// A write that put nothing in the file reports why; after a partial one the count is the result.
static int64_t WriteResult(int64_t bytes_written, int error) {
	if (error == 0 || bytes_written != 0) {
		return bytes_written;
	}
	LOGF("\tfile write failed: errno=%d\n", error);
	switch (error) {
		case EFAULT: return KERNEL_ERROR_EFAULT;
		case ENOSPC: return KERNEL_ERROR_ENOSPC;
		case EFBIG: return KERNEL_ERROR_EFBIG;
		default: return KERNEL_ERROR_EIO;
	}
}

int64_t KYTY_SYSV_ABI KernelWrite(int d, const void* buf, size_t nbytes) {
	PRINT_NAME();

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (d == 1 || d == 2) {
		auto*      out      = (d == 1 ? stdout : stderr);
		// The C library may hand the guest pointer to the host as is, which fails on a page the GPU owns.
		const auto written =
		    Memory::IsCpuReadable(reinterpret_cast<uint64_t>(buf), nbytes)
		        ? static_cast<size_t>(Common::WriteGuestCopies(
		              buf, nbytes,
		              [out](const char* piece, uint32_t size) {
			              return static_cast<int64_t>(std::fwrite(piece, 1, size, out));
		              }))
		        : std::fwrite(buf, 1, nbytes, out);
		const auto flush_ok = std::fflush(out) == 0;

		if (written != nbytes || !flush_ok) {
			return KERNEL_ERROR_EIO;
		}

		return static_cast<int64_t>(written);
	}

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	if (::Libs::Network::Net::IsSocket(d)) {
		const auto result = ::Libs::Network::Net::Send(d, buf, nbytes, 0);
		return (result >= 0 ? result : PosixToKernel(*Posix::GetErrorAddr()));
	}

	const auto file = g_files->GetFile(d);

	if (file == nullptr || !file->writable) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_NOT_IMPLEMENTED(file->directory);
	EXIT_NOT_IMPLEMENTED(file->special != SpecialFile::None);

	EXIT_NOT_IMPLEMENTED(nbytes > UINT_MAX);

	file->mutex.Lock();

	bool     is_invalid    = file->f.IsInvalid();
	uint32_t bytes_written = 0;
	if (file->append) {
		file->f.Seek(file->f.Size());
	}
	const int error = file->f.WriteFromGuest(buf, static_cast<uint32_t>(nbytes), &bytes_written,
	                                         Memory::IsCpuReadable);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileWriteBytes, bytes_written);
	if (file->sync_writes) {
		file->f.Flush();
	}

	file->mutex.Unlock();

	if (is_invalid) {
		LOGF("\tfile is invalid\n");
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tWrite %u bytes to: %s\n", bytes_written, Common::PathToString(file->real_name).c_str());

	return WriteResult(bytes_written, error);
}

int64_t KYTY_SYSV_ABI KernelPread(int d, void* buf, size_t nbytes, int64_t offset) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (offset < 0) {
		return KERNEL_ERROR_EINVAL;
	}

	const auto file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_NOT_IMPLEMENTED(file->directory);

	EXIT_NOT_IMPLEMENTED(nbytes > UINT_MAX);

	if (file->special == SpecialFile::Random) {
		FillRandomBuffer(buf, nbytes);

		LOGF("\tRead %" PRIu64 " random bytes (pos = %" PRId64 ") from: %s\n",
		     static_cast<uint64_t>(nbytes), offset, Common::PathToString(file->real_name).c_str());

		return static_cast<int64_t>(nbytes);
	}

	IoStats::Timer io(IoStats::Api::Pread);
	file->mutex.Lock();
	io.Locked();

	bool       is_invalid = file->f.IsInvalid();
	auto       pos        = file->f.Tell();
	const auto file_size  = file->f.Size();
	const auto remaining =
	    static_cast<uint64_t>(offset) < file_size ? file_size - static_cast<uint64_t>(offset) : 0;
	Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buf),
	                         std::min<uint64_t>(nbytes, remaining));
	uint32_t bytes_read = 0;
	const bool read_ok = file->f.Seek(offset) && file->f.ReadIntoGuest(buf, static_cast<uint32_t>(nbytes), &bytes_read);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileReadBytes, bytes_read);
	const bool restored = file->f.Seek(pos);

	file->mutex.Unlock();
	io.Done(bytes_read);

	if (is_invalid || !restored || (!read_ok && bytes_read == 0)) {
		LOGF("\tfile read failed\n");
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tRead %u bytes (pos = %" PRId64 ") from: %s\n", bytes_read, offset,
	     Common::PathToString(file->real_name).c_str());

	return bytes_read;
}

static int ValidateIovecs(const KernelIovec* iov, int iovcnt, int64_t offset,
                          std::vector<KernelIovec>* buffers, size_t* total) {
	constexpr int MaxIov = 1024;
	if (iovcnt < 0 || iovcnt > MaxIov || offset < 0) {
		return KERNEL_ERROR_EINVAL;
	}
	if (iov == nullptr && iovcnt != 0) {
		return KERNEL_ERROR_EFAULT;
	}

	if (iovcnt != 0) {
		buffers->assign(iov, iov + iovcnt);
	}
	*total = 0;
	for (const auto& buffer: *buffers) {
		if (buffer.iov_len > INT_MAX - *total) {
			return KERNEL_ERROR_EINVAL;
		}
		if (buffer.iov_base == nullptr && buffer.iov_len != 0) {
			return KERNEL_ERROR_EFAULT;
		}
		*total += buffer.iov_len;
	}
	return OK;
}

int64_t KYTY_SYSV_ABI KernelPreadv(int d, const KernelIovec* iov, int iovcnt, int64_t offset) {
	PRINT_NAME();

	std::vector<KernelIovec> buffers;
	size_t                   total = 0;
	const int                error = ValidateIovecs(iov, iovcnt, offset, &buffers, &total);
	if (error != OK) {
		return error;
	}

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}
	if (::Libs::Network::Net::IsSocket(d)) {
		return KERNEL_ERROR_ESPIPE;
	}
	const auto file = g_files->GetFile(d);
	if (file == nullptr || !file->readable) {
		return KERNEL_ERROR_EBADF;
	}

	IoStats::Timer    io(IoStats::Api::Preadv);
	Common::LockGuard lock(file->mutex);
	io.Locked();
	if (file->directory) {
		return KERNEL_ERROR_EISDIR;
	}
	if (total == 0) {
		return 0;
	}
	if (file->special == SpecialFile::Random) {
		for (const auto& buffer: buffers) {
			if (buffer.iov_len != 0) {
				Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buffer.iov_base),
				                         buffer.iov_len);
				FillRandomBuffer(buffer.iov_base, buffer.iov_len);
			}
		}
		return static_cast<int64_t>(total);
	}
	if (file->f.IsInvalid()) {
		return KERNEL_ERROR_EIO;
	}

	const auto position  = file->f.Tell();
	const auto file_size = file->f.Size();
	if (!file->f.Seek(static_cast<uint64_t>(offset))) {
		return KERNEL_ERROR_EIO;
	}
	auto    remaining  = static_cast<uint64_t>(offset) < file_size ? file_size - offset : 0;
	int64_t bytes_read = 0;
	bool read_ok = true;
	for (const auto& buffer: buffers) {
		if (remaining == 0) {
			break;
		}
		if (buffer.iov_len == 0) {
			continue;
		}
		const auto count = static_cast<uint32_t>(std::min<uint64_t>(buffer.iov_len, remaining));
		Memory::InvalidateMemory(reinterpret_cast<uint64_t>(buffer.iov_base), count);
		uint32_t bytes = 0;
		read_ok = file->f.ReadIntoGuest(buffer.iov_base, count, &bytes);
		Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileReadBytes, bytes);
		bytes_read += bytes;
		remaining -= bytes;
		if (bytes < count || !read_ok) {
			break;
		}
	}
	if (!file->f.Seek(position) || (!read_ok && bytes_read == 0)) {
		return KERNEL_ERROR_EIO;
	}
	io.Done(static_cast<uint64_t>(bytes_read));
	LOGF("\tReadv %" PRId64 " bytes (pos = %" PRId64 ", iovcnt = %d) from: %s\n", bytes_read,
	     offset, iovcnt, Common::PathToString(file->real_name).c_str());
	return bytes_read;
}

int64_t KYTY_SYSV_ABI KernelPwrite(int d, const void* buf, size_t nbytes, int64_t offset) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (offset < 0) {
		return KERNEL_ERROR_EINVAL;
	}

	const auto file = g_files->GetFile(d);

	if (file == nullptr || !file->writable) {
		return KERNEL_ERROR_EBADF;
	}

	EXIT_NOT_IMPLEMENTED(file->directory);
	EXIT_NOT_IMPLEMENTED(file->special != SpecialFile::None);

	EXIT_NOT_IMPLEMENTED(nbytes > UINT_MAX);

	file->mutex.Lock();

	bool     is_invalid    = file->f.IsInvalid();
	auto     pos           = file->f.Tell();
	uint32_t bytes_written = 0;
	file->f.Seek(file->append ? file->f.Size() : static_cast<uint64_t>(offset));
	const int error = file->f.WriteFromGuest(buf, static_cast<uint32_t>(nbytes), &bytes_written,
	                                         Memory::IsCpuReadable);
	Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileWriteBytes, bytes_written);
	if (file->sync_writes) {
		file->f.Flush();
	}
	file->f.Seek(pos);

	file->mutex.Unlock();

	if (is_invalid) {
		LOGF("\tfile is invalid\n");
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tWrite %u bytes (pos = %" PRId64 ") to: %s\n", bytes_written, offset,
	     Common::PathToString(file->real_name).c_str());

	return WriteResult(bytes_written, error);
}

static int64_t Writev(int d, const KernelIovec* iov, int iovcnt, std::optional<int64_t> offset) {
	std::vector<KernelIovec> buffers;
	size_t                   total = 0;
	const int error = ValidateIovecs(iov, iovcnt, offset.value_or(0), &buffers, &total);
	if (error != OK) {
		return error;
	}

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}
	if (::Libs::Network::Net::IsSocket(d)) {
		return KERNEL_ERROR_ESPIPE;
	}
	const auto file = g_files->GetFile(d);
	if (file == nullptr || !file->writable) {
		return KERNEL_ERROR_EBADF;
	}
	Common::LockGuard lock(file->mutex);
	if (file->directory) {
		return KERNEL_ERROR_EISDIR;
	}
	if (file->special != SpecialFile::None) {
		return KERNEL_ERROR_EINVAL;
	}
	if (total == 0) {
		return 0;
	}
	if (file->f.IsInvalid()) {
		return KERNEL_ERROR_EIO;
	}

	const auto position = file->f.Tell();
	auto       target   = position;
	if (file->append) {
		target = file->f.Size();
	} else if (offset) {
		target = static_cast<uint64_t>(*offset);
	}
	if (target > static_cast<uint64_t>(INT64_MAX) - total) {
		return KERNEL_ERROR_EFBIG;
	}
	if ((offset || file->append) && !file->f.Seek(target)) {
		return KERNEL_ERROR_EIO;
	}

	int64_t bytes_written = 0;
	int     write_error   = 0;
	for (const auto& buffer: buffers) {
		if (buffer.iov_len == 0) {
			continue;
		}
		uint32_t bytes = 0;
		write_error = file->f.WriteFromGuest(buffer.iov_base, static_cast<uint32_t>(buffer.iov_len), &bytes,
		                                     Memory::IsCpuReadable);
		Common::DebugCounters::Add(Common::DebugCounters::Counter::GuestFileWriteBytes, bytes);
		bytes_written += bytes;
		if (bytes < buffer.iov_len) {
			break;
		}
	}
	const bool flushed  = !file->sync_writes || file->f.Flush();
	const bool restored = !offset || file->f.Seek(position);
	if (!flushed || !restored) {
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tWritev %" PRId64 " bytes (pos = %" PRIu64 ", iovcnt = %d) to: %s\n", bytes_written,
	     target, iovcnt, Common::PathToString(file->real_name).c_str());
	return WriteResult(bytes_written, write_error);
}

int64_t KYTY_SYSV_ABI KernelWritev(int d, const KernelIovec* iov, int iovcnt) {
	PRINT_NAME();
	return Writev(d, iov, iovcnt, std::nullopt);
}

int64_t KYTY_SYSV_ABI KernelPwritev(int d, const KernelIovec* iov, int iovcnt, int64_t offset) {
	PRINT_NAME();
	return Writev(d, iov, iovcnt, offset);
}

int64_t KYTY_SYSV_ABI KernelLseek(int d, int64_t offset, int whence) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	const auto file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	if (file->special != SpecialFile::None) {
		return KERNEL_ERROR_ESPIPE;
	}

	Common::LockGuard lock(file->mutex);

	if (!file->directory && file->f.IsInvalid()) {
		LOGF("\tfile is invalid\n");
		return KERNEL_ERROR_EIO;
	}

	uint64_t base = 0;
	switch (whence) {
		case 0: break;
		case 1: base = file->directory ? file->dents_offset : file->f.Tell(); break;
		case 2: base = file->directory ? file->dirents.size() : file->f.Size(); break;
		default: return KERNEL_ERROR_EINVAL;
	}

	uint64_t position = 0;
	if (offset >= 0) {
		if (base > static_cast<uint64_t>(INT64_MAX - offset)) {
			return KERNEL_ERROR_EOVERFLOW;
		}
		position = base + static_cast<uint64_t>(offset);
	} else {
		const auto distance = uint64_t {0} - static_cast<uint64_t>(offset);
		if (base < distance) {
			return KERNEL_ERROR_EINVAL;
		}
		position = base - distance;
		if (position > INT64_MAX) {
			return KERNEL_ERROR_EOVERFLOW;
		}
	}

	if (file->directory) {
		file->dents_offset = position;
	} else {
		file->f.Seek(position);
		EXIT_IF(file->f.Tell() != position);
	}

	LOGF("\tLseek (pos = %" PRIu64 ") to: %s\n", position,
	     Common::PathToString(file->real_name).c_str());

	return static_cast<int64_t>(position);
}

int KYTY_SYSV_ABI KernelStat(const char* path, FileStat* sb) {
	PRINT_NAME();

	if (path == nullptr || sb == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	LOGF("\t KernelStat: %s\n", path);

	// The guest root holds only mount points and has no host directory.
	if (std::strcmp(path, "/") == 0) {
		*sb = {.st_mode = 0040777u};
		return OK;
	}

	bool       read_only      = false;
	const auto real_file_name = g_mount_points->ResolvePath(path, &read_only);
	const int  result         = StatHostPath(real_file_name, sb);
	// Show a chmod to read-only on writable mounts; other files keep 0777.
	if (result == OK && !read_only) {
		std::error_code ec;
		const auto      host = std::filesystem::status(real_file_name, ec);
		if (!ec && (host.permissions() & std::filesystem::perms::owner_write) ==
		               std::filesystem::perms::none) {
			sb->st_mode &= ~0222u;
		}
	}
	if (result == OK && Config::UnrealScreenPercentage() != 0) {
		if (const auto served = UnrealCommandLine(path, real_file_name)) {
			SetStatSize(sb, served->size(), false);
		}
	}
	return result;
}

int StatHostPath(const std::filesystem::path& real_file_name, FileStat* sb) {
	const auto info = Common::File::GetInfo(real_file_name);
	if (!info) {
		LOGF("\t file not found\n");
		return KERNEL_ERROR_ENOENT;
	}

	const bool is_dir = !info->is_file;

	FileStat stat {};
	stat.st_mode = 0000777u | (is_dir ? 0040000u : 0100000u);
	// Reading a directory can update its access time, so query the times before enumerating.
	const auto     times = Common::File::GetTimes(real_file_name);
	const uint64_t size =
	    is_dir ? PackDirents(GetGuestDirEntries(real_file_name)).size() : info->size;
	SetStatSize(&stat, size, is_dir);
	SetStatTimes(&stat, times);
	*sb = stat;

	return OK;
}

int KYTY_SYSV_ABI KernelFstat(int d, FileStat* sb) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EPERM;
	}

	if (sb == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	const auto file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	LOGF("\tKernelFstat: %s\n", Common::PathToString(file->real_name).c_str());

	FileStat stat {};
	stat.st_mode = 0000777u | (file->directory ? 0040000u : 0100000u);

	std::optional<Common::File::Times> times;

	if (file->special != SpecialFile::None) {
		stat.st_mode = 0020644u;
		SetStatSize(&stat, 0, false);
	} else if (!file->directory) {
		file->mutex.Lock();

		bool is_invalid = file->f.IsInvalid();
		auto size       = file->f.Size();
		times           = file->f.GetTimes();

		file->mutex.Unlock();

		if (is_invalid) {
			LOGF("\tfile is invalid\n");
			return KERNEL_ERROR_EIO;
		}

		SetStatSize(&stat, size, false);
	} else {
		SetStatSize(&stat, file->dirents.size(), true);
		times = Common::File::GetTimes(file->real_name);
	}

	SetStatTimes(&stat, times);
	*sb = stat;

	return OK;
}

int KYTY_SYSV_ABI KernelTruncate(const char* path, int64_t length) {
	PRINT_NAME();
	if (path == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}
	if (path[0] != '/' || length < 0) {
		return KERNEL_ERROR_EINVAL;
	}
	size_t component_length = 0;
	for (size_t i = 0; path[i] != '\0'; ++i) {
		if (i >= 1023) {
			return KERNEL_ERROR_ENAMETOOLONG;
		}
		if (path[i] == '/') {
			component_length = 0;
		} else if (++component_length > 255) {
			return KERNEL_ERROR_ENAMETOOLONG;
		}
	}
	if (IsRandomDevice(path)) {
		return OK;
	}
	bool       read_only = false;
	const auto real_name = g_mount_points->ResolvePath(path, &read_only);
	if (real_name.empty()) {
		return KERNEL_ERROR_ENOENT;
	}
	if (read_only) {
		const auto info = Common::File::GetInfo(real_name);
		if (!info) {
			return KERNEL_ERROR_ENOENT;
		}
		return info->is_file ? KERNEL_ERROR_EROFS : KERNEL_ERROR_EISDIR;
	}

	std::error_code error;
	const auto      status = std::filesystem::status(real_name, error);
	if (!error) {
		if (!std::filesystem::exists(status)) {
			return HasNonDirectoryAncestor(real_name) ? KERNEL_ERROR_ENOTDIR : KERNEL_ERROR_ENOENT;
		}
		if (std::filesystem::is_directory(status)) {
			return KERNEL_ERROR_EISDIR;
		}
		if (std::filesystem::is_regular_file(status)) {
			std::filesystem::resize_file(real_name, static_cast<uint64_t>(length), error);
		}
	} else if (static_cast<std::errc>(error.default_error_condition().value()) ==
	               std::errc::no_such_file_or_directory &&
	           HasNonDirectoryAncestor(real_name)) {
		return KERNEL_ERROR_ENOTDIR;
	}
	if (error) {
		switch (static_cast<std::errc>(error.default_error_condition().value())) {
			case std::errc::no_such_file_or_directory: return KERNEL_ERROR_ENOENT;
			case std::errc::not_a_directory: return KERNEL_ERROR_ENOTDIR;
			case std::errc::filename_too_long: return KERNEL_ERROR_ENAMETOOLONG;
			case std::errc::permission_denied: return KERNEL_ERROR_EACCES;
			case std::errc::read_only_file_system: return KERNEL_ERROR_EROFS;
			case std::errc::file_too_large: return KERNEL_ERROR_EFBIG;
			case std::errc::invalid_argument: return KERNEL_ERROR_EINVAL;
			case std::errc::no_space_on_device: return KERNEL_ERROR_ENOSPC;
			default: return KERNEL_ERROR_EIO;
		}
	}
	LOGF("\tTruncate (size = %" PRId64 ") file: %s\n", length,
	     Common::PathToString(real_name).c_str());
	return OK;
}

int KYTY_SYSV_ABI KernelFtruncate(int d, int64_t length) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	if (length < 0) {
		return KERNEL_ERROR_EINVAL;
	}

	if (::Libs::Network::Net::IsSocket(d)) {
		return KERNEL_ERROR_EINVAL;
	}

	const auto file = g_files->GetFile(d);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	if (!file->writable) {
		return KERNEL_ERROR_EBADF;
	}

	if (file->directory || file->special != SpecialFile::None) {
		return KERNEL_ERROR_EINVAL;
	}

	Common::LockGuard lock(file->mutex);

	if (file->f.IsInvalid() || !file->f.Truncate(static_cast<uint64_t>(length))) {
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tFtruncate (size = %" PRId64 ") file: %s\n", length,
	     Common::PathToString(file->real_name).c_str());

	return OK;
}

int KYTY_SYSV_ABI KernelFsync(int d) {
	PRINT_NAME();

	if (d < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	const auto file = g_files->GetFile(d);
	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	// Directories, devices and read-only descriptors have no written data to flush
	if (!file->writable || file->special != SpecialFile::None) {
		return OK;
	}

	Common::LockGuard lock(file->mutex);
	if (!file->f.Flush()) {
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tFsync: %s\n", Common::PathToString(file->real_name).c_str());
	return OK;
}

int KYTY_SYSV_ABI KernelUnlink(const char* path) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	bool read_only      = false;
	auto real_file_name = g_mount_points->ResolvePath(path, &read_only);
	if (read_only) {
		return KERNEL_ERROR_EROFS;
	}

	const auto info = Common::File::GetInfo(real_file_name);
	if (!info) {
		return KERNEL_ERROR_ENOENT;
	}

	if (!info->is_file) {
		return KERNEL_ERROR_EPERM;
	}

	const auto open_file = g_files->GetFile(real_file_name);
	bool       ok        = (open_file != nullptr && !open_file->directory
	                       ? open_file->f.Unlink()
	                       : Common::File::DeleteFile(real_file_name));

	if (!ok) {
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tKernelUnlink: %s\n", path);

	return OK;
}

int KYTY_SYSV_ABI KernelRename(const char* from, const char* to) {
	PRINT_NAME();

	if (from == nullptr || to == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	bool from_read_only = false;
	bool to_read_only   = false;
	auto real_from      = g_mount_points->ResolvePath(from, &from_read_only);
	auto real_to        = g_mount_points->ResolvePath(to, &to_read_only);
	if (from_read_only || to_read_only) {
		return KERNEL_ERROR_EROFS;
	}

	if (real_to.empty() || !Common::File::IsFileExisting(real_from)) {
		return KERNEL_ERROR_ENOENT;
	}

	Common::File::CreateDirectories(real_to.parent_path());

	if (Common::File::IsFileExisting(real_to)) {
		Common::File::DeleteFile(real_to);
	}

	if (!Common::File::RenameFile(real_from, real_to)) {
		return KERNEL_ERROR_EIO;
	}

	LOGF("\tKernelRename: %s -> %s\n", from, to);

	return OK;
}

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
// FILETIME counts 100 ns intervals from 1601-01-01; the Unix epoch is 11644473600 s later.
// Values outside the 64-bit FILETIME range are rejected instead of wrapping.
static bool UnixTimevalToFileTime(const KernelTimeval& value, FILETIME& result) {
	constexpr int64_t  EpochDelta     = 11644473600ll;
	constexpr uint64_t TicksPerSecond = 10000000ull;
	const int64_t      seconds        = value.tv_sec;
	if (seconds < -EpochDelta || seconds > INT64_MAX - EpochDelta) return false;
	const auto     since_epoch = static_cast<uint64_t>(seconds + EpochDelta);
	const uint64_t sub_ticks   = static_cast<uint64_t>(value.tv_usec) * 10ull;
	if (since_epoch > (UINT64_MAX - sub_ticks) / TicksPerSecond) return false;
	const uint64_t ticks = since_epoch * TicksPerSecond + sub_ticks;
	// Some hosts read a zero FILETIME as "leave unchanged"; reject the exact 1601 epoch so a
	// successful call always stores the requested value.
	if (ticks == 0) return false;
	result               = {};
	result.dwLowDateTime  = static_cast<DWORD>(ticks);
	result.dwHighDateTime = static_cast<DWORD>(ticks >> 32u);
	return true;
}

static int WindowsErrorToErrno(DWORD error) {
	switch (error) {
		case ERROR_FILE_NOT_FOUND:
		case ERROR_PATH_NOT_FOUND: return ENOENT;
		case ERROR_ACCESS_DENIED:
		case ERROR_SHARING_VIOLATION: return EACCES;
		case ERROR_DIRECTORY: return ENOTDIR;
		case ERROR_WRITE_PROTECT: return EROFS;
		case ERROR_INVALID_NAME: return EINVAL;
		case ERROR_FILENAME_EXCED_RANGE: return ENAMETOOLONG;
		default: return EIO;
	}
}
#endif

int KYTY_SYSV_ABI KernelUtimes(const char* path, const KernelTimeval* times) {
	PRINT_NAME();

	// FreeBSD validates the microseconds before it resolves the path.
	if (times != nullptr && (times[0].tv_usec < 0 || times[0].tv_usec >= 1000000 ||
	                         times[1].tv_usec < 0 || times[1].tv_usec >= 1000000)) {
		return KERNEL_ERROR_EINVAL;
	}
	if (path == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}
	if (path[0] == '\0') {
		return KERNEL_ERROR_ENOENT;
	}
	size_t component_length = 0;
	for (size_t i = 0; path[i] != '\0'; ++i) {
		if (i >= 1023) {
			return KERNEL_ERROR_ENAMETOOLONG;
		}
		if (path[i] == '/' || path[i] == '\\') {
			component_length = 0;
		} else if (++component_length > 255) {
			return KERNEL_ERROR_ENAMETOOLONG;
		}
	}

	bool       read_only = false;
	const auto real_name = g_mount_points->ResolvePath(path, &read_only);
	if (real_name.empty()) {
		return KERNEL_ERROR_ENOENT;
	}
	if (read_only) {
		return KERNEL_ERROR_EROFS;
	}

	int result = 0;
#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	// _wutime carries whole seconds and cannot open directories. SetFileTime takes 100 ns
	// values and a directory handle, so it keeps tv_usec and accepts directories.
	FILETIME access {};
	FILETIME modified {};
	if (times != nullptr) {
		if (!UnixTimevalToFileTime(times[0], access) ||
		    !UnixTimevalToFileTime(times[1], modified)) {
			return KERNEL_ERROR_EOVERFLOW;
		}
	}
	const HANDLE handle = ::CreateFileW(real_name.wstring().c_str(), FILE_WRITE_ATTRIBUTES,
	                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
	                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
	                                    nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		errno  = WindowsErrorToErrno(::GetLastError());
		result = -1;
	} else {
		if (times == nullptr) {
			// A null pointer leaves a time unchanged, so pass the current time explicitly.
			::GetSystemTimeAsFileTime(&access);
			modified = access;
		}
		if (!::SetFileTime(handle, nullptr, &access, &modified)) {
			errno  = WindowsErrorToErrno(::GetLastError());
			result = -1;
		}
		::CloseHandle(handle);
	}
#else
	struct timeval        values[2] {};
	const struct timeval* native_times = nullptr;
	if (times != nullptr) {
		values[0] = {static_cast<time_t>(times[0].tv_sec),
		             static_cast<suseconds_t>(times[0].tv_usec)};
		values[1] = {static_cast<time_t>(times[1].tv_sec),
		             static_cast<suseconds_t>(times[1].tv_usec)};
		native_times = values;
	}
	result = ::utimes(real_name.c_str(), native_times);
#endif
	if (result != 0) {
		switch (static_cast<std::errc>(
		    std::error_code(errno, std::generic_category()).default_error_condition().value())) {
			case std::errc::no_such_file_or_directory: return KERNEL_ERROR_ENOENT;
			case std::errc::not_a_directory: return KERNEL_ERROR_ENOTDIR;
			case std::errc::permission_denied: return KERNEL_ERROR_EACCES;
			case std::errc::operation_not_permitted: return KERNEL_ERROR_EPERM;
			case std::errc::read_only_file_system: return KERNEL_ERROR_EROFS;
			case std::errc::invalid_argument: return KERNEL_ERROR_EINVAL;
			case std::errc::filename_too_long: return KERNEL_ERROR_ENAMETOOLONG;
			default: return KERNEL_ERROR_EIO;
		}
	}

	LOGF("\tKernelUtimes: %s\n", Common::PathToString(real_name).c_str());

	return OK;
}

int KYTY_SYSV_ABI KernelGetdirentries(int fd, char* buf, int nbytes, int64_t* basep) {
	PRINT_NAME();

	if (fd < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}

	if (buf == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	const auto file = g_files->GetFile(fd);

	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}

	if (!file->directory || nbytes < static_cast<int>(DIR_BLOCK_SIZE)) {
		return KERNEL_ERROR_EINVAL;
	}

	Common::LockGuard lock(file->mutex);
	if (file->dents_offset > file->dirents.size() || file->dents_offset % DIR_BLOCK_SIZE != 0) {
		return KERNEL_ERROR_EINVAL;
	}

	LOGF("\t dir    = %s\n"
	     "\t nbytes = %d\n"
	     "\t offset = %" PRIu64 "\n",
	     Common::PathToString(file->real_name).c_str(), nbytes, file->dents_offset);

	if (basep != nullptr) {
		*basep = static_cast<int64_t>(file->dents_offset);
	}
	return static_cast<int>(
	    ReadDirectory(file.get(), buf, AlignDown(static_cast<uint64_t>(nbytes), DIR_BLOCK_SIZE)));
}

int KYTY_SYSV_ABI KernelGetdents(int fd, char* buf, int nbytes) {
	PRINT_NAME();

	return KernelGetdirentries(fd, buf, nbytes, nullptr);
}

int KYTY_SYSV_ABI KernelMkdir(const char* path, uint16_t mode) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	if (std::strlen(path) > 255) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	LOGF("\t path = %s\n"
	     "\t mode = %04" PRIx16 "\n",
	     path, mode);

	bool read_only = false;
	auto real_name = g_mount_points->ResolvePath(path, &read_only);
	if (real_name.empty()) {
		return KERNEL_ERROR_ENOENT;
	}

	if (Common::File::GetInfo(real_name)) {
		return KERNEL_ERROR_EEXIST;
	}
	if (read_only) {
		return KERNEL_ERROR_EROFS;
	}

	return Common::File::CreateDirectory(real_name) ? OK : KERNEL_ERROR_EIO;
}

int KYTY_SYSV_ABI KernelRmdir(const char* path) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}

	if (std::strlen(path) > 255) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	LOGF("\t path = %s\n", path);

	// Check the last component before NormalizeGuestPath resolves it away.
	std::string_view raw_directory = path;
	while (raw_directory.ends_with('/') || raw_directory.ends_with('\\')) {
		raw_directory.remove_suffix(1);
	}
	if (const auto slash = raw_directory.find_last_of("/\\"); slash != std::string_view::npos &&
	    (raw_directory.substr(slash + 1) == "." || raw_directory.substr(slash + 1) == "..")) {
		return KERNEL_ERROR_EINVAL;
	}
	const auto directory = Common::FixDirectorySlash(NormalizeGuestPath(path));

	if (g_mount_points->IsMountPoint(directory)) {
		return KERNEL_ERROR_EBUSY;
	}

	bool       read_only = false;
	const auto real_name = g_mount_points->ResolvePath(path, &read_only);
	if (read_only) {
		return KERNEL_ERROR_EROFS;
	}

	const auto info = Common::File::GetInfo(real_name);
	if (!info) {
		return KERNEL_ERROR_ENOENT;
	}

	if (info->is_file) {
		return KERNEL_ERROR_ENOTDIR;
	}

	std::error_code error;
	if (!std::filesystem::remove(real_name, error)) {
		return error == std::errc::directory_not_empty ? KERNEL_ERROR_ENOTEMPTY : KERNEL_ERROR_EIO;
	}

	return OK;
}

int KYTY_SYSV_ABI KernelCheckReachability(const char* path) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EINVAL;
	}

	if (std::strlen(path) > 255) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	LOGF("\t KernelCheckReachability: %s\n", path);

	std::string mounted_path = std::string(path);

	if (IsRandomDevice(mounted_path)) {
		return OK;
	}

	auto real_name = g_mount_points->ResolvePath(mounted_path);

	const auto info = Common::File::GetInfo(real_name);
	// A title's directory iterator only opens the directory when this call fails for the
	// trailing-slash path, and its caller ignores a failed first step: returning OK left the
	// iterator handle uninitialised and crashed the next step. Unverified against hardware.
	if (info && !info->is_file && mounted_path.size() > 1 && mounted_path.back() == '/') {
		static std::atomic_bool warned = false;
		if (!warned.exchange(true, std::memory_order_relaxed)) {
			Log::WriteToConsoleAndLog("Note: CheckReachability reports a directory path ending with '/' as unreachable: " +
			                          mounted_path + "\n");
		}
		return KERNEL_ERROR_ENOENT;
	}
	return info ? OK : KERNEL_ERROR_ENOENT;
}

// On Windows only the write bits matter: they set or clear the read-only attribute.
static int SetHostPermissions(const std::filesystem::path& real_name, uint32_t mode) {
	static std::atomic_bool s_reported {false};
	if (!s_reported.exchange(true)) {
		::printf("FileSystem: chmod %s 0%o (first call)\n", Common::PathToString(real_name).c_str(),
		         mode & 07777u);
	}
	std::error_code ec;
	std::filesystem::permissions(real_name, static_cast<std::filesystem::perms>(mode & 07777u), ec);
	if (!ec) {
		return OK;
	}
	LOGF("\t chmod failed: %s (ec = %d)\n", ec.message().c_str(), ec.value());
	if (ec == std::errc::permission_denied || ec == std::errc::operation_not_permitted) {
		return KERNEL_ERROR_EPERM;
	}
	if (ec == std::errc::no_such_file_or_directory) {
		return KERNEL_ERROR_ENOENT;
	}
	if (ec == std::errc::read_only_file_system) {
		return KERNEL_ERROR_EROFS;
	}
	return KERNEL_ERROR_EIO;
}

int KYTY_SYSV_ABI KernelChmod(const char* path, uint32_t mode) {
	PRINT_NAME();

	if (path == nullptr) {
		return KERNEL_ERROR_EFAULT;
	}
	if (std::strlen(path) > 255) {
		return KERNEL_ERROR_ENAMETOOLONG;
	}

	LOGF("\t KernelChmod: path = %s, mode = 0%o\n", path, mode & 07777u);

	bool       read_only = false;
	const auto real_name = g_mount_points->ResolvePath(path, &read_only);
	if (real_name.empty() || !Common::File::GetInfo(real_name)) {
		return KERNEL_ERROR_ENOENT;
	}
	if (read_only) {
		return KERNEL_ERROR_EROFS;
	}
	return SetHostPermissions(real_name, mode);
}

int KYTY_SYSV_ABI KernelFchmod(int fd, uint32_t mode) {
	PRINT_NAME();

	if (fd < DESCRIPTOR_MIN) {
		return KERNEL_ERROR_EBADF;
	}
	if (::Libs::Network::Net::IsSocket(fd)) {
		return KERNEL_ERROR_EINVAL;
	}
	const auto file = g_files->GetFile(fd);
	if (file == nullptr) {
		return KERNEL_ERROR_EBADF;
	}
	if (file->special != SpecialFile::None) {
		return KERNEL_ERROR_EINVAL;
	}

	LOGF("\t KernelFchmod: fd = %d, file = %s, mode = 0%o\n", fd,
	     Common::PathToString(file->real_name).c_str(), mode & 07777u);

	bool read_only = false;
	static_cast<void>(g_mount_points->ResolvePath(file->name, &read_only));
	if (read_only) {
		return KERNEL_ERROR_EROFS;
	}
	// shortcut: goes by the path opened, so a file renamed while open is not followed; use the
	// open handle if a title needs that.
	return SetHostPermissions(file->real_name, mode);
}

} // namespace Libs::LibKernel::FileSystem
