#ifndef KYTY_COMMON_FILE_H_
#define KYTY_COMMON_FILE_H_

#include "common/common.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#if KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
#ifdef CreateDirectory
#undef CreateDirectory
#endif
#ifdef DeleteFile
#undef DeleteFile
#endif
#endif

namespace Common {

// Host I/O cannot invoke the guest fault handler that opens a page the GPU owns; ordinary loads and
// stores can. So a protected guest buffer goes through host copies of at most this size.
constexpr uint64_t GUEST_COPY_CHUNK = 1024u * 1024u;

// Hands [data, data + size) to `write` as host copies. write(const char* piece, uint32_t size) returns
// the bytes it took, or a negative value; a short piece ends the loop. Returns the total, or the
// negative value when nothing was taken before it. An empty range makes one empty call.
template <class Write>
int64_t WriteGuestCopies(const void* data, uint64_t size, Write&& write) {
	const std::unique_ptr<char[]> piece(new char[std::min(size, GUEST_COPY_CHUNK)]);
	uint64_t                      total = 0;
	do {
		const uint64_t want = std::min(size - total, GUEST_COPY_CHUNK);
		std::memcpy(piece.get(), static_cast<const char*>(data) + total, want);
		const int64_t taken = write(static_cast<const char*>(piece.get()), static_cast<uint32_t>(want));
		if (taken < 0) {
			return total != 0 ? static_cast<int64_t>(total) : taken;
		}
		total += static_cast<uint64_t>(taken);
		if (static_cast<uint64_t>(taken) < want) {
			break;
		}
	} while (total < size);
	return static_cast<int64_t>(total);
}

// SUBSYSTEM_DEFINE(File);

class File {
public:
	enum class Mode { Read, Write, ReadWrite };

	struct DirEntry {
		std::string name;
		bool        is_file;
	};
	struct Info {
		bool     is_file;
		uint64_t size;
	};
	// Nanoseconds since the Unix epoch.
	struct Times {
		int64_t access_ns;
		int64_t write_ns;
	};

	File();
	explicit File(const std::filesystem::path& name);
	File(const std::filesystem::path& name, Mode mode);
	virtual ~File();

	bool Create(const std::filesystem::path& name);
	bool Open(const std::filesystem::path& name, Mode mode);

	void Close();

	bool Flush();

	[[nodiscard]] uint64_t Size() const;
	[[nodiscard]] uint64_t Remaining() const;

	bool                   Seek(uint64_t offset);
	[[nodiscard]] uint64_t Tell() const;

	bool Truncate(uint64_t size);
	bool Unlink();

	[[nodiscard]] bool IsInvalid() const;

	[[nodiscard]] bool IsEOF() const { return Tell() >= Size(); }

	[[nodiscard]] std::optional<Times> GetTimes() const;

	void Read(void* data, uint32_t size, uint32_t* bytes_read = nullptr, int* error = nullptr);
	// Retries a protected guest destination through bounded host storage; reports other I/O failures.
	bool ReadIntoGuest(void* data, uint32_t size, uint32_t* bytes_read);
	void Write(const void* data, uint32_t size, uint32_t* bytes_written = nullptr, int* error = nullptr);
	// Retries a protected guest source through bounded host copies. Returns 0 or the errno value of the
	// failure; *bytes_written counts what reached the file either way. `loadable` tells whether the guest
	// itself could load a range: without it a source that is really unmapped would crash the retry.
	[[nodiscard]] int WriteFromGuest(const void* data, uint32_t size, uint32_t* bytes_written,
	                                 bool (*loadable)(uint64_t address, uint64_t size) = nullptr);

	void Printf(const char* format, ...) KYTY_FORMAT_PRINTF(2, 3);

	std::vector<std::byte> ReadWholeBuffer();

	static uint64_t Size(const std::filesystem::path& name);
	static std::optional<Info> GetInfo(const std::filesystem::path& name);
	// Archive members report the host archive's times.
	static std::optional<Times> GetTimes(const std::filesystem::path& name);

	static bool IsDirectoryExisting(const std::filesystem::path& path);
	static bool IsFileExisting(const std::filesystem::path& name);
	static bool CreateDirectory(const std::filesystem::path& path);
	static bool CreateDirectories(const std::filesystem::path& path);
	static bool DeleteFile(const std::filesystem::path& name);

	static std::vector<DirEntry> GetDirEntries(const std::filesystem::path& path);
	static bool RenameFile(const std::filesystem::path& src, const std::filesystem::path& dst);

	KYTY_CLASS_NO_COPY(File);

private:
	struct FilePrivate;

	std::filesystem::path        m_file_name;
	std::unique_ptr<FilePrivate> m_p;
};

} // namespace Common

#endif /* KYTY_COMMON_FILE_H_ */
