#ifndef EMULATOR_INCLUDE_EMULATOR_KERNEL_FILESYSTEM_H_
#define EMULATOR_INCLUDE_EMULATOR_KERNEL_FILESYSTEM_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/stringUtils.h"
#include "kernel/pthread.h"

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>
#include <memory>
#include <string_view>

namespace Libs::LibKernel::FileSystem {

struct FileStat {
	uint32_t       st_dev;
	uint32_t       st_ino;
	uint16_t       st_mode;
	uint16_t       st_nlink;
	uint32_t       st_uid;
	uint32_t       st_gid;
	uint32_t       st_rdev;
	KernelTimespec st_atim;
	KernelTimespec st_mtim;
	KernelTimespec st_ctim;
	int64_t        st_size;
	int64_t        st_blocks;
	uint32_t       st_blksize;
	uint32_t       st_flags;
	uint32_t       st_gen;
	int32_t        st_lspare;
	KernelTimespec st_birthtim;
	unsigned int: (8 / 2) * (16 - static_cast<int>(sizeof(KernelTimespec)));
	unsigned int: (8 / 2) * (16 - static_cast<int>(sizeof(KernelTimespec)));
};

struct KernelIovec {
	void*  iov_base;
	size_t iov_len;
};

static_assert(sizeof(KernelIovec) == 16);
static_assert(offsetof(KernelIovec, iov_len) == 8);

void Initialize();
void Shutdown();
void EmergencyShutdown();

struct Lifecycle {
	static constexpr const char* name        = "FileSystem";
	static constexpr auto        initialize  = Libs::LibKernel::FileSystem::Initialize;
	static constexpr auto        shutdown    = Libs::LibKernel::FileSystem::Shutdown;
	static constexpr auto emergency_shutdown = Libs::LibKernel::FileSystem::EmergencyShutdown;
};

void Mount(const std::filesystem::path& folder, const std::string& point, bool read_only = false);
void                  Umount(const std::string& folder_or_point);
// Returns an empty path when the guest path has no mounted filesystem.
std::filesystem::path GetRealFilename(const std::string& mounted_file_name);
// Stats a resolved host path; a directory's size is its packed dirent size.
int StatHostPath(const std::filesystem::path& real_file_name, FileStat* sb);
// Returns whether d is an open file, directory or device descriptor.
bool                  IsOpenDescriptor(int d);

// Whether a guest path names an Unreal Engine game's command line: /app0/ue4commandline.txt or
// /app0/uecommandline.txt, in any case.
bool IsUnrealCommandLinePath(const std::string& guest_path);
// That command line with r.ScreenPercentage=<percentage> appended, its trailing line ends and NULs
// removed. With --unreal-screen-percentage, the game reads this text instead of the file's.
std::string AppendUnrealScreenPercentage(std::string command_line, uint32_t percentage);
#if defined(KYTY_FEX_GUEST)
struct OpenResult { int descriptor=-1; int error=0; const char* refusal=nullptr; };
struct GuestRoot;
struct KernelResult {
	int result = 0;
	const char* refusal = nullptr;
	std::shared_ptr<const GuestRoot> save_root {};
	[[nodiscard]] bool SaveRootCurrent() const;
};
bool MountPrivateSave(const std::filesystem::path& folder, const std::string& point, int verified_fd = -1);
bool WithPrivateSaveRoot(const std::string& point, const std::function<bool(int)>& operation);
bool IsSaveDataPath(std::string_view path);
KernelResult OpenSaveData(const std::string& path, int flags);
// shortcut: one ARM64 write call is copied whole and stops the game past this size, write in pieces if a game needs more.
constexpr size_t SAVE_WRITE_LIMIT = 16u * 1024u * 1024u;
// The open file behind a descriptor, without keeping it open; empty when the descriptor is not an open guest file.
std::weak_ptr<const void> DescriptorOwner(int descriptor);
// With owner, the descriptor must still be that open file: closed or reused since is EBADF.
KernelResult WriteSaveData(int descriptor, const void* bytes, size_t count, const int64_t* position = nullptr, const std::weak_ptr<const void>* owner = nullptr);
KernelResult RenameSaveData(const std::string& from, const std::string& to);
OpenResult OpenReadOnly(const std::string& path,int flags,bool fiber_active=false,bool legacy_regular=false);
int64_t SeekGuest(int descriptor,int64_t offset,int whence);
KernelResult StatGuest(const std::string& path, FileStat* sb);
KernelResult MkdirGuest(const std::string& path);
KernelResult UnlinkTemp(const std::string& path);
KernelResult UnlinkSaveData(const std::string& path);
KernelResult RmdirSaveData(const std::string& path);
KernelResult TruncateSaveData(const std::string& path, int64_t length);
KernelResult FtruncateSaveData(int descriptor, int64_t length);
KernelResult OpenDirectory(const std::string& path);
KernelResult FsyncGuest(int descriptor, bool save_allowed = true);
KernelResult Fstat(int descriptor, FileStat* sb);
static_assert(sizeof(FileStat)==120 && alignof(FileStat)==8 && offsetof(FileStat,st_size)==0x48 && offsetof(FileStat,st_blksize)==0x58 && offsetof(FileStat,st_birthtim)==0x68);
#endif
struct ReadResult { int64_t bytes=-1; int error=0; const char* refusal=nullptr; };
using PrepareGuest = void (*)(uint64_t,uint64_t,void*);
using GuestValidate = const char* (*)(void*);
using GuestCopy = const char* (*)(const void*,uint64_t,void*);
#if defined(KYTY_FEX_GUEST)
KernelResult ReadDirectoryGuest(int descriptor, int nbytes, GuestCopy copy, void* context, bool* save_snapshot = nullptr);
#endif
// APR keeps this opaque owner, never a host pathname or a raw descriptor.
struct ReadOnlyFile;
struct RetainedFile { std::shared_ptr<const ReadOnlyFile> file; uint64_t size=0; int error=0; const char* refusal=nullptr; };
RetainedFile RetainReadOnly(const std::string& path);
bool IsRetainedReadOnly(const std::shared_ptr<const ReadOnlyFile>& file);
ReadResult ReadAtGuest(std::shared_ptr<const ReadOnlyFile> file, uint64_t offset, uint64_t count, GuestValidate validate, GuestCopy copy, void* context);
#if defined(KYTY_FEX_GUEST)
ReadResult ReadFex(int descriptor, uint64_t count, GuestValidate validate, GuestCopy copy, void* context,const uint64_t* position=nullptr,PrepareGuest prepare=nullptr,bool fiber_active=false);
#endif
#if defined(KYTY_FEX_GUEST)
struct CloseResult { int value=-1; int error=0; const char* refusal=nullptr; };
CloseResult CloseGuest(int descriptor,bool fiber_active=false,bool legacy_regular=false);
#endif

// Guest names may contain characters that Windows rejects in filenames (for example ':') or
// strips (a trailing '.' or ' ' in a path component). Those are stored on the host as %XX, and a
// literal '%' is stored as %25 only where it would otherwise read as such an escape. The mapping
// is one-to-one, and names without these cases keep their existing host path.
std::string EncodeHostFilename(std::string_view guest_name);
// Reverses EncodeHostFilename.
std::string DecodeHostFilename(std::string_view host_name);

int KYTY_SYSV_ABI     KernelOpen(const char* path, int flags, uint16_t mode);
int KYTY_SYSV_ABI     KernelClose(int d);
int KYTY_SYSV_ABI     KernelFcntl(int d, int command, int arg);
int64_t KYTY_SYSV_ABI KernelRead(int d, void* buf, size_t nbytes);
int64_t KYTY_SYSV_ABI KernelPread(int d, void* buf, size_t nbytes, int64_t offset);
int64_t KYTY_SYSV_ABI KernelPreadv(int d, const KernelIovec* iov, int iovcnt, int64_t offset);
int64_t KYTY_SYSV_ABI KernelWrite(int d, const void* buf, size_t nbytes);
int64_t KYTY_SYSV_ABI KernelWritev(int d, const KernelIovec* iov, int iovcnt);
int64_t KYTY_SYSV_ABI KernelPwrite(int d, const void* buf, size_t nbytes, int64_t offset);
int64_t KYTY_SYSV_ABI KernelPwritev(int d, const KernelIovec* iov, int iovcnt, int64_t offset);
int64_t KYTY_SYSV_ABI KernelLseek(int d, int64_t offset, int whence);
int KYTY_SYSV_ABI     KernelStat(const char* path, FileStat* sb);
int KYTY_SYSV_ABI     KernelFstat(int d, FileStat* sb);
int KYTY_SYSV_ABI     KernelTruncate(const char* path, int64_t length);
int KYTY_SYSV_ABI     KernelFtruncate(int d, int64_t length);
int KYTY_SYSV_ABI     KernelFsync(int d);
int KYTY_SYSV_ABI     KernelUnlink(const char* path);
int KYTY_SYSV_ABI     KernelRename(const char* from, const char* to);
int KYTY_SYSV_ABI     KernelUtimes(const char* path, const KernelTimeval* times);
int KYTY_SYSV_ABI     KernelGetdirentries(int fd, char* buf, int nbytes, int64_t* basep);
int KYTY_SYSV_ABI     KernelGetdents(int fd, char* buf, int nbytes);
int KYTY_SYSV_ABI     KernelMkdir(const char* path, uint16_t mode);
int KYTY_SYSV_ABI     KernelRmdir(const char* path);
int KYTY_SYSV_ABI     KernelCheckReachability(const char* path);
int KYTY_SYSV_ABI     KernelChmod(const char* path, uint32_t mode);
int KYTY_SYSV_ABI     KernelFchmod(int fd, uint32_t mode);

} // namespace Libs::LibKernel::FileSystem

#endif /* EMULATOR_INCLUDE_EMULATOR_KERNEL_FILESYSTEM_H_ */
