#ifndef KYTY_COMMON_VIRTUALMEMORY_H_
#define KYTY_COMMON_VIRTUALMEMORY_H_

#include "common/common.h"

#include <atomic>

namespace Common {

namespace VirtualMemory {

// Every host protection or mapping change of guest memory runs inside a HostChange: `running` counts the changes in
// progress, `finished` the completed ones. A memo of host rights (HLE pointer checks) is valid only while running is 0
// and finished is unchanged since a query that no change overlapped. Atomics only: Protect runs from the fault path.
// Only the Darwin arm64 FEX guest reads them (its HLE rights memo); elsewhere a HostChange counts nothing.
inline std::atomic<uint64_t> host_change_running {0};
inline std::atomic<uint64_t> host_change_finished {0};
struct HostChange {
#if defined(__APPLE__) && defined(__aarch64__)
	HostChange() { host_change_running.fetch_add(1, std::memory_order_seq_cst); }
	~HostChange() {
		host_change_finished.fetch_add(1, std::memory_order_seq_cst);
		host_change_running.fetch_sub(1, std::memory_order_seq_cst);
	}
#else
	HostChange() {} // user-provided: const instances stay valid
#endif
	HostChange(const HostChange&)            = delete;
	HostChange& operator=(const HostChange&) = delete;
};

enum class Mode : uint32_t {
	NoAccess         = 0,
	Read             = 1,
	Write            = 2,
	ReadWrite        = Read | Write,
	Execute          = 4,
	ExecuteRead      = Execute | Read,
	ExecuteWrite     = Execute | Write,
	ExecuteReadWrite = Execute | Read | Write,
};

inline bool IsExecute(Mode mode) {
	return (mode == Mode::Execute || mode == Mode::ExecuteRead || mode == Mode::ExecuteWrite ||
	        mode == Mode::ExecuteReadWrite);
}

// Same access without execute permission.
inline Mode WithoutExecute(Mode mode) {
	return static_cast<Mode>(static_cast<uint32_t>(mode) & ~static_cast<uint32_t>(Mode::Execute));
}

// Maps committed pages at exactly `address`; fails if any page there is already mapped.
bool AllocFixed(uint64_t address, uint64_t size, Mode mode);
#if KYTY_PLATFORM == KYTY_PLATFORM_LINUX
// Reserves PROT_NONE without replacing an existing mapping or system reservation; release with Free.
bool ReserveFixedNoReplace(uint64_t address, uint64_t size);
#endif
// Releases exactly one AllocFixed range.
bool Free(uint64_t address, uint64_t size);
bool Protect(uint64_t address, uint64_t size, Mode mode);
bool FlushInstructionCache(uint64_t address, uint64_t size);

} // namespace VirtualMemory

} // namespace Common

#endif /* KYTY_COMMON_VIRTUALMEMORY_H_ */
