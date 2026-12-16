#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_

#include "common/assert.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/regionManager.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace Libs::Graphics {

class MemoryTracker final {
public:
	explicit MemoryTracker(PageManager& page_manager);
	~MemoryTracker();

	KYTY_CLASS_NO_COPY(MemoryTracker);

	[[nodiscard]] bool IsRegionCpuModified(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionGpuModified(uint64_t vaddr, uint64_t size);
	// KYTY_BIND_MEMO: a sum of the CPU-dirty epochs covering [vaddr, vaddr + size) (RegionManager::
	// BlockCpuEpoch; whole regions by their region epoch, untracked regions 0). It changes whenever
	// a page of the range becomes CPU-modified. Creates nothing, takes no lock.
	[[nodiscard]] uint64_t CpuDirtyEpoch(uint64_t vaddr, uint64_t size) const {
		uint64_t epoch = 0;
		for (auto index = vaddr / TRACKER_REGION_SIZE; index * TRACKER_REGION_SIZE < vaddr + size; index++) {
			if (index >= REGION_COUNT) {
				EXIT("invalid memory tracker region\n");
			}
			const auto* manager = m_regions[index].load(std::memory_order_acquire);
			if (manager == nullptr) {
				continue;
			}
			const uint64_t region = index * TRACKER_REGION_SIZE;
			if (vaddr <= region && vaddr + size >= region + TRACKER_REGION_SIZE) {
				epoch += manager->RegionCpuEpoch();
				continue;
			}
			constexpr uint64_t block_bytes = RegionManager::DirtyBlockPages * TRACKER_PAGE_SIZE;
			const uint64_t     begin       = std::max(vaddr, region) - region;
			const uint64_t     end         = std::min(vaddr + size, region + TRACKER_REGION_SIZE) - region;
			for (uint64_t block = begin / block_bytes; block * block_bytes < end; block++) {
				epoch += manager->BlockCpuEpoch(static_cast<size_t>(block));
			}
		}
		return epoch;
	}
	// KYTY_MEMTRACK_PROF: the page of vaddr has a region and is write-tracked (CPU-clean) or
	// GPU-modified, i.e. a guest write to it faults for this tracker. Creates nothing.
	[[nodiscard]] bool IsPageWatched(uint64_t vaddr);
	// GPU-thread only: GPU-dirty page bits change only on that thread, so they can be read
	// without the region lock. False means no byte of the range can be GPU-dirty.
	[[nodiscard]] bool MaybeGpuModifiedOnGpuThread(uint64_t vaddr, uint64_t size);
	void               MarkRegionAsCpuModified(uint64_t vaddr, uint64_t size);
	// The same for the pages of the range that are not GPU-modified (their newer bytes stay on the GPU).
	void               MarkRegionAsCpuModifiedExceptGpu(uint64_t vaddr, uint64_t size);
	void               UnmarkRegionAsGpuModified(uint64_t vaddr, uint64_t size);
	// Releases the GPU's claim on the range's pages and gives them to the CPU in one critical
	// section. Only for ranges whose complete tracker pages have no cache-buffer owner, or whose
	// GPU data was just downloaded for a guest write (BufferCache::ReadMemory).
	void               ReleaseUnownedRegion(uint64_t vaddr, uint64_t size);
	// Marks up to `size` bytes from page-aligned `vaddr` CPU-modified (unprotected), stopping at
	// the first GPU-modified page and at the region end. Returns the bytes marked.
	uint64_t ExtendCpuModified(uint64_t vaddr, uint64_t size) noexcept;
	// Removes protection from a range and flushes GPU-owned data when required.
	template <typename Flush>
	void InvalidateRegion(uint64_t vaddr, uint64_t size, Flush&& on_flush) noexcept {
		static_assert(std::is_invocable_v<Flush&>);
		CheckNotInUploadCallback();
		Iterate<false>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			const bool should_flush = [&] {
				// Perform both the GPU modification check and CPU state change with the lock in
				// case the GPU thread is racing to mark the page modified. If a flush is needed,
				// on_flush performs the CPU state change.
				std::scoped_lock lock(manager->lock);
				if (manager->IsModified<DirtySource::Gpu>(offset, bytes)) {
					return true;
				}
				manager->ChangeState<DirtySource::Cpu, true>(offset, bytes);
				return false;
			}();
			if (should_flush) {
				on_flush();
			}
		});
	}
#if KYTY_BUILD == KYTY_BUILD_DEBUG
	void ValidateGpuDirtyPages(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
	                           const char* operation) const noexcept;
	void ValidateGpuDirtyOwnership(const RangeSet& dirty, uint64_t vaddr, uint64_t size,
	                               const char* operation);
#else
	void ValidateGpuDirtyPages(const RangeSet&, uint64_t, uint64_t, const char*) const noexcept {}
	void ValidateGpuDirtyOwnership(const RangeSet&, uint64_t, uint64_t, const char*) {}
