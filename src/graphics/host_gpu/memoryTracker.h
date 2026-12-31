#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_MEMORYTRACKER_H_

#include "common/assert.h"
#include "kernel/memory.h"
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
	// KYTY_RO_CLEAN_SKIP (default 1; 0 locks every region as before): read-only uploads skip
	// the region lock where no page of the run is CPU-modified. Off under the biased ARM view,
	// which keeps the locked synchronization; BufferCache's clean read-only early return follows it.
	[[nodiscard]] static bool SkipCleanReadOnly() {
		static const bool skip_clean = [] {
			const char* value = std::getenv("KYTY_RO_CLEAN_SKIP");
			return value == nullptr || value[0] != '0';
		}();
		return skip_clean && Common::GuestMemory::base == 0;
	}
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
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus TryGpuCodeClean(uint64_t address,uint64_t size) {
		using S=LibKernel::Memory::DirectCpuStatus;
		if (!GuestRange{address,size}.Valid()) return S::InvalidRange;
		auto status=S::Ready;
		Iterate<false>(address,size,[&](RegionManager* manager,uint64_t offset,uint64_t bytes) {
			if (status!=S::Ready) return;
			std::unique_lock lock(manager->lock,std::try_to_lock);
			if (!lock.owns_lock()) status=S::RetryAuthority;
			else if (manager->IsModified<DirtySource::Gpu>(offset,bytes)) status=LibKernel::Memory::GpuCodeRefuse("tracker.gpu_dirty","address,size,offset,bytes",{address,size,offset,bytes},nullptr,nullptr,S::CoherenceUnavailable);
		});
		return status;
	}
	// FEX watched-store bridge: one CPU-clean, not GPU-dirty tracker page whose only page watcher is this tracker's
	// becomes CPU-modified (unwatched) in one critical section of its region. Never waits for the region lock and never
	// flushes; false refuses (the state may then be CPU-modified with another watcher that appeared meanwhile).
	// `on_marked` is called once the page is marked, before it turns writable, as in InvalidateRegion.
	template <typename Marked>
	[[nodiscard]] bool TryCpuWriteFault(uint64_t page, Marked&& on_marked) {
		if (s_upload_owner == this || page % TRACKER_PAGE_SIZE || !GuestRange {page, TRACKER_PAGE_SIZE}.Valid()) return false;
		auto* manager = m_regions[page / TRACKER_REGION_SIZE].load(std::memory_order_acquire);
		if (manager == nullptr) return false;
		std::unique_lock lock(manager->lock, std::try_to_lock);
		const auto offset = page % TRACKER_REGION_SIZE;
		if (!lock.owns_lock() || manager->IsModified<DirtySource::Gpu>(offset, TRACKER_PAGE_SIZE) ||
		    manager->IsModified<DirtySource::Cpu>(offset, TRACKER_PAGE_SIZE) || !m_page_manager.SoleWriteWatcher(page)) return false;
		manager->ChangeState<DirtySource::Cpu, true>(offset, TRACKER_PAGE_SIZE, on_marked);
		return manager->IsModified<DirtySource::Cpu>(offset, TRACKER_PAGE_SIZE) && m_page_manager.UnwatchedPage(page);
	}
	void               MarkRegionAsCpuModified(uint64_t vaddr, uint64_t size);
	// The same for the pages of the range that are not GPU-modified (their newer bytes stay on the GPU).
	void               MarkRegionAsCpuModifiedExceptGpu(uint64_t vaddr, uint64_t size);
	void               UnmarkRegionAsGpuModified(uint64_t vaddr, uint64_t size);
	// Releases the GPU's claim on the range's pages and gives them to the CPU in one critical
	// section. Only for ranges whose complete tracker pages have no cache-buffer owner, or whose
	// GPU data was just downloaded for a guest write (BufferCache::ReadMemory).
	void               ReleaseUnownedRegion(uint64_t vaddr, uint64_t size);
	// Marks up to `size` bytes from page-aligned `vaddr` CPU-modified (unprotected), stopping at
	// the first GPU-modified page and at the region end. Returns the bytes marked, which `on_marked`
	// gets first, as in InvalidateRegion.
	template <typename Marked>
	uint64_t ExtendCpuModified(uint64_t vaddr, uint64_t size, Marked&& on_marked) noexcept {
		static_assert(std::is_invocable_v<Marked&, uint64_t>);
		CheckNotInUploadCallback();
		if (vaddr % TRACKER_PAGE_SIZE != 0 || size == 0 || !GuestRange {vaddr, size}.Valid()) {
			return 0;
		}
		const auto offset  = vaddr % TRACKER_REGION_SIZE;
		auto*      manager = m_regions[vaddr / TRACKER_REGION_SIZE].load(std::memory_order_acquire);
		if (manager == nullptr) {
			return 0;
		}
		std::scoped_lock lock(manager->lock);
		const auto       marked =
		    manager->UnmodifiedPrefix<DirtySource::Gpu>(offset, std::min(size, TRACKER_REGION_SIZE - offset));
		if (marked != 0) {
			manager->ChangeState<DirtySource::Cpu, true>(offset, marked, [&] { on_marked(marked); });
		}
		return marked;
	}
	// Removes protection from a range and flushes GPU-owned data when required.
	template <typename Flush>
	void InvalidateRegion(uint64_t vaddr, uint64_t size, Flush&& on_flush) noexcept {
		InvalidateRegion(vaddr, size, on_flush, [] {});
	}
	// `on_marked` is called for each region marked CPU-modified, under its lock and before its pages turn
	// writable: from then on another thread writes them without a fault, and must find that work done.
	template <typename Flush, typename Marked>
	void InvalidateRegion(uint64_t vaddr, uint64_t size, Flush&& on_flush, Marked&& on_marked) noexcept {
		static_assert(std::is_invocable_v<Flush&>);
		static_assert(std::is_invocable_v<Marked&>);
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
				manager->ChangeState<DirtySource::Cpu, true>(offset, bytes, on_marked);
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
		const bool skip_clean = SkipCleanReadOnly();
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

    // `on_marked(address)` is called for each page once marked, before it turns writable, as in InvalidateRegion.
    template <typename Marked>
    const char* WithLoaderCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect,Marked&& on_marked) {
        CheckNotInUploadCallback();
        if (!effect || views.empty() || views.size()>4096) return "LOADER_WRITE_TRACKER_RANGE";
        std::vector<RegionManager*> managers;
        std::vector<std::unique_lock<TrackingSpinLock>> locks;
        managers.reserve(views.size()); locks.reserve(views.size());
        for (const auto& view:views) {
            if (view.size!=TRACKER_PAGE_SIZE || view.address%TRACKER_PAGE_SIZE || !GuestRange{view.address,view.size}.Valid()) return "LOADER_WRITE_TRACKER_RANGE";
            auto* manager=GetOrCreateRegion(view.address/TRACKER_REGION_SIZE);
            if (std::find(managers.begin(),managers.end(),manager)==managers.end()) managers.push_back(manager);
        }
        // Region creation takes its own mutex; finish it before locking any manager.
        for (auto* manager:managers) {
            locks.emplace_back(manager->lock,std::try_to_lock);
            if (!locks.back().owns_lock()) return "LOADER_WRITE_TRACKER_BUSY";
        }
        for (const auto& view:views) {
            auto* manager=m_regions[view.address/TRACKER_REGION_SIZE].load(std::memory_order_acquire);
            if (manager->IsModified<DirtySource::Gpu>(view.address%TRACKER_REGION_SIZE,view.size)) return "LOADER_WRITE_GPU_DIRTY";
        }
        for (const auto& view:views) {
            auto* manager=m_regions[view.address/TRACKER_REGION_SIZE].load(std::memory_order_acquire);
            manager->ChangeState<DirtySource::Cpu,true>(view.address%TRACKER_REGION_SIZE,view.size,[&] { on_marked(view.address); });
        }
        return effect();
    }

    const char* WithSetFlipCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect) {
        CheckNotInUploadCallback();
        if (!effect || views.empty() || views.size()>4096) {
            LibKernel::Memory::GpuCodeRefuse("scope.tracker.entry","view_count,none,none,none,none,none,none,none,none,none",{views.size()},"AGC_SET_FLIP_CPU_DESTINATION",nullptr,LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable);
            return "AGC_SET_FLIP_CPU_DESTINATION";
        }
        std::vector<RegionManager*> managers;
        std::vector<std::unique_lock<TrackingSpinLock>> locks;
        managers.reserve(views.size()); locks.reserve(views.size());
        for (size_t index=0;index<views.size();++index) {
            const auto& view=views[index];
            if (view.size!=TRACKER_PAGE_SIZE || view.address%TRACKER_PAGE_SIZE || !GuestRange{view.address,view.size}.Valid()) {
                LibKernel::Memory::GpuCodeRefuse("scope.tracker.view_range","view_count,view_index,address,size,none,none,none,none,none,none",{views.size(),index,view.address,view.size},"AGC_SET_FLIP_CPU_DESTINATION",nullptr,LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable);
                return "AGC_SET_FLIP_CPU_DESTINATION";
            }
            auto* manager=m_regions[view.address/TRACKER_REGION_SIZE].load(std::memory_order_acquire);
            if (!manager) {
                LibKernel::Memory::GpuCodeRefuse("scope.tracker.manager_absent","view_count,view_index,address,size,manager_present,gpu_present,gpu_dirty,cpu_present,cpu_dirty,none",{views.size(),index,view.address,view.size,0,0,0,0,0,0},"AGC_SET_FLIP_CPU_DESTINATION",nullptr,LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable);
                return "AGC_SET_FLIP_CPU_DESTINATION";
            }
            if (std::find(managers.begin(),managers.end(),manager)==managers.end()) {
                locks.emplace_back(manager->lock,std::try_to_lock);
                if (!locks.back().owns_lock()) return "AGC_SET_FLIP_RETRY_AUTHORITY";
                managers.push_back(manager);
            }
        }
        for (size_t index=0;index<views.size();++index) {
            const auto& view=views[index];
            auto* manager=m_regions[view.address/TRACKER_REGION_SIZE].load(std::memory_order_acquire);
            const auto offset=view.address%TRACKER_REGION_SIZE;
            if (manager->IsModified<DirtySource::Gpu>(offset,view.size)) {
                LibKernel::Memory::GpuCodeRefuse("scope.tracker.gpu_dirty","view_count,view_index,address,size,manager_present,gpu_present,gpu_dirty,cpu_present,cpu_dirty,none",{views.size(),index,view.address,view.size,1,1,1,0,0,0},"AGC_SET_FLIP_CPU_DESTINATION",nullptr,LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable);
                return "AGC_SET_FLIP_CPU_DESTINATION";
            }
            if (!manager->IsModified<DirtySource::Cpu>(offset,view.size)) {
                LibKernel::Memory::GpuCodeRefuse("scope.tracker.cpu_not_dirty","view_count,view_index,address,size,manager_present,gpu_present,gpu_dirty,cpu_present,cpu_dirty,none",{views.size(),index,view.address,view.size,1,1,0,1,0,0},"AGC_SET_FLIP_CPU_DESTINATION",nullptr,LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable);
                return "AGC_SET_FLIP_CPU_DESTINATION";
            }
        }
        return effect();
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
