#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "kernel/fileSystem.h"
#include "libs/errno.h"
#include "libs/libs.h"
#include "libs/saveDataMemoryTypes.h"
#include "libs/saveDataMountSlots.h"
#include "loader/symbolDatabase.h"
#include "loader/systemContent.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
#include <vector>

#if defined(__APPLE__) && (defined(KYTY_FEX_GUEST) || defined(KYTY_SAVE_DATA_PRIVATE_TEST))
#define KYTY_PRIVATE_SAVE_IO 1
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#endif

namespace Libs {

LIB_NAME("SaveData", "SaveData");

namespace SaveData {

// TODO(): specify dir at launcher
static constexpr char     SAVE_DATA_DIR[]      = "_SaveData";
static constexpr uint64_t SAVE_DATA_BLOCKS_MIN = 48;
static constexpr uint64_t SAVE_DATA_BLOCKS_MAX = 16384;

struct SceSaveDataFingerprint {
	char data[65];
	char padding[15];
};

enum class SaveDataSortKey : uint32_t {
	DirName    = 0,
	UserParam  = 1,
	Blocks     = 2,
	Mtime      = 3,
	FreeBlocks = 5,
};

enum class SaveDataSortOrder : uint32_t {
	Ascent  = 0,
	Descent = 1,
};

struct SaveDataDirNameSearchCond {
	int32_t                   user_id;
	int32_t                   pad;
	const SceSaveDataTitleId* title_id;
	const SceSaveDataDirName* dir_name;
	SaveDataSortKey           key;
	SaveDataSortOrder         order;
	uint8_t                   reserved[32];
};

struct SaveDataSearchInfo {
	uint64_t blocks;
	uint64_t free_blocks;
	uint8_t  reserved[32];
};

struct SaveDataDirNameSearchResult {
	uint32_t            hit_num;
	int32_t             pad;
	SceSaveDataDirName* dir_names;
	uint32_t            dir_names_num;
	uint32_t            set_num;
	SaveDataParam*      params;
	SaveDataSearchInfo* infos;
	uint8_t             reserved[12];
	int32_t             pad2;
};

struct SaveParamTextField {
	char*  data;
	size_t size;
};

static SaveParamTextField param_text_field(SaveDataParam& param, uint32_t type) {
	switch (type) {
		case 1: return {param.title, sizeof(param.title)};
		case 2: return {param.sub_title, sizeof(param.sub_title)};
		case 3: return {param.detail, sizeof(param.detail)};
		default: return {nullptr, 0};
	}
}

struct SaveDataMountInfo {
	uint64_t blocks;
	uint64_t free_blocks;
	uint8_t  reserved[32];
};

struct SaveDataDelete {
	int32_t                   user_id;
	int32_t                   pad;
	const SceSaveDataTitleId* title_id;
	const SceSaveDataDirName* dir_name;
	uint32_t                  unused;
	uint8_t                   reserved[32];
	int32_t                   pad2;
};

struct SaveDataConvert {
	int32_t                   user_id;
	int32_t                   pad;
	const SceSaveDataDirName* src_dir_name;
	const SceSaveDataDirName* dst_dir_name;
	uint64_t                  dst_blocks;
	uint8_t                   reserved[24];
};

struct SaveDataEvent {
	uint32_t           type;
	int32_t            error_code;
	int32_t            user_id;
	uint8_t            padding[4];
	SceSaveDataTitleId title_id;
	SceSaveDataDirName dir_name;
	uint8_t            reserved[40];
};

struct SaveDataBackup {
	int32_t                   user_id;
	int32_t                   pad;
	const SceSaveDataTitleId* title_id;
	const SceSaveDataDirName* dir_name;
	const void*               fingerprint;
	uint8_t                   reserved[32];
};

static constexpr uint32_t SAVE_DATA_UMOUNT_MODE_BACKUP_ASYNC = (1u << 16u);
static constexpr uint32_t SAVE_DATA_COMMIT_MODE_BACKUP_ASYNC = 1u;

static constexpr uint32_t SAVE_DATA_EVENT_TYPE_UMOUNT_BACKUP_END = 1u;
static constexpr uint32_t SAVE_DATA_EVENT_TYPE_BACKUP_END        = 2u;
static constexpr uint32_t SAVE_DATA_EVENT_TYPE_MEMORY_SYNC_END   = 3u;
static constexpr uint32_t SAVE_DATA_EVENT_TYPE_COMMIT_BACKUP_END = 4u;
static constexpr uint32_t SAVE_DATA_EVENT_TYPE_CONVERT_END       = 5u;

static constexpr uint32_t SAVE_DATA_MEMORY_SET_PARAM     = 1u;
static constexpr uint32_t SAVE_DATA_MEMORY_DOUBLE_BUFFER = 2u;

struct SaveDataMemory {
	std::vector<uint8_t> data;
	SaveDataParam        param {};
	uint32_t             option = 0;
};

static std::map<std::filesystem::path, SaveDataMemory> g_save_data_memory;
static std::atomic<int32_t>      g_next_transaction_resource {1};
static std::deque<SaveDataEvent> g_save_data_events;
static SaveDataMountSlots        g_mount_slots;
static Common::Mutex             g_mount_mutex;

static bool valid_path_component(std::string_view name) {
	return !name.empty() && name != "." && name != ".." &&
	       name.find_first_not_of(
	           "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-.@") ==
	           std::string_view::npos;
}

template <size_t N>
static bool valid_path_component(const char (&name)[N]) {
	const auto end = std::find(name, name + N, '\0');
	return end != name + N && valid_path_component(std::string_view(name, end - name));
}

static std::string get_title_id() {
	std::string title_id;
	if (!Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id) ||
	    !valid_path_component(title_id)) {
		title_id = "UNKNOWN";
	}