#endif

	template <bool clear, typename Func>
	void ForEachDownloadRange(uint64_t vaddr, uint64_t size, Func&& func) {
		static_assert(std::is_nothrow_invocable_v<Func&, uint64_t, uint64_t>);
		Iterate<false>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
			std::scoped_lock lock(manager->lock);
			manager->ForEachModifiedRange<DirtySource::Gpu, false>(offset, bytes, func);
			if constexpr (clear) {
				manager->ChangeState<DirtySource::Gpu, false>(offset, bytes);
			}
		});
	}

	// defer_written (written uploads, KYTY_WRITTEN_SYNC_DEFER): the no-access protection that marks
	// the range GPU-owned is deferred like a read-only re-protection; the re-protection of its
	// CPU-modified pages and their copy stay immediate (the copy reads them before any flush).
	template <typename RangeFunc, typename UploadFunc>
	void ForEachUploadRange(uint64_t vaddr, uint64_t size, bool is_written, RangeFunc&& range_func,
	                        UploadFunc&& upload_func, bool may_defer = true, bool defer_written = false) {
		static_assert(std::is_nothrow_invocable_v<RangeFunc&, uint64_t, uint64_t>);
		static_assert(std::is_nothrow_invocable_v<UploadFunc&>);
		CheckNotInUploadCallback();
		// KYTY_RO_CLEAN_SKIP (default 1; 0 locks every region as before): read-only uploads skip
		// the region lock where no page of the run is CPU-modified.
		static const bool skip_clean = [] {
			const char* value = std::getenv("KYTY_RO_CLEAN_SKIP");
			return value == nullptr || value[0] != '0';
		}();
		const auto* previous_upload_owner = std::exchange(s_upload_owner, this);
		{
			// KYTY_PROTECT_COALESCE: read-only synchronizations may defer the re-protection
			// (the caller then copies the bytes after PageManager::FlushDeferredProtect).
			std::optional<PageManager::DeferCapture> capture;
			if (!is_written && may_defer && PageManager::DeferringProtect()) {
				capture.emplace();
			}
			Iterate<true>(vaddr, size, [&](RegionManager* manager, uint64_t offset, uint64_t bytes) {
				if (!is_written && skip_clean && !manager->IsModified<DirtySource::Cpu>(offset, bytes)) {
					return;
				}
				manager->lock.lock();
				manager->ForEachModifiedRange<DirtySource::Cpu, true>(offset, bytes, range_func);
				if (!is_written) {
					manager->lock.unlock();
				}
			});
		}
		upload_func();
		if (is_written) {
			std::optional<PageManager::DeferCapture> capture;
			if (defer_written && may_defer && PageManager::DeferringProtect()) {
				capture.emplace(true); // own list: applied before the next command packet
			}
			Iterate<false>(vaddr, size,
			               [](RegionManager* manager, uint64_t offset, uint64_t bytes) {
				               manager->ChangeState<DirtySource::Gpu, true>(offset, bytes);
				               manager->lock.unlock();
			               });
		}
		s_upload_owner = previous_upload_owner;
	}

private:
	static constexpr size_t REGION_COUNT = TRACKER_ADDRESS_SIZE / TRACKER_REGION_SIZE;
	// The fork keeps the re-entry check on its fault, reprotect and upload paths: with fault
	// readback windows a guest fault can hit a page an upload callback is still copying.
	inline static thread_local const MemoryTracker* s_upload_owner = nullptr;

	void CheckNotInUploadCallback() const noexcept {
		if (s_upload_owner == this) {
			EXIT("memory tracker re-entered from upload callback\n");
		}
	}

	template <bool create, typename Func>
	bool Iterate(uint64_t vaddr, uint64_t size, Func&& func) {
		ValidateRange(vaddr, size);
		using Result = std::invoke_result_t<Func, RegionManager*, uint64_t, uint64_t>;
		constexpr bool returns_bool = std::is_same_v<Result, bool>;
		uint64_t       remaining    = size;
		uint64_t       index        = vaddr / TRACKER_REGION_SIZE;
		uint64_t       offset       = vaddr % TRACKER_REGION_SIZE;
		while (remaining != 0) {
			const auto bytes   = std::min(TRACKER_REGION_SIZE - offset, remaining);
			auto*      manager = m_regions[index].load(std::memory_order_acquire);
			if (manager == nullptr && create) {
				manager = GetOrCreateRegion(index);
			}
			if (manager != nullptr) {
				if constexpr (returns_bool) {
					if (func(manager, offset, bytes)) {
						return true;
					}
				} else {
					func(manager, offset, bytes);
				}
			}
			remaining -= bytes;
			offset = 0;
			index++;
		}
		return false;
	}

	static void    ValidateRange(uint64_t vaddr, uint64_t size);
	RegionManager* GetOrCreateRegion(uint64_t index);

	std::unique_ptr<std::atomic<RegionManager*>[]> m_regions;
	std::vector<std::unique_ptr<RegionManager>>    m_region_storage;
	std::mutex                                     m_region_mutex;
	PageManager&                                   m_page_manager;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_
