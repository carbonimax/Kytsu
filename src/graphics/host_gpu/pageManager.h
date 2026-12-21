#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_PAGEMANAGER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_PAGEMANAGER_H_

#include "common/common.h"
#include "common/virtualMemory.h"
#include "graphics/host_gpu/regionDefinitions.h"

#include <memory>

namespace Libs::Graphics {

enum class PageFaultAccess { Read, Write, Execute };

inline constexpr uint64_t GuestGpuScopeRetireWaitSeconds = 10;

struct GuestGpuScopeRetry {
	uint64_t ticket = 0;
	bool waiting = false;
};

class PageManager final {
public:
	PageManager();
	// The owner must stop all PageManager callers before destruction.
	~PageManager();

	KYTY_CLASS_NO_COPY(PageManager);

	[[nodiscard]] uint64_t GetPageSize() const;
 [[nodiscard]] bool CanGuestComputeScope(uint64_t address,uint64_t size) const;
 [[nodiscard]] bool UnwatchedPage(uint64_t address) const;
 // Exactly one write watcher, no access watcher and no guest compute scope on this tracker page.
 [[nodiscard]] bool SoleWriteWatcher(uint64_t address) const;
#if defined(KYTY_FEX_TEST_HOOKS)
 [[nodiscard]] static bool GuestComputeScopeContractsForTest() noexcept { return GuestComputeScopeContracts(); }
#endif
 void SetGuestComputeScope(uint64_t address,uint64_t size,bool enabled,Common::VirtualMemory::Mode cpu,bool gpu_may_write);
	// Lock-free observation for the FEX signal handler, while this manager is alive.
	[[nodiscard]] GuestGpuScopeRetry GpuScopeFault(uint64_t address, PageFaultAccess access) const noexcept;

	template <bool track, bool is_read = false>
	void UpdatePageWatchers(uint64_t vaddr, uint64_t size);
	template <bool track, bool is_read = false>
	void UpdatePageWatchersForRegion(uint64_t base_addr, RegionBits& mask);
	// Re-applies the watch protections of [vaddr, vaddr+size) to the host pages, after they were
	// set to the plain guest protection `guest` (a recreated mapping, or a guest mprotect): watched
	// pages lose write (write watch) or all access (access watch), others keep `guest`. Returns the
	// pages protected. Without `lock_regions` it takes no tracker lock: the caller holds the
	// address-space lock that concurrent watcher updates wait for before protecting.
	uint64_t RestoreProtection(uint64_t vaddr, uint64_t size,
	                           Common::VirtualMemory::Mode guest = Common::VirtualMemory::Mode::ReadWrite,
	                           bool lock_regions = false) noexcept;

	// KYTY_PROTECT_COALESCE / KYTY_REPROTECT_BATCH (BufferCache::BeginDeferredUploads). After
	// Begin, the protections this thread would add (read-only / no-access) inside a DeferCapture
	// scope are recorded instead of applied; the watcher counts change at once. The recorded
	// spans are shared by all deferring threads, and Flush (on any thread) applies all of them
	// in merged runs: under each region's lock, every page of a recorded span (plus gaps of up to
	// 16 pages between spans) whose current state still asks for that protection. A page whose
	// state changed meanwhile (another thread made it writable again) is skipped: like every
	// other protection change, the host protection is set to the page's state under the region
	// lock, never to an older value. Until Flush, recorded pages stay writable, so their bytes
	// must be read after Flush. Concurrent Flush calls must be serialized by the caller.
	static void BeginDeferredProtect() noexcept;
	static void FlushDeferredProtect() noexcept;
	static void EndDeferredProtect() noexcept;
	// KYTY_WRITTEN_SYNC_DEFER: a capture made with `written` records the GPU-ownership (no-access)
	// protections of a written synchronization in a list of their own. Flush applies it too;
	// FlushWrittenProtect applies only it, before the next command packet: the GPU thread reads guest
	// memory directly for that packet (descriptors, indirect arguments) and relies on the protection.
	static void FlushWrittenProtect() noexcept;
	[[nodiscard]] static bool WrittenProtectPending() noexcept;
	struct WrittenDeferStats {
		uint64_t recorded = 0; // protections recorded in the written list
		uint64_t calls    = 0; // host calls its flushes made
	};
	[[nodiscard]] static WrittenDeferStats TakeWrittenDeferStats() noexcept;
	[[nodiscard]] static bool DeferringProtect() noexcept;
	// KYTY_REPROTECT_BATCH=2: Flush reads back the host protection of the pages it applied.
	struct DeferredVerifyStats {
		uint64_t checked  = 0;
		uint64_t mismatch = 0;
	};
	static void                              SetDeferredVerify(bool on) noexcept;
	[[nodiscard]] static DeferredVerifyStats GetDeferredVerifyStats() noexcept;
	// Only protections made inside a capture scope (upload re-protections of a read-only
	// synchronization and, with KYTY_WRITTEN_SYNC_DEFER, the no-access protection of a written one:
	// MemoryTracker::ForEachUploadRange) are deferred; all others apply at once.
	class DeferCapture final {
	public:
		explicit DeferCapture(bool written = false) noexcept;
		~DeferCapture();
		DeferCapture(const DeferCapture&)            = delete;
		DeferCapture& operator=(const DeferCapture&) = delete;

	private:
		bool m_previous         = false;
		bool m_previous_written = false;
	};

private:
	static bool GuestComputeScopeContracts() noexcept;
	struct Impl;
	std::unique_ptr<Impl> m_impl;
	static void FlushSpanList(bool written) noexcept;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_PAGEMANAGER_H_
