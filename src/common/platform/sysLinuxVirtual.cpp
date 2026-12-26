#include "common/common.h"

#if KYTY_PLATFORM != KYTY_PLATFORM_LINUX
// #error "KYTY_PLATFORM != KYTY_PLATFORM_LINUX"
#else

#include "common/virtualMemory.h"

#include <sys/mman.h>
#include <unistd.h>

#if defined(__APPLE__) && defined(__aarch64__)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

// IWYU pragma: no_include <asm/mman-common.h>
// IWYU pragma: no_include <asm/mman.h>
// IWYU pragma: no_include <linux/mman.h>

namespace Common::VirtualMemory {

static int get_protection_flag(Mode mode) {
#if defined(__APPLE__) && defined(__aarch64__)
	// Guest x86 code is translated by FEXCore and never executed by the host; host code lives in MAP_JIT.
	mode = WithoutExecute(mode);
#endif
	int protect = PROT_NONE;
	switch (mode) {
		case Mode::Read: protect = PROT_READ; break;
		case Mode::Write:
		case Mode::ReadWrite: protect = PROT_READ | PROT_WRITE; break; // NOLINT
		case Mode::Execute: protect = PROT_EXEC; break;
		case Mode::ExecuteRead: protect = PROT_EXEC | PROT_READ; break; // NOLINT
		case Mode::ExecuteWrite:
		case Mode::ExecuteReadWrite: protect = PROT_EXEC | PROT_WRITE | PROT_READ; break; // NOLINT
		case Mode::NoAccess:
		default: protect = PROT_NONE; break;
	}
	return protect;
}

#if defined(__APPLE__) && defined(__aarch64__)
// Darwin arm64: mach_vm_allocate(VM_FLAGS_FIXED) without VM_FLAGS_OVERWRITE is atomic and never replaces a mapping
// or the reserved shared-region/carveout space (KERN_NO_SPACE), whereas an mmap hint can land elsewhere.
static bool allocate_no_replace(uintptr_t addr, size_t size, int protect) {
	mach_vm_address_t address = addr;
	if (size == 0 || mach_vm_allocate(mach_task_self(), &address, size, VM_FLAGS_FIXED) != KERN_SUCCESS) {
		return false;
	}
	if (address != addr || mprotect(reinterpret_cast<void*>(addr), size, protect) != 0) {
		mach_vm_deallocate(mach_task_self(), address, size);
		return false;
	}
	return true;
}
#endif

bool ReserveFixedNoReplace(uint64_t address, uint64_t size) {
#if defined(__APPLE__) && defined(__aarch64__)
	const HostChange change;
	return allocate_no_replace(static_cast<uintptr_t>(address), size, PROT_NONE);
#elif defined(MAP_FIXED_NOREPLACE)
	void* ptr = mmap(reinterpret_cast<void*>(address), size, PROT_NONE,
	                 MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0); // NOLINT
	if (ptr != MAP_FAILED && reinterpret_cast<uint64_t>(ptr) != address) {
		munmap(ptr, size); // pre-4.17 kernels treat the flag as a hint
		return false;
	}
	return ptr != MAP_FAILED;
#else
	return false;
#endif
}

bool AllocFixed(uint64_t address, uint64_t size, Mode mode) {
#if defined(__APPLE__) && defined(__aarch64__)
	const HostChange change;
	return allocate_no_replace(static_cast<uintptr_t>(address), size, get_protection_flag(mode));
#else
	auto* addr  = reinterpret_cast<void*>(static_cast<uintptr_t>(address));
	int   flags = MAP_PRIVATE | MAP_ANON;
#ifdef MAP_FIXED_NOREPLACE
	flags |= MAP_FIXED_NOREPLACE;
#endif
	// Without MAP_FIXED_NOREPLACE (macOS) the address is a hint, and an occupied range maps
	// elsewhere.
	void* ptr = mmap(addr, size, get_protection_flag(mode), flags, -1, 0); // NOLINT
	if (ptr != MAP_FAILED && ptr != addr) {
		munmap(ptr, size);
		return false;
	}
	return ptr != MAP_FAILED;
#endif
}

bool Free(uint64_t address, uint64_t size) {
#if defined(__APPLE__) && defined(__aarch64__)
	const HostChange change;
#endif
	return munmap(reinterpret_cast<void*>(static_cast<uintptr_t>(address)), size) == 0;
}

bool Protect(uint64_t address, uint64_t size, Mode mode) {
#if defined(__APPLE__) && defined(__aarch64__)
	const HostChange change;
	const auto page_size = static_cast<uint64_t>(::getpagesize());
	if (size == 0 || address > UINT64_MAX - size || address + size > UINT64_MAX - (page_size - 1)) {
		return false;
	}
	const auto begin = address & ~(page_size - 1);
	const auto end   = (address + size + page_size - 1) & ~(page_size - 1);
	return mprotect(reinterpret_cast<void*>(begin), end - begin, get_protection_flag(mode)) == 0;
#else
	const auto addr       = static_cast<uintptr_t>(address);
	const auto page_start = addr >> 12u;
	const auto page_end   = (addr + size - 1) >> 12u;
	return mprotect(reinterpret_cast<void*>(page_start << 12u), (page_end - page_start + 1) << 12u,
	                get_protection_flag(mode)) == 0;
#endif
}

bool FlushInstructionCache(uint64_t /*address*/, uint64_t /*size*/) {
	return true;
}

} // namespace Common::VirtualMemory

#endif