	return title_id;
}

static std::string memory_dir_name(uint32_t slot_id) {
	return "sce_sdmemory" + (slot_id == 0 ? std::string() : std::to_string(slot_id));
}

static std::filesystem::path save_user_directory(std::string_view title_id, int32_t user_id) {
	auto directory = std::filesystem::path(SAVE_DATA_DIR);
	if (Config::IsGuestUserId(user_id)) {
		directory /= std::filesystem::path("[users]") / std::to_string(user_id);
	}
	return directory / title_id;
}

static bool is_memory_dir_name(std::string_view dir_name) {
	for (uint32_t slot = 0; slot < 4; slot++) {
		if (dir_name == memory_dir_name(slot)) {
			return true;
		}
	}
	return false;
}

static std::filesystem::path save_directory(std::string_view title_id, std::string_view dir_name,
                                            int32_t user_id) {
	if (is_memory_dir_name(dir_name)) {
		return std::filesystem::path(SAVE_DATA_DIR) / title_id / dir_name / std::to_string(user_id);
	}
	return save_user_directory(title_id, user_id) / dir_name;
}

#if defined(KYTY_PRIVATE_SAVE_IO)
struct PrivateSaveFd {
	explicit PrivateSaveFd(int fd): fd(fd) {}
	PrivateSaveFd(const PrivateSaveFd&) = delete;
	PrivateSaveFd& operator=(const PrivateSaveFd&) = delete;
	~PrivateSaveFd() { Close(); }
	bool Close() { return fd < 0 || ::close(std::exchange(fd, -1)) == 0; }
	int fd;
};

static constexpr int PRIVATE_SAVE_OPEN = O_CLOEXEC | O_NOFOLLOW_ANY | O_RESOLVE_BENEATH;

static int open_private_save_dir(int parent, const char* name, bool create = false) {
	constexpr int flags = O_RDONLY | O_DIRECTORY | PRIVATE_SAVE_OPEN;
	const int fd = ::openat(parent, name, flags);
	if (fd >= 0 || errno != ENOENT || !create) return fd;
	if (::mkdirat(parent, name, 0700) != 0 && errno != EEXIST) return -1;
	return ::openat(parent, name, flags);
}

static const char* private_save_dir_error(int parent, const char* name, int error) {
	struct stat entry {};
	if (error == ELOOP || (::fstatat(parent, name, &entry, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(entry.st_mode))) {
		return "SAVE_DATA_PRIVATE_SYMLINK";
	}
	return "SAVE_DATA_PRIVATE_PATH";
}

static bool private_save_entry_matches(int parent, const char* name, int fd) {
	struct stat opened {}, entry {};
	return ::fstat(fd, &opened) == 0 &&
	       ::fstatat(parent, name, &entry, AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH) == 0 &&
	       opened.st_dev == entry.st_dev && opened.st_ino == entry.st_ino &&
	       (!S_ISREG(opened.st_mode) || opened.st_nlink == 1);
}

static bool sync_private_save(int fd) {
	int result;
	do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
	return result == 0;
}

static int create_private_save_file(int parent, const char* name) {
	return ::openat(parent, name, O_WRONLY | O_CREAT | O_EXCL | PRIVATE_SAVE_OPEN, 0600);
}

static bool write_private_save_file(int fd, const void* data, size_t size) {
	const auto* bytes = static_cast<const char*>(data);
	for (size_t written = 0; written < size;) {
		const ssize_t count = ::write(fd, bytes + written, size - written);
		if (count < 0 && errno == EINTR) continue;
		if (count <= 0) return false;
		written += static_cast<size_t>(count);
	}
	return sync_private_save(fd);
}

static int open_private_save_file(int parent, const char* name) {
	return ::openat(parent, name, O_RDONLY | O_NONBLOCK | PRIVATE_SAVE_OPEN);
}

static bool read_private_save_file(int fd, void* data, size_t size) {
	struct stat opened {};
	if (::fstat(fd, &opened) != 0 || !S_ISREG(opened.st_mode) || opened.st_nlink != 1 ||
	    opened.st_size != static_cast<off_t>(size)) return false;
	auto* bytes = static_cast<char*>(data);
	for (size_t read = 0; read < size;) {
		const ssize_t count = ::read(fd, bytes + read, size - read);
		if (count < 0 && errno == EINTR) continue;
		if (count <= 0) return false;
		read += static_cast<size_t>(count);
	}
	return true;
}

static std::string private_save_temporary_name() {
	uint64_t random;
	::arc4random_buf(&random, sizeof(random));
	return "[pending-" + std::to_string(random) + "]";
}

#if defined(KYTY_SAVE_DATA_PRIVATE_TEST)
enum class PrivateSaveTestStep { BlocksWritten, MetadataOpened, ParamRename, MountedRename };
static void (*g_private_save_test_hook)(PrivateSaveTestStep, int, const char*) = nullptr;
#endif
#endif

static std::filesystem::path memory_directory(int32_t user_id, uint32_t slot_id) {
	return save_directory(get_title_id(), memory_dir_name(slot_id), user_id);
}

static bool valid_memory_range(const SaveDataMemoryData& data, size_t size) {
	return data.buf != nullptr && data.offset >= 0 && static_cast<uint64_t>(data.offset) <= size &&
	       data.buf_size <= size - static_cast<size_t>(data.offset);
}

// Replacing a flushed temporary file protects the
// previous save if writing fails or the emulator exits partway through an update.
// `data` is host memory: a host write from a guest page the GPU owns would fail.
static int write_save_file(const std::filesystem::path& path, const void* data, uint32_t size) {
	const auto   temporary = std::filesystem::path(path.string() + ".tmp");
	Common::File file;
	if (!file.Create(temporary)) {
		return SAVE_DATA_ERROR_INTERNAL;
	}
	uint32_t written = 0;
	file.Write(data, size, &written);
	const bool flushed = file.Flush();
	file.Close();
	std::error_code error;
	if (written == size && flushed) {
		// Common::File::RenameFile deliberately refuses to replace an existing file.
		std::filesystem::rename(temporary, path, error);
		if (!error) {
			return OK;
		}
	}
	std::filesystem::remove(temporary, error);
	return SAVE_DATA_ERROR_INTERNAL;
}

static int read_save_blocks(const std::filesystem::path& directory, uint64_t* blocks) {
	Common::File file(directory / "sce_sys" / "blocks.bin", Common::File::Mode::Read);
	if (file.IsInvalid() || file.Size() != sizeof(*blocks)) {
		return SAVE_DATA_ERROR_BROKEN;
	}
	uint64_t value = 0;
	uint32_t read = 0;
	file.Read(&value, sizeof(value), &read);
	if (read != sizeof(value) || value < SAVE_DATA_BLOCKS_MIN || value > SAVE_DATA_BLOCKS_MAX) {
		return SAVE_DATA_ERROR_BROKEN;
	}
	*blocks = value;
	return OK;
}

static int read_save_param(const std::filesystem::path& path, SaveDataParam* param) {
	std::error_code error;
	const bool exists = std::filesystem::exists(path, error);
	if (error) {
		return SAVE_DATA_ERROR_INTERNAL;
	}
	if (!exists) {
		return SAVE_DATA_ERROR_NOT_FOUND;
	}
	Common::File file(path, Common::File::Mode::Read);
	if (file.IsInvalid()) {
		return SAVE_DATA_ERROR_INTERNAL;
	}
	if (file.Size() != sizeof(*param)) {
		return SAVE_DATA_ERROR_BROKEN;
	}
	uint32_t read = 0;
	return file.ReadIntoGuest(param, sizeof(*param), &read) && read == sizeof(*param)
	           ? OK
	           : SAVE_DATA_ERROR_BROKEN;
}

static std::filesystem::path save_param_path(const std::filesystem::path& directory) {
	return directory / "sce_sys" / "param.bin";
}

static int64_t newest_save_time(const std::filesystem::path& directory) {
	int64_t mtime = 0;
	std::error_code error;
	for (std::filesystem::recursive_directory_iterator it(
	         directory, std::filesystem::directory_options::skip_permission_denied, error),
	     end;
	     it != end; it.increment(error)) {
		if (error) {
			error.clear();
			continue;
		}
		if (it->is_regular_file(error) && !error) {
			if (const auto times = Common::File::GetTimes(it->path())) {
				mtime = std::max(mtime, times->write_ns / 1000000000);
			}
		}
		error.clear();
	}
	return mtime;
}

static int load_save_param(const std::filesystem::path& directory, SaveDataParam* param) {
	*param = {};
	const int status = read_save_param(save_param_path(directory), param);
	if (status == OK) {
		param->mtime = newest_save_time(directory);
	}
	return status;
}

static int save_memory(const std::filesystem::path& directory, const SaveDataMemory& memory) {
	std::error_code error;
	std::filesystem::create_directories(directory, error);
	if (error) {
		return SAVE_DATA_ERROR_INTERNAL;
	}
	// Display metadata is a separate host sidecar, leaving memory.dat as raw guest bytes.
	int result = write_save_file(directory / "param.bin", &memory.param, sizeof(memory.param));
	if (result == OK) {
		result =
		    write_save_file(directory / "memory.dat", memory.data.data(), memory.data.size());
	}
	return result;
}

static int load_memory(const std::filesystem::path& directory, SaveDataMemory* memory,
                       size_t* existed_size) {
	std::error_code error;
	const bool      exists = std::filesystem::exists(directory / "memory.dat", error);
	if (error) {
		return SAVE_DATA_ERROR_INTERNAL;
	}
	if (!exists) {
		return OK;
	}
	Common::File file(directory / "memory.dat", Common::File::Mode::Read);
	if (file.IsInvalid()) {
		return SAVE_DATA_ERROR_INTERNAL;
	}
	*existed_size = file.Size();
	if (*existed_size == 0 || *existed_size > SAVE_DATA_MEMORY_MAX_SIZE) {
		return SAVE_DATA_ERROR_BROKEN;
	}
	const auto size = static_cast<uint32_t>(std::min(*existed_size, memory->data.size()));
	uint32_t   read = 0;
	file.Read(memory->data.data(), size, &read);
	if (read != size) {
		return SAVE_DATA_ERROR_BROKEN;
	}
	file.Close();
	return read_save_param(directory / "param.bin", &memory->param);
}

static void queue_save_data_event(uint32_t type, int32_t user_id,
                                  const SceSaveDataTitleId* title_id,
                                  const SceSaveDataDirName* dir_name, int32_t error_code = OK) {
	SaveDataEvent event = {};
	event.type          = type;
	event.error_code    = error_code;
	event.user_id       = user_id;
	if (title_id != nullptr) {
		std::memcpy(&event.title_id, title_id, sizeof(event.title_id));
	}
	if (dir_name != nullptr) {
		std::memcpy(&event.dir_name, dir_name, sizeof(event.dir_name));
	}

	g_save_data_events.push_back(event);
	if (g_save_data_events.size() > 20) {
		g_save_data_events.pop_front();
	}
}

// '%' matches any run of characters, including none; '_' matches exactly one.
static bool dir_name_match(const char* str, const char* pattern) {
	for (; *pattern != '\0'; pattern++) {
		if (*pattern == '%') {
			for (const char* s = str;; s++) {
				if (dir_name_match(s, pattern + 1)) {
					return true;
				}
				if (*s == '\0') {
					return false;
				}
			}
		}
		if (*str == '\0' || (*pattern != '_' && *pattern != *str)) {
			return false;
		}
		str++;
	}
	return *str == '\0';
}

static int mount_save_data(int slot, const std::filesystem::path& directory,
                           uint32_t status, SaveDataMountResult* result, const char** refusal = nullptr, int verified_fd = -1) {
	const std::string mount_point = SaveDataMountSlots::MountPoint(static_cast<size_t>(slot));
#if defined(KYTY_FEX_GUEST)
	if (refusal) {
		if (!LibKernel::FileSystem::MountPrivateSave(directory, mount_point, verified_fd)) {
			*refusal = "SAVE_DATA_PRIVATE_ROOT";
			return SAVE_DATA_ERROR_INTERNAL;
		}
	} else
#else
	(void)refusal;
	(void)verified_fd;
#endif
	LibKernel::FileSystem::Mount(directory, mount_point);
	g_mount_slots.Mount(static_cast<size_t>(slot), directory);
	std::snprintf(result->mount_point.data, sizeof(result->mount_point.data), "%s",
	              mount_point.c_str());
	result->required_blocks = 0;
	result->mount_status    = status;
	return OK;
}

#if defined(KYTY_PRIVATE_SAVE_IO)
static int mount_private_save(int slot, const std::filesystem::path& directory, const std::filesystem::path& relative, const SaveDataMount3& mount,
                              SaveDataMountResult* result, const char** refusal) {
	const bool create = mount.mount_mode == 33;
	const bool valid_blocks = mount.blocks >= SAVE_DATA_BLOCKS_MIN && mount.blocks <= SAVE_DATA_BLOCKS_MAX;
	PrivateSaveFd parent(::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
	if (parent.fd < 0) {
		*refusal = "SAVE_DATA_PRIVATE_ROOT";
		return SAVE_DATA_ERROR_INTERNAL;
	}
	for (const auto& part: relative.parent_path()) {
		const int next = open_private_save_dir(parent.fd, part.c_str(), create && valid_blocks);
		if (next < 0) {
			if (errno == ENOENT) return create ? SAVE_DATA_ERROR_PARAMETER : SAVE_DATA_ERROR_NOT_FOUND;
			*refusal = private_save_dir_error(parent.fd, part.c_str(), errno);
			return SAVE_DATA_ERROR_PARAMETER;
		}
		parent.Close();
		parent.fd = next;
	}

	const auto name = relative.filename();
	const PrivateSaveFd existing(open_private_save_dir(parent.fd, name.c_str()));
	if (existing.fd >= 0) {
		const PrivateSaveFd metadata(open_private_save_dir(existing.fd, "sce_sys"));
		const PrivateSaveFd blocks(open_private_save_file(metadata.fd, "blocks.bin"));
		const PrivateSaveFd param(open_private_save_file(metadata.fd, "param.bin"));
		uint64_t allocation {};
		SaveDataParam saved {};
		if (!read_private_save_file(blocks.fd, &allocation, sizeof(allocation)) ||
		    allocation < SAVE_DATA_BLOCKS_MIN || allocation > SAVE_DATA_BLOCKS_MAX ||
		    !read_private_save_file(param.fd, &saved, sizeof(saved)) ||
		    !private_save_entry_matches(metadata.fd, "blocks.bin", blocks.fd) ||
		    !private_save_entry_matches(metadata.fd, "param.bin", param.fd) ||
		    !private_save_entry_matches(existing.fd, "sce_sys", metadata.fd)) {
			*refusal = "SAVE_DATA_PRIVATE_METADATA";
			return SAVE_DATA_ERROR_BROKEN;
		}
		*result = {};
		return mount_save_data(slot, directory, 0, result, refusal, existing.fd);
	}
	if (errno != ENOENT) {
		*refusal = private_save_dir_error(parent.fd, name.c_str(), errno);
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (!create) return SAVE_DATA_ERROR_NOT_FOUND;
	if (!valid_blocks) return SAVE_DATA_ERROR_PARAMETER;

	// A bracketed name cannot be requested by a guest or returned by SaveDataDirNameSearch.
	const auto temporary = private_save_temporary_name();
	*refusal = "SAVE_DATA_PRIVATE_WRITE";
	if (::mkdirat(parent.fd, temporary.c_str(), 0700) != 0) return SAVE_DATA_ERROR_INTERNAL;
	const PrivateSaveFd staged(open_private_save_dir(parent.fd, temporary.c_str()));
	if (staged.fd < 0 || ::mkdirat(staged.fd, "sce_sys", 0700) != 0) return SAVE_DATA_ERROR_INTERNAL;
	const PrivateSaveFd metadata(open_private_save_dir(staged.fd, "sce_sys"));
	if (metadata.fd < 0) return SAVE_DATA_ERROR_INTERNAL;
	PrivateSaveFd blocks(create_private_save_file(metadata.fd, "blocks.bin"));
	if (blocks.fd < 0 || !write_private_save_file(blocks.fd, &mount.blocks, sizeof(mount.blocks))) return SAVE_DATA_ERROR_INTERNAL;
#if defined(KYTY_SAVE_DATA_PRIVATE_TEST)
	if (g_private_save_test_hook) g_private_save_test_hook(PrivateSaveTestStep::BlocksWritten, metadata.fd, "param.bin");
#endif
	const SaveDataParam initial {};
	PrivateSaveFd param(create_private_save_file(metadata.fd, "param.bin"));
	if (param.fd < 0 || !write_private_save_file(param.fd, &initial, sizeof(initial)) ||
	    !sync_private_save(metadata.fd) || !sync_private_save(staged.fd)) return SAVE_DATA_ERROR_INTERNAL;

	const auto metadata_matches = [&] {
		return private_save_entry_matches(staged.fd, "sce_sys", metadata.fd) &&
		       private_save_entry_matches(metadata.fd, "blocks.bin", blocks.fd) &&
		       private_save_entry_matches(metadata.fd, "param.bin", param.fd);
	};
	*refusal = "SAVE_DATA_PRIVATE_PUBLISH";
	if (!metadata_matches() || !private_save_entry_matches(parent.fd, temporary.c_str(), staged.fd) ||
	    ::renameatx_np(parent.fd, temporary.c_str(), parent.fd, name.c_str(), RENAME_EXCL | RENAME_NOFOLLOW_ANY) != 0) {
		return SAVE_DATA_ERROR_INTERNAL;
	}
#if defined(KYTY_SAVE_DATA_PRIVATE_TEST)
	if (g_private_save_test_hook) g_private_save_test_hook(PrivateSaveTestStep::MountedRename, parent.fd, name.c_str());
#endif
	if (private_save_entry_matches(parent.fd, name.c_str(), staged.fd) && metadata_matches() && blocks.Close() && param.Close()) {
		*result = {};
		*refusal = nullptr;
		const int status = mount_save_data(slot, directory, 1, result, refusal, staged.fd);
		if (status == OK) return status;
	}
	// Move back only the directory published here; an entry that replaced it under the public name stays where it is.
	if (private_save_entry_matches(parent.fd, name.c_str(), staged.fd) &&
	    ::renameatx_np(parent.fd, name.c_str(), parent.fd, temporary.c_str(), RENAME_EXCL) != 0) {
		*refusal = "SAVE_DATA_PRIVATE_QUARANTINE";
	}
	return SAVE_DATA_ERROR_INTERNAL;
}
#endif

int KYTY_SYSV_ABI SaveDataInitialize3(const void* /*init*/) {
	PRINT_NAME();

	// EXIT_NOT_IMPLEMENTED(init != nullptr);

	return OK;
}

int KYTY_SYSV_ABI SaveDataTerminate() {
	PRINT_NAME();

	Common::LockGuard lock(g_mount_mutex);
	if (!g_mount_slots.Empty()) {
		return SAVE_DATA_ERROR_BUSY;
	}
	g_save_data_events.clear();
	g_save_data_memory.clear();

	return OK;
}

int KYTY_SYSV_ABI SaveDataCreateTransactionResource(uint32_t size) {
	PRINT_NAME();

	LOGF("\t size = %" PRIu32 "\n", size);

	return g_next_transaction_resource.fetch_add(1, std::memory_order_relaxed);
}

int KYTY_SYSV_ABI SaveDataDeleteTransactionResource(int32_t resource) {
	PRINT_NAME();

	LOGF("\t resource = %" PRId32 "\n", resource);

	return OK;
}

int KYTY_SYSV_ABI SaveDataDirNameSearch(const SaveDataDirNameSearchCond* cond,
                                        SaveDataDirNameSearchResult*     result) {
	PRINT_NAME();

	if (cond == nullptr || result == nullptr ||
	    (cond->title_id != nullptr && !valid_path_component(cond->title_id->data)) ||
	    (result->dir_names_num != 0 && result->dir_names == nullptr) ||
	    (cond->dir_name != nullptr &&
	     std::memchr(cond->dir_name->data, 0, sizeof(cond->dir_name->data)) == nullptr) ||
	    static_cast<uint32_t>(cond->key) > static_cast<uint32_t>(SaveDataSortKey::FreeBlocks) ||
	    static_cast<uint32_t>(cond->order) > static_cast<uint32_t>(SaveDataSortOrder::Descent)) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (cond->user_id < 0) {
		return SAVE_DATA_ERROR_INVALID_LOGIN_USER;
	}

	LOGF("\t user_id       = %d\n"
	     "\t title_id      = %s\n"
	     "\t dir_name      = %s\n"
	     "\t key           = %" PRIu32 "\n"
	     "\t order         = %" PRIu32 "\n"
	     "\t dir_names_num = %" PRIu32 "\n",
	     cond->user_id, cond->title_id != nullptr ? cond->title_id->data : "<default>",
	     cond->dir_name != nullptr ? cond->dir_name->data : "<all>",
	     static_cast<uint32_t>(cond->key), static_cast<uint32_t>(cond->order),
	     result->dir_names_num);

	result->hit_num = 0;
	result->pad     = 0;
	result->set_num = 0;
	std::memset(result->reserved, 0, sizeof(result->reserved));
	result->pad2 = 0;

	Common::LockGuard lock(g_mount_mutex);
	const std::string title_id = cond->title_id != nullptr ? cond->title_id->data : get_title_id();
	const auto        root     = save_user_directory(title_id, cond->user_id);
	struct Found {
		uint64_t    key = 0;
		std::string name;
		auto        operator<=>(const Found&) const = default;
	};
	std::vector<Found> dir_list;

	if (Common::File::IsDirectoryExisting(root)) {
		for (const auto& entry: Common::File::GetDirEntries(root)) {
			if (!entry.is_file && entry.name != "." && entry.name != ".." &&
			    !entry.name.starts_with("sce_") && valid_path_component(entry.name) &&
			    Common::File::IsFileExisting(save_param_path(root / entry.name))) {
				if (cond->dir_name == nullptr || cond->dir_name->data[0] == '\0' ||
				    dir_name_match(Common::ToLower(entry.name).c_str(),
				                   Common::ToLower(std::string(cond->dir_name->data)).c_str())) {
					dir_list.push_back({.name = entry.name});
				}
			}
		}
	}

	// A save whose metadata cannot be read sorts as 0.
	for (auto& found: dir_list) {
		const auto directory = root / found.name;
		switch (cond->key) {
			case SaveDataSortKey::UserParam: {
				SaveDataParam param {};
				read_save_param(save_param_path(directory), &param);
				found.key = param.user_param;
				break;
			}
			case SaveDataSortKey::Blocks:
			case SaveDataSortKey::FreeBlocks: read_save_blocks(directory, &found.key); break;
			case SaveDataSortKey::Mtime:
				found.key = static_cast<uint64_t>(newest_save_time(directory));
				break;
			default: break;
		}
	}
	// Directory names break ties; descending order reverses both.
	std::sort(dir_list.begin(), dir_list.end());
	if (cond->order == SaveDataSortOrder::Descent) {
		std::reverse(dir_list.begin(), dir_list.end());
	}

	auto max_count =
	    (result->dir_names_num < dir_list.size() ? result->dir_names_num : dir_list.size());

	result->hit_num = static_cast<uint32_t>(dir_list.size());
	result->set_num = static_cast<uint32_t>(max_count);

	for (size_t i = 0; i < max_count; i++) {
		std::snprintf(result->dir_names[i].data, sizeof(result->dir_names[i].data), "%s",
		              dir_list[i].name.c_str());
		if (result->params != nullptr) {
			const int status = load_save_param(root / dir_list[i].name, &result->params[i]);
			if (status != OK) {
				return status;
			}
		}
		if (result->infos != nullptr) {
			auto& info = result->infos[i];
			info = {};
			const int status = read_save_blocks(root / dir_list[i].name, &info.blocks);
			if (status != OK) {
				return status;
			}
			// Host-directory saves report their allocation as free space.
			info.free_blocks = info.blocks;
		}
	}

	return OK;
}

bool SaveDataGetDisplayParam(int32_t user_id, const SceSaveDataTitleId* title_id,
                             const SceSaveDataDirName& dir_name, SaveDataParam* param) {
	if ((title_id != nullptr && !valid_path_component(title_id->data)) ||
	    !valid_path_component(dir_name.data)) {
		return false;
	}
	Common::LockGuard lock(g_mount_mutex);
	return load_save_param(save_directory(title_id != nullptr ? title_id->data : get_title_id(),
	                                      dir_name.data, user_id),
	                       param) == OK;
}

static int save_data_mount3(const SaveDataMount3* mount, SaveDataMountResult* mount_result, const char** refusal, uint64_t* generation) {
	if (mount == nullptr || mount_result == nullptr || mount->dir_name == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	const auto& name = mount->dir_name->data;
	const auto terminator = std::find(std::begin(name), std::end(name), '\0');
	if (terminator == std::end(name) || !valid_path_component(std::string_view(name, terminator - name)) ||
	    (refusal && !std::all_of(terminator, std::end(name), [](char c) { return c == 0; }))) {
		if (refusal) {
			*refusal = "SAVE_DATA_MOUNT3_DIR_NAME";
		}
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (mount->user_id < 0) {
		return SAVE_DATA_ERROR_INVALID_LOGIN_USER;
	}

	LOGF("\t user_id       = %d\n"
	     "\t dir_name      = %s\n"
	     "\t blocks        = %" PRIu64 "\n"
	     "\t system_blocks = %" PRIu64 "\n"
	     "\t mount_mode    = %" PRIu32 "\n"
	     "\t resource      = %" PRId32 "\n",
	     mount->user_id, mount->dir_name->data, mount->blocks, mount->system_blocks,
	     mount->mount_mode, mount->resource);

	Common::LockGuard lock(g_mount_mutex);
	auto title = std::string("UNKNOWN");
	std::filesystem::path cwd;
	if (refusal) {
		if (mount->mount_mode != 1 && mount->mount_mode != 33) {
			*refusal = "SAVE_DATA_MOUNT3_MODE";
			return SAVE_DATA_ERROR_PARAMETER;
		}
		if (Loader::SystemContentParamSfoGetString("TITLE_ID", &title) &&
		    (title.size() >= sizeof(SceSaveDataTitleId::data) || !valid_path_component(std::string_view(title)))) {
			*refusal = "SAVE_DATA_MOUNT3_TITLE_ID";
			return SAVE_DATA_ERROR_PARAMETER;
		}
		std::error_code error;
		cwd = std::filesystem::current_path(error);
		if (error) {
			*refusal = "SAVE_DATA_PRIVATE_ROOT";
			return SAVE_DATA_ERROR_INTERNAL;
		}
	} else {
		title = get_title_id();
	}
	const auto relative = save_directory(title, name, mount->user_id);
	const auto mount_dir = cwd / relative;
	const bool create  = ((mount->mount_mode & 4u) != 0);
	const bool create2 = ((mount->mount_mode & 32u) != 0);
	const bool open    = (!create && !create2 && ((mount->mount_mode & 3u) != 0));

	const int slot = g_mount_slots.FindAvailable(mount_dir);
	if (slot == SaveDataMountSlots::BUSY) {
		return SAVE_DATA_ERROR_BUSY;
	}
	if (slot == SaveDataMountSlots::FULL) {
		return SAVE_DATA_ERROR_MOUNT_FULL;
	}
	if (refusal) {
#if defined(KYTY_PRIVATE_SAVE_IO)
		const int status = mount_private_save(slot, mount_dir, relative, *mount, mount_result, refusal);
		if (status == OK && generation) *generation = g_mount_slots.Generation(static_cast<size_t>(slot));
		return status;
#else
		*refusal = "SAVE_DATA_PRIVATE_ROOT";
		return SAVE_DATA_ERROR_INTERNAL;
#endif
	}

	if (!create && !create2 && !open) {
		EXIT("unknown mount mode: %u", mount->mount_mode);
	}

	const bool exists = Common::File::IsDirectoryExisting(mount_dir);
	if (open && !exists) {
		return SAVE_DATA_ERROR_NOT_FOUND;
	}

	if (create && exists) {
		return SAVE_DATA_ERROR_EXISTS;
	}

	bool created = false;
	if ((create || create2) && !exists) {
		if (mount->blocks < SAVE_DATA_BLOCKS_MIN || mount->blocks > SAVE_DATA_BLOCKS_MAX) {
			return SAVE_DATA_ERROR_PARAMETER;
		}
		const auto metadata = mount_dir / "sce_sys";
		std::error_code error;
		std::filesystem::create_directories(metadata, error);
		if (error) {
			return SAVE_DATA_ERROR_INTERNAL;
		}
		const auto wanted_blocks = mount->blocks;
		const int  status = write_save_file(metadata / "blocks.bin", &wanted_blocks,
		                                    sizeof(wanted_blocks));
		if (status != OK) {
			std::filesystem::remove_all(mount_dir, error);
			return status;
		}
		const SaveDataParam initial {};
		const int param_status = write_save_file(save_param_path(mount_dir), &initial,
		                                         sizeof(initial));
		if (param_status != OK) {
			std::filesystem::remove_all(mount_dir, error);
			return param_status;
		}
		created = true;
	}

	*mount_result = {};
	return mount_save_data(slot, mount_dir, created ? 1u : 0u, mount_result);
}

int KYTY_SYSV_ABI SaveDataMount3(const struct SaveDataMount3* mount, SaveDataMountResult* mount_result) {
	PRINT_NAME();
	return save_data_mount3(mount, mount_result, nullptr, nullptr);
}

#if defined(KYTY_FEX_GUEST) || defined(KYTY_SAVE_DATA_PRIVATE_TEST)
int SaveDataMount3Private(const struct SaveDataMount3* mount, SaveDataMountResult* result, const char** refusal, uint64_t* generation) {
	*refusal = nullptr;
	return save_data_mount3(mount, result, refusal, generation);
}

void SaveDataCancelMountPrivate(const SaveDataMountPoint& point, uint64_t generation) {
	Common::LockGuard lock(g_mount_mutex);
	const int slot = g_mount_slots.Find(point.data);
	if (slot == SaveDataMountSlots::FULL || g_mount_slots.Generation(static_cast<size_t>(slot)) != generation) {
		return;
	}
	LibKernel::FileSystem::Umount(point.data);
	g_mount_slots.Release(static_cast<size_t>(slot));
}
#endif

int KYTY_SYSV_ABI SaveDataSetupSaveDataMemory2(const SaveDataMemorySetup2* setup_param,
                                               SaveDataMemorySetupResult*  result) {
	PRINT_NAME();

	if (setup_param == nullptr || setup_param->slot_id >= 4 || setup_param->memory_size == 0 ||
	    setup_param->memory_size > SAVE_DATA_MEMORY_MAX_SIZE || (setup_param->option & ~3u) != 0) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (setup_param->user_id < 0) {
		return SAVE_DATA_ERROR_INVALID_LOGIN_USER;
	}

	LOGF("\t option           = 0x%08" PRIx32 "\n"
	     "\t user_id          = %" PRId32 "\n"
	     "\t memory_size      = %" PRIu64 "\n"
	     "\t icon_memory_size = %" PRIu64 "\n"
	     "\t slot_id          = %" PRIu32 "\n",
	     setup_param->option, setup_param->user_id, static_cast<uint64_t>(setup_param->memory_size),
	     static_cast<uint64_t>(setup_param->icon_memory_size), setup_param->slot_id);

	Common::LockGuard lock(g_mount_mutex);
	const auto        directory = memory_directory(setup_param->user_id, setup_param->slot_id);
	if (g_save_data_memory.contains(directory) ||
	    g_mount_slots.FindAvailable(directory) ==
	        SaveDataMountSlots::BUSY) {
		return SAVE_DATA_ERROR_BUSY;
	}
	size_t total = setup_param->memory_size *
	               ((setup_param->option & SAVE_DATA_MEMORY_DOUBLE_BUFFER) != 0 ? 2 : 1);
	for (const auto& [path, memory]: g_save_data_memory) {
		total +=
		    memory.data.size() * ((memory.option & SAVE_DATA_MEMORY_DOUBLE_BUFFER) != 0 ? 2 : 1);
	}
	if (g_save_data_memory.size() >= 4 || total > SAVE_DATA_MEMORY_MAX_SIZE) {
		return SAVE_DATA_ERROR_LIMITATION_OVER;
	}
	SaveDataMemory memory;
	memory.data.resize(setup_param->memory_size);
	memory.option = setup_param->option;
	std::snprintf(memory.param.title, sizeof(memory.param.title), "Saved Data");
	size_t    existed_size = 0;
	const int status       = load_memory(directory, &memory, &existed_size);
	if (status != OK) {
		return status;
	}
	if (existed_size == 0 && setup_param->init_param != nullptr &&
	    (memory.option & SAVE_DATA_MEMORY_SET_PARAM) != 0) {
		memory.param       = *setup_param->init_param;
		memory.param.mtime = 0;
	}
	g_save_data_memory.emplace(directory, std::move(memory));

	if (result != nullptr) {
		*result                     = {};
		result->existed_memory_size = existed_size;
	}

	return OK;
}

int KYTY_SYSV_ABI SaveDataGetSaveDataMemory2(SaveDataMemoryGet2* get_param) {
	PRINT_NAME();

	if (get_param == nullptr || get_param->slot_id >= 4) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (get_param->user_id < 0) {
		return SAVE_DATA_ERROR_INVALID_LOGIN_USER;
	}

	LOGF("\t user_id  = %" PRId32 "\n"
	     "\t data     = 0x%016" PRIx64 "\n"
	     "\t param    = 0x%016" PRIx64 "\n"
	     "\t icon     = 0x%016" PRIx64 "\n"
	     "\t slot_id  = %" PRIu32 "\n",
	     get_param->user_id, reinterpret_cast<uint64_t>(get_param->data),
	     reinterpret_cast<uint64_t>(get_param->param), reinterpret_cast<uint64_t>(get_param->icon),
	     get_param->slot_id);

	Common::LockGuard lock(g_mount_mutex);
	const auto        it =
	    g_save_data_memory.find(memory_directory(get_param->user_id, get_param->slot_id));
	if (it == g_save_data_memory.end()) {
		return SAVE_DATA_ERROR_MEMORY_NOT_READY;
	}
	const auto& memory = it->second;
	if ((get_param->param != nullptr && (memory.option & SAVE_DATA_MEMORY_SET_PARAM) == 0) ||
	    (get_param->data != nullptr && !valid_memory_range(*get_param->data, memory.data.size()))) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (get_param->data != nullptr) {
		const auto& data = *get_param->data;
		std::memcpy(data.buf, memory.data.data() + data.offset, data.buf_size);
	}
	if (get_param->param != nullptr) {
		*get_param->param = memory.param;
	}
	if (get_param->icon != nullptr) {
		get_param->icon->data_size = 0;
	}

	return OK;
}

int KYTY_SYSV_ABI SaveDataSetSaveDataMemory2(const SaveDataMemorySet2* set_param) {
	PRINT_NAME();

	if (set_param == nullptr || set_param->slot_id >= 4 || set_param->data_num > 5 ||
	    (set_param->data == nullptr && set_param->data_num != 0)) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (set_param->user_id < 0) {
		return SAVE_DATA_ERROR_INVALID_LOGIN_USER;
	}

	LOGF("\t user_id  = %" PRId32 "\n"
	     "\t data     = 0x%016" PRIx64 "\n"
	     "\t param    = 0x%016" PRIx64 "\n"
	     "\t icon     = 0x%016" PRIx64 "\n"
	     "\t data_num = %" PRIu32 "\n"
	     "\t slot_id  = %" PRIu32 "\n",
	     set_param->user_id, reinterpret_cast<uint64_t>(set_param->data),
	     reinterpret_cast<uint64_t>(set_param->param), reinterpret_cast<uint64_t>(set_param->icon),
	     set_param->data_num, set_param->slot_id);

	Common::LockGuard lock(g_mount_mutex);
	const auto        it =
	    g_save_data_memory.find(memory_directory(set_param->user_id, set_param->slot_id));
	if (it == g_save_data_memory.end()) {
		return SAVE_DATA_ERROR_MEMORY_NOT_READY;
	}
	if (set_param->param != nullptr && (it->second.option & SAVE_DATA_MEMORY_SET_PARAM) == 0) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	// Some games supply one descriptor with an implicit zero count.
	const uint32_t data_num =
	    set_param->data != nullptr && set_param->data_num == 0 ? 1 : set_param->data_num;
	for (uint32_t i = 0; i < data_num; i++) {
		if (!valid_memory_range(set_param->data[i], it->second.data.size())) {
			return SAVE_DATA_ERROR_PARAMETER;
		}
	}
	if (data_num == 0 && set_param->param == nullptr) {
		return OK;
	}

	// Save the complete update before publishing it so progress survives process exit.
	auto updated = it->second;
	for (uint32_t i = 0; i < data_num; i++) {
		const auto& data = set_param->data[i];
		std::memcpy(updated.data.data() + data.offset, data.buf, data.buf_size);
	}
	if (set_param->param != nullptr) {
		updated.param = *set_param->param;
	}
	updated.param.mtime = static_cast<int64_t>(std::time(nullptr));
	const int status    = save_memory(it->first, updated);
	if (status == OK) {
		it->second = std::move(updated);
	}
	return status;
}

int KYTY_SYSV_ABI SaveDataTransferringMount(const SaveDataTransferringMount* mount,
                                            SaveDataMountResult*             mount_result) {
	PRINT_NAME();

	if (mount == nullptr || mount_result == nullptr || mount->title_id == nullptr ||
	    mount->dir_name == nullptr || !valid_path_component(mount->title_id->data) ||
	    !valid_path_component(mount->dir_name->data)) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (mount->user_id < 0) {
		return SAVE_DATA_ERROR_INVALID_LOGIN_USER;
	}

	LOGF("\t user_id  = %" PRId32 "\n"
	     "\t title_id = %s\n"
	     "\t dir_name = %s\n",
	     mount->user_id, mount->title_id->data, mount->dir_name->data);

	*mount_result = {};

	Common::LockGuard lock(g_mount_mutex);
	const std::string dir_name = mount->dir_name->data;
	auto mount_dir = save_directory(mount->title_id->data, dir_name, mount->user_id);
#if defined(KYTY_PRIVATE_SAVE_IO)
	// The FEX file system serves a save mount only through a private root, made from the absolute path as in SaveDataMount3.
	const auto relative = mount_dir;
	std::error_code cwd_error;
	mount_dir = std::filesystem::current_path(cwd_error) / relative;
	if (cwd_error) return SAVE_DATA_ERROR_INTERNAL;
#endif
	const int slot = g_mount_slots.FindAvailable(mount_dir);
	if (slot == SaveDataMountSlots::BUSY) {
		return SAVE_DATA_ERROR_BUSY;
	}
	if (slot == SaveDataMountSlots::FULL) {
		return SAVE_DATA_ERROR_MOUNT_FULL;
	}

	if (!Common::File::IsDirectoryExisting(mount_dir)) {
		return SAVE_DATA_ERROR_NOT_FOUND;
	}

#if defined(KYTY_PRIVATE_SAVE_IO)
	// The existing directory is opened without following links, then mounted as that verified root, writable as in
	// SaveDataMount3. Any failure is refused before the slot is reserved and before any OK.
	PrivateSaveFd existing(::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
	for (const auto& part: relative) {
		if (existing.fd < 0) break;
		const int next = open_private_save_dir(existing.fd, part.c_str());
		existing.Close();
		existing.fd = next;
	}
	if (existing.fd < 0) return SAVE_DATA_ERROR_INTERNAL;
	const char* refusal = nullptr;
	return mount_save_data(slot, mount_dir, 0, mount_result, &refusal, existing.fd);
#else
	return mount_save_data(slot, mount_dir, 0, mount_result);
#endif
}

int KYTY_SYSV_ABI SaveDataUmount2(uint32_t mode, const SaveDataMountPoint* mount_point) {
	PRINT_NAME();

	if (mount_point == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}

	LOGF("\t mode        = %" PRIu32 "\n"
	     "\t mount_point = %s\n",
	     mode, mount_point->data);

	Common::LockGuard lock(g_mount_mutex);
	const std::string point = mount_point->data;
	const int         slot  = g_mount_slots.Find(point);
	if (slot == SaveDataMountSlots::FULL) {
		return SAVE_DATA_ERROR_NOT_FOUND;
	}

	if ((mode & SAVE_DATA_UMOUNT_MODE_BACKUP_ASYNC) != 0) {
		queue_save_data_event(SAVE_DATA_EVENT_TYPE_UMOUNT_BACKUP_END, 0, nullptr, nullptr);
	}
	LibKernel::FileSystem::Umount(point);
	g_mount_slots.Release(static_cast<size_t>(slot));

	return OK;
}

int KYTY_SYSV_ABI SaveDataPrepare(const SaveDataMountPoint*   mount_point,
                                  const SaveDataPrepareParam* param) {
	PRINT_NAME();

	if (mount_point == nullptr || param == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}

	LOGF("\t mount_point  = %s\n"
	     "\t resource     = %" PRId32 "\n"
	     "\t prepare_mode = %" PRIu32 "\n",
	     mount_point->data, param->resource, param->prepare_mode);

	return OK;
}

int KYTY_SYSV_ABI SaveDataCommit(const SaveDataCommitParam* param) {
	PRINT_NAME();

	if (param == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}

	LOGF("\t resource    = %" PRId32 "\n"
	     "\t commit_mode = %" PRIu32 "\n",
	     param->resource, param->commit_mode);

	if ((param->commit_mode & SAVE_DATA_COMMIT_MODE_BACKUP_ASYNC) != 0) {
		Common::LockGuard lock(g_mount_mutex);
		queue_save_data_event(SAVE_DATA_EVENT_TYPE_COMMIT_BACKUP_END, 0, nullptr, nullptr);
	}

	return OK;
}

int KYTY_SYSV_ABI SaveDataDelete(const SaveDataDelete* del) {
	PRINT_NAME();

	if (del == nullptr || del->dir_name == nullptr || !valid_path_component(del->dir_name->data) ||
	    (del->title_id != nullptr && !valid_path_component(del->title_id->data))) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (del->user_id < 0) {
		return SAVE_DATA_ERROR_INVALID_LOGIN_USER;
	}

	LOGF("\t user_id  = %" PRId32 "\n"
	     "\t title_id = %s\n"
	     "\t dir_name = %s\n",
	     del->user_id, del->title_id != nullptr ? del->title_id->data : "<default>",
	     del->dir_name->data);

	Common::LockGuard lock(g_mount_mutex);
	const auto dir = save_directory(del->title_id != nullptr ? del->title_id->data : get_title_id(),
	                                del->dir_name->data, del->user_id);
	if (g_mount_slots.FindAvailable(dir) == SaveDataMountSlots::BUSY ||
	    g_save_data_memory.contains(dir)) {
		return SAVE_DATA_ERROR_BUSY;
	}
	std::error_code error;
	std::filesystem::remove_all(dir, error);

	return error ? SAVE_DATA_ERROR_INTERNAL : OK;
}

int KYTY_SYSV_ABI SaveDataGetParam(const SaveDataMountPoint* mount_point, uint32_t param_type,
                                   void* param_buf, size_t param_buf_size, size_t* got_size) {
	PRINT_NAME();

	if (mount_point == nullptr || param_buf == nullptr || param_type > 5 ||
	    std::memchr(mount_point->data, 0, sizeof(mount_point->data)) == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}

	LOGF("\t mount_point    = %s\n"
	     "\t param_type     = %u\n"
	     "\t param_buf_size = %" PRIu64 "\n",
	     mount_point->data, param_type, param_buf_size);
	Common::LockGuard lock(g_mount_mutex);
	const int slot = g_mount_slots.Find(mount_point->data);
	if (slot == SaveDataMountSlots::FULL) {
		return SAVE_DATA_ERROR_NOT_MOUNTED;
	}

	SaveDataParam param {};
	const int status = load_save_param(g_mount_slots.Directory(static_cast<size_t>(slot)), &param);
	if (status != OK) {
		return status;
	}
	size_t size = 0;
	if (param_type == 0) {
		size = sizeof(param);
		if (param_buf_size < size) {
			return SAVE_DATA_ERROR_PARAMETER;
		}
		std::memcpy(param_buf, &param, size);
	} else if (param_type == 4 || param_type == 5) {
		size = param_type == 4 ? sizeof(param.user_param) : sizeof(param.mtime);
		if (param_buf_size < size) {
			return SAVE_DATA_ERROR_PARAMETER;
		}
		std::memcpy(param_buf, param_type == 4 ? static_cast<const void*>(&param.user_param)
		                                         : static_cast<const void*>(&param.mtime), size);
	} else {
		if (param_buf_size == 0) {
			return SAVE_DATA_ERROR_PARAMETER;
		}
		const auto field = param_text_field(param, param_type);
		size = std::min(static_cast<size_t>(
		                    std::find(field.data, field.data + field.size, '\0') - field.data),
		                param_buf_size - 1);
		std::memcpy(param_buf, field.data, size);
		static_cast<char*>(param_buf)[size++] = '\0';
	}
	if (got_size != nullptr) {
		*got_size = size;
	}

	return OK;
}

int KYTY_SYSV_ABI SaveDataLoadIcon(const SaveDataMountPoint* mount_point, SaveDataIcon* icon) {
	PRINT_NAME();

	if (mount_point == nullptr || icon == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}

	LOGF("\t mount_point = %s\n"
	     "\t buf         = %016" PRIx64 "\n"
	     "\t buf_size    = %" PRIu64 "\n",
	     mount_point->data, reinterpret_cast<uint64_t>(icon->buf), icon->buf_size);

	icon->data_size = 0;

	return OK;
}

int KYTY_SYSV_ABI SaveDataSaveIconByPath(const SaveDataMountPoint* mount_point, const char* path) {
	PRINT_NAME();

	if (mount_point == nullptr || path == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}

	LOGF("\t mount_point = %s\n"
	     "\t path        = %s\n",
	     mount_point->data, path);

	return OK;
}

int KYTY_SYSV_ABI SaveDataSyncSaveDataMemory(const SaveDataMemorySync* sync_param) {
	PRINT_NAME();

	if (sync_param == nullptr || sync_param->slot_id >= 4 || sync_param->option > 1) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (sync_param->user_id < 0) {
		return SAVE_DATA_ERROR_INVALID_LOGIN_USER;
	}
	Common::LockGuard lock(g_mount_mutex);
	const auto        it =
	    g_save_data_memory.find(memory_directory(sync_param->user_id, sync_param->slot_id));
	if (it == g_save_data_memory.end()) {
		return SAVE_DATA_ERROR_MEMORY_NOT_READY;
	}
	const auto dir_name = memory_dir_name(sync_param->slot_id);
	if (g_mount_slots.FindAvailable(it->first) == SaveDataMountSlots::BUSY) {
		return SAVE_DATA_ERROR_BUSY;
	}
	const int status = save_memory(it->first, it->second);
	if (sync_param->option == 1) {
		return status;
	}
	SceSaveDataTitleId title {};
	SceSaveDataDirName directory {};
	std::snprintf(title.data, sizeof(title.data), "%s", get_title_id().c_str());
	std::snprintf(directory.data, sizeof(directory.data), "%s", dir_name.c_str());
	queue_save_data_event(SAVE_DATA_EVENT_TYPE_MEMORY_SYNC_END, sync_param->user_id, &title,
	                      &directory, status);

	return OK;
}

int KYTY_SYSV_ABI SaveDataGetEventResult(const void* event_param, SaveDataEvent* event) {
	if (event == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}

	Common::LockGuard lock(g_mount_mutex);
	if (g_save_data_events.empty()) {
		// Titles poll this in a tight loop from a worker thread; logging every empty poll wrote
		// tens of gigabytes and slowed the whole emulator.
		static std::atomic<uint32_t> empty_polls = 0;
		if (empty_polls.fetch_add(1) < 4) {
			PRINT_NAME();
			LOGF("\t event_param = 0x%016" PRIx64 " (no event queued; later empty polls are not "
			     "logged)\n",
			     reinterpret_cast<uint64_t>(event_param));
		}
		return SAVE_DATA_ERROR_NOT_FOUND;
	}
	PRINT_NAME();

	*event = g_save_data_events.front();
	g_save_data_events.pop_front();

	LOGF("\t type       = %" PRIu32 "\n"
	     "\t error_code = %" PRId32 "\n"
	     "\t user_id    = %" PRId32 "\n"
	     "\t title_id   = %.10s\n"
	     "\t dir_name   = %.32s\n",
	     event->type, event->error_code, event->user_id, event->title_id.data,
	     event->dir_name.data);

	return OK;
}

int KYTY_SYSV_ABI SaveDataConvert(const SaveDataConvert* convert) {
	PRINT_NAME();

	const auto valid_name = [](const SceSaveDataDirName* name) {
		return valid_path_component(name->data) && !is_memory_dir_name(name->data);
	};
	if (convert == nullptr || convert->src_dir_name == nullptr ||
	    !valid_name(convert->src_dir_name) ||
	    (convert->dst_dir_name != nullptr && !valid_name(convert->dst_dir_name)) ||
	    convert->dst_blocks < SAVE_DATA_BLOCKS_MIN || convert->dst_blocks > SAVE_DATA_BLOCKS_MAX) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	if (convert->user_id < 0) {
		return SAVE_DATA_ERROR_INVALID_LOGIN_USER;
	}

	LOGF("\t user_id      = %" PRId32 "\n"
	     "\t src_dir_name = %s\n"
	     "\t dst_dir_name = %s\n"
	     "\t dst_blocks   = %" PRIu64 "\n",
	     convert->user_id, convert->src_dir_name->data,
	     convert->dst_dir_name != nullptr ? convert->dst_dir_name->data : "<none>",
	     convert->dst_blocks);

	Common::LockGuard lock(g_mount_mutex);
	const auto        source =
	    save_directory(get_title_id(), convert->src_dir_name->data, convert->user_id);
	if (!Common::File::IsDirectoryExisting(source)) {
		return SAVE_DATA_ERROR_NOT_FOUND;
	}
	if (g_mount_slots.FindAvailable(source) == SaveDataMountSlots::BUSY) {
		return SAVE_DATA_ERROR_BUSY;
	}
	if (convert->dst_dir_name != nullptr &&
	    Common::File::IsDirectoryExisting(
	        save_directory(get_title_id(), convert->dst_dir_name->data, convert->user_id))) {
		return SAVE_DATA_ERROR_EXISTS;
	}
	uint64_t   blocks       = 0;
	const bool known_blocks = read_save_blocks(source, &blocks) == OK;
	if (known_blocks) {
		if (convert->dst_blocks == blocks) {
			return SAVE_DATA_ERROR_NO_NEED_CONVERT;
		}
		if (convert->dst_blocks < blocks) {
			return SAVE_DATA_ERROR_BLOCKS_FEWER_THAN_SRC;
		}
	}
	// Kyty keeps a single save format, so there is nothing to rewrite: the conversion ends at
	// once and reports a CONVERT_END event. A named destination gets a copy, never a rename, so
	// the source save stays intact whatever happens to the copy.
	const auto* dst    = convert->dst_dir_name != nullptr ? convert->dst_dir_name : convert->src_dir_name;
	auto        target = source;
	int32_t     error  = OK;
	if (convert->dst_dir_name != nullptr) {
		target = save_directory(get_title_id(), convert->dst_dir_name->data, convert->user_id);
		std::error_code ec;
		std::filesystem::copy(source, target, std::filesystem::copy_options::recursive, ec);
		if (ec) {
			LOGF("\t copy of %s to %s failed: %s\n", convert->src_dir_name->data,
			     convert->dst_dir_name->data, ec.message().c_str());
			error = SAVE_DATA_ERROR_INTERNAL;
		}
	}
	if (error == OK && known_blocks) {
		const auto dst_blocks = convert->dst_blocks;
		error = write_save_file(target / "sce_sys" / "blocks.bin", &dst_blocks, sizeof(dst_blocks));
	}
	if (error != OK && convert->dst_dir_name != nullptr) {
		// A partial copy would make the next attempt fail with SAVE_DATA_ERROR_EXISTS.
		std::error_code ec;
		std::filesystem::remove_all(target, ec);
	}
	LOGF("\t result = 0x%08" PRIx32 "\n", static_cast<uint32_t>(error));
	SceSaveDataTitleId title {};
	std::snprintf(title.data, sizeof(title.data), "%s", get_title_id().c_str());
	queue_save_data_event(SAVE_DATA_EVENT_TYPE_CONVERT_END, convert->user_id, &title, dst, error);
	return OK;
}

int KYTY_SYSV_ABI SaveDataGetConvertProgress(float* progress) {
	PRINT_NAME();
	if (progress == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	*progress = 1.0f; // conversion ends inside SaveDataConvert
	return OK;
}

int KYTY_SYSV_ABI SaveDataBackup(const SaveDataBackup* backup) {
	PRINT_NAME();

	LOGF("\t backup = 0x%016" PRIx64 "\n", reinterpret_cast<uint64_t>(backup));

	if (backup == nullptr || backup->dir_name == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}

	LOGF("\t user_id = %" PRId32 "\n"
	     "\t title_id = %.10s\n"
	     "\t dir_name = %.32s\n",
	     backup->user_id, backup->title_id != nullptr ? backup->title_id->data : "<default>",
	     backup->dir_name->data);

	Common::LockGuard lock(g_mount_mutex);
	queue_save_data_event(SAVE_DATA_EVENT_TYPE_BACKUP_END, backup->user_id, backup->title_id,
	                      backup->dir_name);

	return OK;
}

static void update_save_param_field(SaveDataParam& param, uint32_t param_type, const void* param_buf, size_t param_buf_size) {
	if (param_type == 4) {
		std::memcpy(&param.user_param, param_buf, sizeof(param.user_param));
	} else {
		const auto field = param_text_field(param, param_type);
		const auto* text = static_cast<const char*>(param_buf);
		const size_t length = std::min(param_buf_size, field.size - 1);
		const auto* end = static_cast<const char*>(std::memchr(text, '\0', length));
		const size_t count = end != nullptr ? static_cast<size_t>(end - text) : length;
		std::memset(field.data, 0, field.size);
		std::memcpy(field.data, text, count);
	}
}

#if defined(KYTY_PRIVATE_SAVE_IO)
static bool set_private_save_param(int root, const std::filesystem::path& directory, uint32_t type, const void* data, size_t size) {
	std::error_code error;
	const auto cwd = std::filesystem::current_path(error);
	const auto relative = directory.lexically_relative(cwd);
	if (error || relative.empty() || *relative.begin() != SAVE_DATA_DIR) return false;
	const PrivateSaveFd working(::open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
	const auto root_matches = [&] { return private_save_entry_matches(working.fd, relative.c_str(), root); };
	if (!root_matches()) return false;

	const PrivateSaveFd metadata(open_private_save_dir(root, "sce_sys"));
	if (metadata.fd < 0) return false;
#if defined(KYTY_SAVE_DATA_PRIVATE_TEST)
	if (g_private_save_test_hook) g_private_save_test_hook(PrivateSaveTestStep::MetadataOpened, root, "sce_sys");
#endif
	if (!root_matches() || !private_save_entry_matches(root, "sce_sys", metadata.fd)) return false;

	SaveDataParam param {};
	const PrivateSaveFd previous(open_private_save_file(metadata.fd, "param.bin"));
	if (previous.fd < 0) return false;
	if (type == 0) {
		std::memcpy(&param, data, sizeof(param));
	} else {
		if (!read_private_save_file(previous.fd, &param, sizeof(param))) return false;
		update_save_param_field(param, type, data, size);
	}
	const auto temporary = private_save_temporary_name();
	PrivateSaveFd file(create_private_save_file(metadata.fd, temporary.c_str()));
	if (file.fd < 0 || !write_private_save_file(file.fd, &param, sizeof(param)) ||
	    !root_matches() || !private_save_entry_matches(root, "sce_sys", metadata.fd) ||
	    !private_save_entry_matches(metadata.fd, temporary.c_str(), file.fd) ||
	    !private_save_entry_matches(metadata.fd, "param.bin", previous.fd)) return false;

#if defined(KYTY_SAVE_DATA_PRIVATE_TEST)
	if (g_private_save_test_hook) g_private_save_test_hook(PrivateSaveTestStep::ParamRename, metadata.fd, temporary.c_str());
#endif
	// The swap keeps the previous file under the temporary name, so a failed check puts it back. The new bytes are already synced.
	if (::renameatx_np(metadata.fd, temporary.c_str(), metadata.fd, "param.bin", RENAME_SWAP) != 0) return false;
	const auto parents_match = [&] { return root_matches() && private_save_entry_matches(root, "sce_sys", metadata.fd); };
	const bool moved_previous = private_save_entry_matches(metadata.fd, temporary.c_str(), previous.fd);
	const bool placed_ours    = private_save_entry_matches(metadata.fd, "param.bin", file.fd);
	if (moved_previous && placed_ours && parents_match()) {
		::unlinkat(metadata.fd, temporary.c_str(), 0);
		return true;
	}
	// Refused: undo the swap when it moved one of our entries, then delete only our own file. Any other entry is kept.
	if (parents_match() && (moved_previous || placed_ours) &&
	    ::renameatx_np(metadata.fd, "param.bin", metadata.fd, temporary.c_str(), RENAME_SWAP) == 0 &&
	    private_save_entry_matches(metadata.fd, temporary.c_str(), file.fd)) {
		::unlinkat(metadata.fd, temporary.c_str(), 0);
	}
	return false;
}
#endif

static int save_data_set_param(const SaveDataMountPoint* mount_point, uint32_t param_type, const void* param_buf, size_t param_buf_size, const char** refusal) {
	if (mount_point == nullptr || param_buf == nullptr || param_type > 4 ||
	    std::memchr(mount_point->data, 0, sizeof(mount_point->data)) == nullptr ||
	    (param_type == 0 && param_buf_size < sizeof(SaveDataParam)) ||
	    (param_type == 4 && param_buf_size < sizeof(uint32_t)) ||
	    (param_type >= 1 && param_type <= 3 && param_buf_size == 0)) {
		return SAVE_DATA_ERROR_PARAMETER;
	}

	LOGF("\t mount_point    = %s\n"
	     "\t param_type     = %u\n"
	     "\t param_buf_size = %" PRIu64 "\n",
	     mount_point->data, param_type, param_buf_size);
	Common::LockGuard lock(g_mount_mutex);
	const int slot = g_mount_slots.Find(mount_point->data);
	if (slot == SaveDataMountSlots::FULL) {
		return SAVE_DATA_ERROR_NOT_MOUNTED;
	}

	const auto& directory = g_mount_slots.Directory(static_cast<size_t>(slot));
	if (refusal) {
#if defined(KYTY_PRIVATE_SAVE_IO)
		if (LibKernel::FileSystem::WithPrivateSaveRoot(mount_point->data, [&](int root) {
			return set_private_save_param(root, directory, param_type, param_buf, param_buf_size);
		})) return OK;
#endif
		*refusal = "SAVE_DATA_PRIVATE_SET_PARAM";
		return SAVE_DATA_ERROR_INTERNAL;
	}
	const auto path = save_param_path(directory);

	if (param_type == 0) {
		const auto* p = static_cast<const SaveDataParam*>(param_buf);

		LOGF("\t title      = %.128s\n"
		     "\t sub_title  = %.128s\n"
		     "\t detail     = %.1024s\n"
		     "\t user_param = %u\n",
		     p->title, p->sub_title, p->detail, p->user_param);
		const SaveDataParam copy = *p;
		return write_save_file(path, &copy, sizeof(copy));
	}
	SaveDataParam param {};
	const int status = read_save_param(path, &param);
	if (status != OK) {
		return status;
	}
	update_save_param_field(param, param_type, param_buf, param_buf_size);
	return write_save_file(path, &param, sizeof(param));
}

int KYTY_SYSV_ABI SaveDataSetParam(const SaveDataMountPoint* mount_point, uint32_t param_type, const void* param_buf, size_t param_buf_size) {
	PRINT_NAME();
	return save_data_set_param(mount_point, param_type, param_buf, param_buf_size, nullptr);
}

#if defined(KYTY_FEX_GUEST) || defined(KYTY_SAVE_DATA_PRIVATE_TEST)
int SaveDataSetParamPrivate(const SaveDataMountPoint* point, uint32_t type, const void* data, size_t size, const char** refusal) {
	*refusal = nullptr;
	return save_data_set_param(point, type, data, size, refusal);
}
#endif

int KYTY_SYSV_ABI SaveDataGetMountInfo(const SaveDataMountPoint* mount_point,
                                       SaveDataMountInfo*        info) {
	PRINT_NAME();

	if (mount_point == nullptr || info == nullptr ||
	    std::memchr(mount_point->data, 0, sizeof(mount_point->data)) == nullptr) {
		return SAVE_DATA_ERROR_PARAMETER;
	}
	Common::LockGuard lock(g_mount_mutex);
	const int slot = g_mount_slots.Find(mount_point->data);
	if (slot == SaveDataMountSlots::FULL) {
		return SAVE_DATA_ERROR_NOT_MOUNTED;
	}
	uint64_t blocks = 0;
	const int status = read_save_blocks(g_mount_slots.Directory(static_cast<size_t>(slot)), &blocks);
	if (status != OK) {
		return status;
	}
	*info = {};
	info->blocks = blocks;
	info->free_blocks = blocks;

	return OK;
}

int KYTY_SYSV_ABI SaveDataSaveIcon(const SaveDataMountPoint* mount_point,
                                   const SaveDataIcon*       icon) {
	EXIT_NOT_IMPLEMENTED(mount_point == nullptr);
	EXIT_NOT_IMPLEMENTED(icon == nullptr);

	LOGF("\t buf       = %016" PRIx64 "\n"
	     "\t buf_size  = %" PRIu64 "\n"
	     "\t data_size = %" PRIu64 "\n",
	     reinterpret_cast<uint64_t>(icon->buf), icon->buf_size, icon->data_size);

	return OK;
}

} // namespace SaveData

namespace LibSaveDataNative {

LIB_NAME("SaveData_native", "SaveData_native");

LIB_DEFINE(InitSaveDataNative_1) {
	LIB_FUNC("TywrFKCoLGY", ::Libs::SaveData::SaveDataInitialize3);
	LIB_FUNC("dyIhnXq-0SM", ::Libs::SaveData::SaveDataDirNameSearch);
	LIB_FUNC("PHnuI4LhuRk", ::Libs::SaveData::SaveDataDirNameSearch);
	LIB_FUNC("ZP4e7rlzOUk", ::Libs::SaveData::SaveDataMount3);
	LIB_FUNC("gjRZNnw0JPE", ::Libs::SaveData::SaveDataCreateTransactionResource);
	LIB_FUNC("lJUQuaKqoKY", ::Libs::SaveData::SaveDataDeleteTransactionResource);
	LIB_FUNC("sDCBrmc61XU", ::Libs::SaveData::SaveDataPrepare);
	LIB_FUNC("ie7qhZ4X0Cc", ::Libs::SaveData::SaveDataCommit);
	LIB_FUNC("oQySEUfgXRA", ::Libs::SaveData::SaveDataSetupSaveDataMemory2);
	LIB_FUNC("QwOO7vegnV8", ::Libs::SaveData::SaveDataGetSaveDataMemory2);
	LIB_FUNC("cduy9v4YmT4", ::Libs::SaveData::SaveDataSetSaveDataMemory2);
	LIB_FUNC("wiT9jeC7xPw", ::Libs::SaveData::SaveDataSyncSaveDataMemory);
	LIB_FUNC("j8xKtiFj0SY", ::Libs::SaveData::SaveDataGetEventResult);
	LIB_FUNC("2mfSRGdshtk", ::Libs::SaveData::SaveDataConvert);
	LIB_FUNC("8EA5OMIL1lQ", ::Libs::SaveData::SaveDataGetConvertProgress);
	LIB_FUNC("WAzWTZm1H+I", ::Libs::SaveData::SaveDataTransferringMount);
	LIB_FUNC("RjMlsR8EXrw", ::Libs::SaveData::SaveDataTransferringMount);
	LIB_FUNC("z1JA8-iJt3k", ::Libs::SaveData::SaveDataBackup);
	LIB_FUNC("uW4vfTwMQVo", ::Libs::SaveData::SaveDataUmount2);
	LIB_FUNC("S1GkePI17zQ", ::Libs::SaveData::SaveDataDelete);
	LIB_FUNC("85zul--eGXs", ::Libs::SaveData::SaveDataSetParam);
	LIB_FUNC("XgvSuIdnMlw", ::Libs::SaveData::SaveDataGetParam);
	LIB_FUNC("65VH0Qaaz6s", ::Libs::SaveData::SaveDataGetMountInfo);
	LIB_FUNC("c88Yy54Mx0w", ::Libs::SaveData::SaveDataSaveIcon);
	LIB_FUNC("Z7z6HXWORJY", ::Libs::SaveData::SaveDataSaveIconByPath);
	LIB_FUNC("cGjO3wM3V28", ::Libs::SaveData::SaveDataLoadIcon);
	LIB_FUNC("X4MYzukPc3g", ::Libs::SaveData::SaveDataDirNameSearch);
	LIB_FUNC("yKDy8S5yLA0", ::Libs::SaveData::SaveDataTerminate);
}

} // namespace LibSaveDataNative

LIB_DEFINE(InitSaveData_1) {
	LIB_FUNC("TywrFKCoLGY", SaveData::SaveDataInitialize3);
	LIB_FUNC("dyIhnXq-0SM", SaveData::SaveDataDirNameSearch);
	LIB_FUNC("ZP4e7rlzOUk", SaveData::SaveDataMount3);
	LIB_FUNC("gjRZNnw0JPE", SaveData::SaveDataCreateTransactionResource);
	LIB_FUNC("lJUQuaKqoKY", SaveData::SaveDataDeleteTransactionResource);
	LIB_FUNC("sDCBrmc61XU", SaveData::SaveDataPrepare);
	LIB_FUNC("ie7qhZ4X0Cc", SaveData::SaveDataCommit);
	LIB_FUNC("oQySEUfgXRA", SaveData::SaveDataSetupSaveDataMemory2);
	LIB_FUNC("QwOO7vegnV8", SaveData::SaveDataGetSaveDataMemory2);
	LIB_FUNC("cduy9v4YmT4", SaveData::SaveDataSetSaveDataMemory2);
	LIB_FUNC("wiT9jeC7xPw", SaveData::SaveDataSyncSaveDataMemory);
	LIB_FUNC("j8xKtiFj0SY", SaveData::SaveDataGetEventResult);
	LIB_FUNC("2mfSRGdshtk", SaveData::SaveDataConvert);
	LIB_FUNC("8EA5OMIL1lQ", SaveData::SaveDataGetConvertProgress);
	LIB_FUNC("WAzWTZm1H+I", SaveData::SaveDataTransferringMount);
	LIB_FUNC("RjMlsR8EXrw", SaveData::SaveDataTransferringMount);
	LIB_FUNC("z1JA8-iJt3k", SaveData::SaveDataBackup);
	LIB_FUNC("uW4vfTwMQVo", SaveData::SaveDataUmount2);
	LIB_FUNC("S1GkePI17zQ", SaveData::SaveDataDelete);
	LIB_FUNC("85zul--eGXs", SaveData::SaveDataSetParam);
	LIB_FUNC("XgvSuIdnMlw", SaveData::SaveDataGetParam);
	LIB_FUNC("65VH0Qaaz6s", SaveData::SaveDataGetMountInfo);
	LIB_FUNC("c88Yy54Mx0w", SaveData::SaveDataSaveIcon);
	LIB_FUNC("Z7z6HXWORJY", SaveData::SaveDataSaveIconByPath);
	LIB_FUNC("cGjO3wM3V28", SaveData::SaveDataLoadIcon);
	LIB_FUNC("X4MYzukPc3g", SaveData::SaveDataDirNameSearch);
	LIB_FUNC("yKDy8S5yLA0", SaveData::SaveDataTerminate);

	LibSaveDataNative::InitSaveDataNative_1(s);
}

} // namespace Libs
