#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/lruCache.h"
#include "common/slotVector.h"
#include "common/uniqueFunction.h"
#include "graphics/host_gpu/memoryTracker.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/renderer/cache/eagerPages.h"
#include "graphics/host_gpu/renderer/cache/faultManager.h"
#include "graphics/host_gpu/renderer/cache/multiLevelPageTable.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/cache/bufferCachePolicy.h"
#include "graphics/host_gpu/renderer/cpPendingWrites.h"
#include "graphics/host_gpu/renderer/cache/streamReusePolicy.h"
#include "graphics/host_gpu/renderer/pipeline/imageHeapPolicy.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <utility>
#include <vector>

namespace Libs::Graphics {

struct GraphicContext;
class CommandScheduler;
class TextureCache;
class ReadbackQueue;

using BufferId = Common::SlotId;
inline constexpr BufferId NULL_BUFFER_ID {0};

class BufferCache {
public:
	// KYTY_ASYNC_READBACK (default 1): guest-thread fault readbacks do not stall the GPU thread.
	[[nodiscard]] static bool AsyncFaultReadbacks();

	static constexpr uint32_t CACHING_PAGEBITS  = 14;
	static constexpr uint64_t CACHING_PAGESIZE  = uint64_t {1} << CACHING_PAGEBITS;
	static constexpr uint64_t STREAM_LEAP_SIZE  = CACHING_PAGESIZE * 128;
	static constexpr uint64_t CACHING_NUMPAGES  = (LOWER_ADDRESS_SIZE + LibKernel::Memory::kExtendedMemorySize) >> CACHING_PAGEBITS;
	static constexpr uint64_t BDA_PAGETABLE_SIZE =
	    CACHING_NUMPAGES * sizeof(vk::DeviceAddress);

	static constexpr uint64_t PageIndex(uint64_t address) {
		return (address < LOWER_ADDRESS_SIZE
		            ? address
		            : address - LibKernel::Memory::kExtendedMemoryBase + LOWER_ADDRESS_SIZE) >>
		       CACHING_PAGEBITS;
	}
	static constexpr uint64_t GuestAddress(uint64_t offset) {
		return offset < LOWER_ADDRESS_SIZE
		           ? offset
		           : offset - LOWER_ADDRESS_SIZE + LibKernel::Memory::kExtendedMemoryBase;
	}

	BufferCache(GraphicContext& graphics, CommandScheduler& scheduler, PageManager& page_manager,
	            TextureCache& texture_cache);
	~BufferCache();
	KYTY_CLASS_NO_COPY(BufferCache);

    void RetireGuestDrawBacking(uint64_t address,uint64_t size,bool retired=false);
 [[nodiscard]] Buffer* ImportGuestComputeRead(uint64_t address,uint64_t size,bool draw_image_source=false);
 // Counts a bit 65536 refusal and names its gate once on stderr (X86_GPUWRITE_REFUSED): `gate` indexes the names of
 // bufferCache.cpp and perfStats.cpp (10: write_failed, a private view made before the tick).
 static void NoteGpuWriteRefusal(uint32_t gate,uint64_t vaddr,uint64_t size);
 [[nodiscard]] Buffer* StageGuestPm4Read(uint64_t address,uint64_t size,uint64_t offset=0);
 void ReleaseGuestComputeReads() { m_guest_compute_read_buffers.clear(); }
 // GPU thread: whether a buffer imported over the guest backing, which the GPU reads in place
 // (ImportGuestComputeRead), is held over the range and may still be read there.
 [[nodiscard]] bool InPlaceReadsOverlap(uint64_t address,uint64_t size);
 [[nodiscard]] GuestRange PlanGuestComputeFootprint(uint64_t address,uint64_t size);
 void DownloadGuestCompute(uint64_t address,uint64_t size,uint64_t publish_address,LibKernel::Memory::DirectGpuResourceBatch& owner);
 void RecordGuestComputeDownload(uint64_t address,uint64_t size,Buffer& result,const char* cpu_access);
 [[nodiscard]] bool GuestComputeClean(uint64_t address,uint64_t size,const LibKernel::Memory::DirectGpuResourceBatch& owner);
 [[nodiscard]] bool HasAsyncReadbacks() const noexcept { return m_readback_queue || m_eager; }
	void                   InvalidateMemory(uint64_t vaddr, uint64_t size);
	// Any thread: a freed image's contents just landed in guest memory; buffer pages the GPU wrote
	// since stay as they are.
	void                   InvalidateWrittenBack(uint64_t vaddr, uint64_t size);
	void                   ReadMemory(uint64_t vaddr, uint64_t size, bool is_write = false);
	// Guest read and write faults on tracked memory: like ReadMemory and InvalidateMemory for
	// the faulting byte, but the GPU-written bytes of the whole readback window around it
	// (KYTY_READBACK_WINDOW_KIB, clamped to the faulting buffer) are published in one sync.
	void                   ReadFaultMemory(uint64_t vaddr);
	void                   InvalidateFaultMemory(uint64_t vaddr);
	// KYTY_LATE_READ_PROF (see LateRead): queues the check of the ranges bound since the last seal,
	// to run once the GPU completed the work recorded so far, before any label released later.
	void                   SealLateReads();
	// Unhandled guest fault (KYTY_MEM_IMPORT_LOG, diagnostic): what the import knows about the bytes around
	// each value (imported buffer, GPU-dirty, pending label or WRITE_DATA, logged CP writes). Best effort,
	// no blocking lock.
	void                   DescribeFault(const uint64_t* values, size_t count);
	// GPU thread: like ReadMemory, but publishes the GPU-written bytes of the whole readback window
	// around the range, as guest faults do, so neighbouring reads no longer need the GPU.
	// KYTY_BACKING_READ_WINDOW=0 reads only the range.
	void                   ReadMemoryWindow(uint64_t vaddr, uint64_t size);
	// GPU thread, between submissions (GPU capture): ReadMemory of every GPU-modified buffer.
	void                   ReadGpuModified();
	// GPU thread: a command-processor write (WRITE_DATA) into GPU-owned memory. Instead of
	// draining the GPU to publish the page, the bytes go to the backing and to the cached buffer
	// at this point of the command stream. Returns false when the regular CPU write must be used
	// (KYTY_GPU_OWNED_WRITE_DATA=0 always does).
	[[nodiscard]] bool     WriteGpuOwned(uint64_t vaddr, const void* data, uint64_t size);
	// Any thread (KYTY_EOP_AT_GPU label delivery): the bytes were just written through the backing.
	// Marks them CPU-modified, as a guest write fault would, and returns true; returns false and
	// changes nothing when a byte is GPU-modified (a readback would overwrite them).
	[[nodiscard]] bool     InvalidateCompletedWrite(uint64_t vaddr, uint64_t size);
	[[nodiscard]] Buffer&  GetBuffer(BufferId id) { return m_slot_buffers[id]; }
	[[nodiscard]] BufferId FindBuffer(uint64_t vaddr, uint64_t size);
	// Largest request whose buffer stays within the device buffer limit after CreateBuffer's
	// alignment and stream leaps.
	[[nodiscard]] uint64_t MaxRequestSize() const noexcept;
	// The part of a window larger than MaxRequestSize() that, merged with the cached buffers it
	// overlaps, stays within it (the whole size for a smaller window); the same for equal calls.
	[[nodiscard]] uint64_t FitWindow(uint64_t vaddr, uint64_t size);
	// FindBuffer for a range shaders read through the BDA page table (faults, DMA bases): the
	// buffer is kept by idle collection.
	void                   FindBdaBuffer(uint64_t vaddr, uint64_t size);
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainBuffer(uint64_t vaddr, uint64_t size,
	                                                        bool     is_written,
	                                                        bool     is_texel_buffer = false,
	                                                        BufferId id              = {});
	// The ring that new per-draw stream copies go to (KYTY_STREAM_HOST_CACHED, bufferCache.cpp).
	[[nodiscard]] StreamBuffer&                StreamRing() noexcept;
	// KYTY_TC_LOCK_ORDER (GPU thread): the tick up to which ObtainBuffer(vaddr, size, true) would
	// wait for priority operations (queued main-queue fault publications), or 0. Never blocks.
	[[nodiscard]] uint64_t WritePublishTick(uint64_t vaddr, uint64_t size);
	[[nodiscard]] StreamBuffer&                GetUtilityBuffer(MemoryUsage usage) noexcept {
		switch (usage) {
			case MemoryUsage::Upload: return m_staging_buffer;
			case MemoryUsage::Stream: return StreamRing();
			case MemoryUsage::Download: return m_download_buffer;
			case MemoryUsage::DeviceLocal: return m_device_buffer;
		}
		EXIT("BufferCache: invalid utility-buffer usage\n");
	}
	[[nodiscard]] const Buffer* GetGdsBuffer() const noexcept { return &m_gds_buffer; }
	// For binding only: a shader that gets the page table may reach any cached buffer.
	[[nodiscard]] Buffer* GetBdaPageTableBuffer();
	[[nodiscard]] Buffer* GetFaultBuffer() noexcept { return m_fault_manager.GetFaultBuffer(); }
	[[nodiscard]] std::pair<Buffer*, uint64_t> ObtainBufferForImage(uint64_t vaddr, uint64_t size);
	void FillBuffer(uint64_t vaddr, uint64_t size, uint32_t value, bool is_gds);
	// The bytes of a fill that ClearImageFromBuffer took: the memory may have a new owner.
	void FillClearedImage(uint64_t vaddr, uint64_t size, uint32_t value);
	void CopyBuffer(uint64_t dst_vaddr, uint64_t src_vaddr, uint64_t size, bool dst_gds,
	                bool src_gds);
	// GPU thread: while a batch is open, the CPU-data uploads into cache buffers share one leading
	// and one trailing barrier. The trailing barrier is recorded at the latest when the batch
	// closes, or before anything else is recorded (CommandBuffer::Handle).
	// While a batch is open nothing may be recorded through a command buffer handle taken before
	// one of its uploads (CommandBuffer::Handle records the pending uploads first).
	// `resources`: a batch around the buffer uploads of one draw or dispatch, opened only when
	// KYTY_UPLOAD_BATCH is on.
	class UploadBatch {
	public:
		explicit UploadBatch(BufferCache& cache, bool resources = false) noexcept
		    : m_cache(cache), m_open(!resources || UploadBatchMode() != 0) {
			if (m_open) m_cache.BeginUploadBatch();
		}
		~UploadBatch() {
			if (m_open) m_cache.EndUploadBatch();
		}
		UploadBatch(const UploadBatch&)            = delete;
		UploadBatch& operator=(const UploadBatch&) = delete;

	private:
		BufferCache& m_cache;
		bool         m_open;
	};
	[[nodiscard]] static int UploadBatchMode();
	// Cache-index and exact dirty-range queries require GPU-thread serialization.
    [[nodiscard]] bool CanReadMemoryExact(uint64_t address,uint64_t size) {
        const auto* owner=m_page_table.Find(address>>PageTable::kPageBits);
        return owner && *owner && m_slot_buffers[*owner].IsInBounds(address,size);
    }
    // Whole extents of the cached buffers overlapping [address,address+size); cached buffers never overlap.
    [[nodiscard]] std::vector<GuestRange> BufferRanges(uint64_t address,uint64_t size) {
        std::vector<GuestRange> ranges;
        auto it=m_buffers.upper_bound(address);
        if (it!=m_buffers.begin()) --it;
        for (;it!=m_buffers.end() && it->first<address+size;++it) if (address<it->first+m_slot_buffers[it->second].Size()) ranges.push_back({it->first,m_slot_buffers[it->second].Size()});
        return ranges;
    }
	[[nodiscard]] bool IsRegionRegistered(uint64_t vaddr, uint64_t size);
	// `wait_eager` (GPU thread): bytes held only by a KYTY_EAGER_READBACK download in flight are waited for
	// (its command buffer was submitted), then count as clean, instead of being read back with their window.
	[[nodiscard]] bool HasGpuDirtyBytes(uint64_t vaddr, uint64_t size, bool wait_eager = false);
	// KYTY_MEM_IMPORT: copies over a CPU read of the backing the WRITE_DATA bytes that WriteGpuOwned put
	// in the command stream of imported memory and whose command buffer has not completed (GPU thread).
	void OverlayOwnedWrites(uint64_t vaddr, void* data, uint64_t size);
	[[nodiscard]] bool WaitReadbacksUntil(std::chrono::steady_clock::time_point deadline);
	// `clean_registered`: a cached buffer passes; its GPU-modified ranges, pending publishes and tracker bits still refuse.
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus TryGpuCodeClean(uint64_t address,uint64_t size,bool clean_registered=false) {
		using S=LibKernel::Memory::DirectCpuStatus;
		if (!GuestRange{address,size}.Valid()) return S::InvalidRange;
		if (!clean_registered && IsRegionRegistered(address,size)) return LibKernel::Memory::GpuCodeRefuse("buffer.registered","address,size",{address,size},nullptr,nullptr,S::CoherenceUnavailable);
		std::unique_lock ranges(m_gpu_ranges_mutex,std::try_to_lock);
		if (!ranges.owns_lock()) return S::RetryAuthority;
		if (m_gpu_modified_ranges.Intersects(address,size)) return LibKernel::Memory::GpuCodeRefuse("buffer.modified","address,size",{address,size},nullptr,nullptr,S::CoherenceUnavailable);
		std::unique_lock pending(m_pending_mutex,std::try_to_lock);
		if (!pending.owns_lock()) return S::RetryAuthority;
		const auto publish_count=m_pending_publishes.size();
		if (publish_count>4096) return LibKernel::Memory::GpuCodeRefuse("buffer.publish_cap","address,size,count,limit",{address,size,publish_count,4096},nullptr,nullptr,S::CoherenceUnavailable);
		for (const auto& publish:m_pending_publishes) if (publish.begin<address+size && address<publish.end) return LibKernel::Memory::GpuCodeRefuse("buffer.pending_publish","address,size,begin,end",{address,size,publish.begin,publish.end},nullptr,nullptr,S::CoherenceUnavailable);
		return m_memory_tracker.TryGpuCodeClean(address,size);
	}
	// RenderContext::TryCpuWriteFault: like a guest write fault on `page` that needs no flush, without read-ahead.
	// Refuses on GPU-written bytes or a queued or eager readback over the page, and on a busy lock.
	[[nodiscard]] bool TryCpuWriteFault(uint64_t page) {
		std::unique_lock ranges(m_gpu_ranges_mutex,std::try_to_lock);
		if (!ranges.owns_lock() || m_gpu_modified_ranges.Intersects(page,TRACKER_PAGE_SIZE)) return false;
		std::unique_lock pending(m_pending_mutex,std::try_to_lock);
		if (!pending.owns_lock()) return false;
		for (const auto& publish:m_pending_publishes) if (publish.begin<page+TRACKER_PAGE_SIZE && page<publish.end) return false;
		std::unique_lock eager(m_eager_mutex,std::try_to_lock);
		if (!eager.owns_lock()) return false;
		for (const auto& entry:m_eager_publishes) if (entry->ranges.Intersects(page,TRACKER_PAGE_SIZE)) return false;
		// Queued before the page turns writable, as in InvalidateFaultMemory.
		return m_memory_tracker.TryCpuWriteFault(page,[this,page] { QueueBdaSync(page,TRACKER_PAGE_SIZE); });
	}
	// GPU thread: the tracker page of vaddr may hold GPU-written bytes (page bits only).
	[[nodiscard]] bool MaybeGpuModifiedPage(uint64_t vaddr) {
		(void)CpPipeline::ReadHazard(vaddr, sizeof(uint32_t)); // a queued writer marks its pages first
		return m_memory_tracker.MaybeGpuModifiedOnGpuThread(vaddr, sizeof(uint32_t));
	}
	[[nodiscard]] bool HasOnlyGpuDirtyBytes(uint64_t vaddr, uint64_t size);
    const char* WithLoaderCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect) {
        for (const auto& view:views) if (HasGpuDirtyBytes(view.address,view.size)) return "LOADER_WRITE_GPU_DIRTY";
        return m_memory_tracker.WithLoaderCpuWrite(views,effect,[this](uint64_t page) { QueueBdaSync(page,TRACKER_PAGE_SIZE); });
    }
    const char* WithSetFlipCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect) {
        for (size_t index=0;index<views.size();++index) {
            const auto& view=views[index];
            if (HasGpuDirtyBytes(view.address,view.size)) {
                LibKernel::Memory::GpuCodeRefuse("scope.buffer.gpu_dirty","view_count,view_index,address,size,none,none,none,none,none,none",{views.size(),index,view.address,view.size},"AGC_SET_FLIP_CPU_DESTINATION",nullptr,LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable);
                return "AGC_SET_FLIP_CPU_DESTINATION";
            }
        }
        return m_memory_tracker.WithSetFlipCpuWrite(views,effect);
    }
	[[nodiscard]] bool IsRegionCpuModified(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool IsRegionGpuModified(uint64_t vaddr, uint64_t size);
	// Color metadata the GPU found free of the clear keys in `keys` (bits of code >> 5) stays so
	// until a GPU write or download.
	void               MarkColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys);
	[[nodiscard]] bool IsColorMetadataChecked(uint64_t vaddr, uint64_t size, uint32_t keys) const;
	// Advances whenever a checked range is forgotten, so an IsColorMetadataChecked result seen
	// under an unchanged epoch still holds.
	[[nodiscard]] uint64_t ColorMetadataEpoch() const {
		return m_color_metadata_epoch.load(std::memory_order_relaxed);
	}
	// Color metadata an image heap applies clears from on each draw (KYTY_DCC_GATE). The
	// generation moves when a GPU write, download or write-back touches one of these ranges.
	void WatchColorMetadata(uint64_t vaddr, uint64_t size) { m_watched_metadata.Watch(vaddr, size); }
	[[nodiscard]] uint64_t WatchedColorMetadataGeneration() const {
		return m_watched_metadata.Generation();
	}
	// Advances whenever a buffer is registered or unregistered (GPU thread).
	[[nodiscard]] uint64_t BufferSetEpoch() const noexcept { return m_buffer_set_epoch; }
	// KYTY_BIND_MEMO: see MemoryTracker::CpuDirtyEpoch.
	[[nodiscard]] uint64_t CpuDirtyEpoch(uint64_t vaddr, uint64_t size) const {
		return m_memory_tracker.CpuDirtyEpoch(vaddr, size);
	}
	// KYTY_BIND_MEMO: a kept binding still counts as a use of its buffer (GC age).
	void TouchBinding(const Buffer& buffer, uint64_t vaddr, uint64_t size) {
		TouchBuffer(buffer);
		NoteTouch(vaddr, size);
	}
	// KYTY_UPLOAD_HEAD (uploadHeadPolicy.h): the command buffer being recorded uses the bytes of a
	// cached buffer over the range.
	void NoteTouch(uint64_t vaddr, uint64_t size);
	// KYTY_BIND_MEMO_STATS: synchronizations that uploaded CPU data, or that copied an image or
	// went through imported memory (GPU thread).
	[[nodiscard]] uint64_t SyncUploads() const noexcept { return m_sync_uploads; }
	[[nodiscard]] uint64_t SyncOther() const noexcept { return m_sync_other; }
	void               ProcessFaultBuffer();
	void               ProbeGuestDmaFaults(uint64_t hash, const char* kind) { m_fault_manager.ProbeGuestFaults(hash, kind); }
	// Synchronizes the queued BDA ranges that are mapped, with deferred uploads (see
	// BeginDeferredUploads).
	void               SynchronizeBda(const RangeSet& mapped);
	// False when no range is queued, so SynchronizeBda would find nothing (KYTY_BDA_SYNC_FLAG=0:
	// always true).
	[[nodiscard]] bool HasPendingBdaSync() const noexcept;
	void               SynchronizeBuffersInRange(uint64_t vaddr, uint64_t size);
	// Queue after the range's state change becomes visible, or a drain could consume it first.
	void                   QueueBdaSync(uint64_t vaddr, uint64_t size);
	[[nodiscard]] RangeSet TakeBdaSync();
	// KYTY_REPROTECT_BATCH (see BeginDeferredUploads): GPU thread, at a guest sync point (after
	// the command-processor back thread drained). Applies the batched re-protections, then copies
	// their bytes. No-op when the batch is off or empty.
	void                   FlushBatchedUploads();
	void                   FlushWrittenProtect(); // KYTY_WRITTEN_SYNC_DEFER: before each command packet
	[[nodiscard]] static bool ReprotectBatchEnabled() noexcept;
	void               RunGarbageCollector();
	// KYTY_MEM_IMPORT (GPU thread, RenderContext::UnmapMemory after the range was published): the
	// imported buffers touching the range are deleted, their physical pages may be mapped elsewhere.
	void               DropImported(uint64_t vaddr, uint64_t size);
	// KYTY_MEM_IMPORT: KYTY_MEM_IMPORT_EXCLUDE ranges and buffers the safety net sent back to copies.
	[[nodiscard]] bool ImportExcludedRange(uint64_t vaddr, uint64_t size) const;
	// KYTY_MEM_IMPORT: drops the imported buffers of the range for good; it uploads to device memory.
	void               DemoteImported(uint64_t vaddr, uint64_t size);
	// KYTY_MEM_IMPORT_SHADERS: set around a compute dispatch's bindings (0 ends the scope).
	void               BeginImportShader(uint64_t cs_address);
	void               EndImportShader() noexcept { m_import_shader = 0; }
	[[nodiscard]] uint64_t ImportShader() const noexcept { return m_import_shader; }
	[[nodiscard]] bool ImportActive() const noexcept { return m_import != nullptr; }
	// KYTY_MEM_IMPORT (GPU thread): the command processor is about to write [vaddr, vaddr + size)
	// with the CPU (WRITE_DATA, DMA fill/copy), ahead of the GPU work recorded before it. On imported
	// memory that work reads the guest's bytes when it runs, so the write first waits for every
	// earlier GPU access to those bytes (64 KiB granularity). No-op without imported memory.
	void BeforeCpuWrite(uint64_t vaddr, uint64_t size);
	// KYTY_UNMAP_RANGE_WAIT (GPU thread): latest tick whose work bound a cached buffer over the range
	// (0: none; UINT64_MAX: the range is outside the tracked address space).
	[[nodiscard]] uint64_t LatestUseTick(uint64_t vaddr, uint64_t size);
	// KYTY_UNMAP_RANGE_WAIT (GPU thread): the range has GPU-written bytes, readbacks being published,
	// or imported buffers, so an unmap must finish the queue.
	[[nodiscard]] bool     UnmapNeedsFinish(uint64_t vaddr, uint64_t size);
	// KYTY_UNMAP_RANGE_WAIT=2: LatestWriteTick (a second, independent tracker) for the verification.
	[[nodiscard]] uint64_t UnmapVerifyWriteTick(uint64_t vaddr, uint64_t size) { return LatestWriteTick(vaddr, size); }
	static void        ReportImport(double seconds);
	// KYTY_STREAM_REUSE: one "PERF streamreuse" line (stream path outcomes since the last one).
	static void        ReportStreamReuse(double seconds, uint64_t frames);
	static void        ReportWrittenDefer(double seconds, uint64_t frames);

private:
	friend struct BufferCacheTestAccess;
	class HostImport;

	// Tests only (BufferCacheTestAccess): called right after the tracker update of a written
	// synchronization, before its copy is recorded (KYTY_WRITTEN_SYNC_DEFER: inside the packet handler).
	inline static void (*s_written_defer_hook)(void* context, uint64_t vaddr, uint64_t size) = nullptr;
	inline static void* s_written_defer_hook_context = nullptr;

	// KYTY_MEM_IMPORT (GPU thread): the bytes of an imported buffer are guest memory, so publishing
	// GPU writes is only waiting for them. Drops the GPU ownership of [vaddr, vaddr + size) once every
	// GPU write to it completed; when one is still running, waits for it if `may_wait`, else stores
	// its tick in `wait_tick` (submitted) and returns false.
	[[nodiscard]] bool PublishImported(uint64_t vaddr, uint64_t size, bool may_wait,
	                                   uint64_t* wait_tick);
	[[nodiscard]] bool IsImportedRange(uint64_t vaddr, uint64_t size);

	void PublishFaultWindow(uint64_t vaddr, bool is_write);

	// A guest-fault readback whose copy was submitted without waiting on the GPU thread: the
	// priority-operation thread publishes it and releases the page protection.
	struct ReadbackCompletion {
		std::mutex              mutex;
		std::condition_variable signal;
		bool                    done = false;
		// Readback-queue copy: the faulting thread waits for `side_tick` and runs `side_publish`.
		uint64_t                     side_tick = 0;
		Common::UniqueFunction<void> side_publish;
		void Signal() {
			{
				std::lock_guard lock(mutex);
				done = true;
			}
			signal.notify_all();
		}
		void Wait() {
			std::unique_lock lock(mutex);
			signal.wait(lock, [this] { return done; });
		}
	};
	struct PendingPublish {
		uint64_t                            begin = 0;
		uint64_t                            end   = 0;
		uint64_t                            tick  = 0;
		std::shared_ptr<ReadbackCompletion> done;
		bool                                side = false; // published by the faulting thread
	};
	[[nodiscard]] std::shared_ptr<ReadbackCompletion> FindPendingPublish(uint64_t vaddr,
	                                                                     uint64_t size);
	// GPU thread: waits until no queued fault readback covers the range (its publication
	// releases the page protection, which must not race new GPU ownership of the pages).
	// `eager`: also KYTY_EAGER_READBACK downloads (a write binding notes itself instead, EagerNoteWrite).
	void WaitPendingPublishes(uint64_t vaddr, uint64_t size, bool eager = true);
	// KYTY_EAGER_READBACK (see bufferCache.cpp).
	struct EagerPublish {
		RangeSet                            ranges; // page-aligned guest ranges the copy downloads
		RangeSet                            keep;   // pages bound for writing since: they stay GPU-modified
		RangeSet                            bytes;  // the downloaded bytes (other bytes of the pages are clean)
		std::vector<std::pair<uint64_t, uint64_t>> spans; // =2: the downloaded bytes (begin, size)
		std::shared_ptr<ReadbackCompletion> done;
		bool                                publishing = false;
	};
	void EagerNoteRead(uint64_t vaddr, uint64_t size);
	void EagerNoteWrite(uint64_t vaddr, uint64_t size);
	void EagerRecord();
	void EagerPublishRun(EagerPublish& entry, Common::UniqueFunction<void>& publish);
	// Readers: an eager download in flight over the range (nullptr: none).
	[[nodiscard]] std::shared_ptr<ReadbackCompletion> FindEagerPublish(uint64_t vaddr, uint64_t size,
	                                                                   bool bytes = false);
	[[nodiscard]] bool RecordDownload(Buffer& buffer, uint64_t vaddr, uint64_t size,
	                                  Common::UniqueFunction<void>& publish);
	[[nodiscard]] std::shared_ptr<ReadbackCompletion> DownloadForFault(Buffer& buffer, uint64_t vaddr,
	                                                                   uint64_t size,
	                                                                   bool side_ok = false);
	// KYTY_READBACK_QUEUE (GPU thread): makes a write recorded now wait for readback-queue copies
	// of the same bytes, and notes the command-buffer tick that may write each 64 KiB of guest
	// memory through a cached buffer (not for CPU-data uploads, see the definition).
	void NoteBufferWrite(uint64_t vaddr, uint64_t size, bool cpu_upload = false);
	// Submitted main-queue command buffers not yet complete.
	[[nodiscard]] uint64_t MainQueueBacklog();
	// True when every such write to the range has completed on the GPU.
	[[nodiscard]] bool WritesComplete(uint64_t vaddr, uint64_t size);
	// Latest main-queue tick that wrote GPU data to the range (0: none known); UINT64_MAX when the
	// range is not tracked or was written by the command buffer being recorded.
	[[nodiscard]] uint64_t LatestWriteTick(uint64_t vaddr, uint64_t size);
	// KYTY_SYNC_SIDE_READS: ReadMemoryWindow through the readback queue; false when not taken.
	// `need`, `need_size`: the bytes the caller reads (0: the window). Only eager downloads of those are waited for.
	bool ReadWindowOnSideQueue(Buffer& buffer, uint64_t begin, uint64_t size, uint64_t need = 0, uint64_t need_size = 0);
	// Clears the GPU-written mark of the range except on pages of eager downloads in flight (their publication does).
	void UnmarkExceptEager(uint64_t vaddr, uint64_t size);
	// Waits for the eager downloads in flight that EagerMustWait selects for the range.
	void WaitEager(uint64_t vaddr, uint64_t size, EagerWait kind);
	void CollectDownload(Buffer& buffer, uint64_t vaddr, uint64_t size,
	                     std::vector<vk::BufferCopy>& copies, uint64_t& total_size);
	void DownloadBarrier(bool before);
	// Without `barriers` the caller records them around several calls.
	void RecordCollected(Buffer& buffer, std::vector<vk::BufferCopy> copies, uint64_t total_size,
	                     Common::UniqueFunction<void>& publish, bool may_wait = true, bool barriers = true);
	[[nodiscard]] std::shared_ptr<ReadbackCompletion>
	DownloadCollected(Buffer& buffer, uint64_t vaddr, uint64_t size,
	                  std::vector<vk::BufferCopy> copies, uint64_t total_size,
	                  std::shared_ptr<ReadbackCompletion> done);

	bool IsBufferInvalid(BufferId id) const { return !id || m_slot_buffers[id].is_deleted; }

	using BufferMap = std::map<uint64_t, BufferId>;
	struct OverlapResult {
		BufferMap::iterator first;
		BufferMap::iterator last;
		uint64_t            begin;
		uint64_t            end;
		bool                has_stream_leap;
	};

	using PageTable = MultiLevelPageTable<BufferId, CACHING_PAGEBITS, 44, 20>;
	static_assert(CACHING_PAGESIZE == (uint64_t {1} << PageTable::kPageBits));
	void WriteDataBuffer(Buffer& buffer, uint64_t address, const void* source, uint64_t size);
	void TouchBuffer(const Buffer& buffer);
	[[nodiscard]] BufferMap::iterator FirstOverlap(uint64_t address);
	[[nodiscard]] OverlapResult       ResolveOverlaps(uint64_t vaddr, uint64_t size,
	                                                  bool allow_stream_leap);
	void JoinOverlap(BufferId new_id, BufferId overlap_id, bool accumulate_stream_score);
	[[nodiscard]] BufferId CreateBuffer(uint64_t vaddr, uint64_t size);
	void                   Register(BufferId id);
	void Unregister(BufferId id);
	template <bool insert>
	void ChangeRegister(BufferId id);
	void DeleteBuffer(BufferId id, bool retired = false);
	[[nodiscard]] bool SynchronizeBuffer(Buffer& buffer, uint64_t vaddr, uint64_t size,
	                                     bool is_written, bool is_texel_buffer,
	                                     Common::SlotId image = {});
	void BeginUploadBatch() noexcept;
	void EndUploadBatch();
	// KYTY_UPLOAD_HEAD: moves the copies to the head of the submission when nothing recorded in this
	// command buffer uses their destination; false: the caller records them in place.
	[[nodiscard]] bool HoistUpload(const Buffer& buffer, vk::Buffer source,
	                               std::span<const vk::BufferCopy> copies);
	// `may_defer`: a read-only synchronization, whose bytes may be copied later (see
	// BeginDeferredUploads).
	[[nodiscard]] vk::Buffer UploadCopies(Buffer& buffer, std::span<vk::BufferCopy> copies,
	                                      uint64_t total_size, bool may_defer = false);
	// KYTY_PROTECT_COALESCE (default 1, 0 disables; GPU thread, SynchronizeBda): between Begin
	// and End, the upload re-protections of all synchronized buffers are applied together in
	// merged runs (PageManager::BeginDeferredProtect), and the guest bytes of those uploads are
	// copied into the (coherent) staging memory only after them: at End, or before any
	// submission. Begin returns false (nothing deferred) when the switch is off or staging is
	// not coherent.
	// KYTY_REPROTECT_BATCH=1 (default; 0 = off; 2 = 1 plus a read-back of the applied protections)
	// extends that deferral to every read-only synchronization of the GPU threads (GPU thread and
	// command-processor back thread), and keeps it open across synchronizations: the deferred
	// re-protections and copies are applied before every submission (pre-submit) and at every
	// guest sync point (FlushBatchedUploads: non-pipelined packets that may publish progress or
	// wait for the guest, guest commands, command-processor slice boundaries). A page written by
	// the guest before the flush stays writable meanwhile and its new bytes are in the copy; a
	// write after the flush faults as before. Begin/End then do nothing (Begin returns false).
	[[nodiscard]] bool BeginDeferredUploads();
	void               FlushDeferredUploads();
	void               EndDeferredUploads();
	void               EnsureReprotectBatch();
	// image: the image ObtainBuffer selected for a formatted read (none: nothing to copy).
	[[nodiscard]] bool SynchronizeBufferFromImage(Buffer& buffer, Common::SlotId image);
	// Synchronous downloads publish before returning; asynchronous callers wait before reuse.
	template <bool async>
	[[nodiscard]] bool DownloadBufferMemory(Buffer& buffer, uint64_t vaddr, uint64_t size);
	void               ForgetColorMetadataChecks(uint64_t vaddr, uint64_t size, bool binding = true);

	GraphicContext&                                   m_graphics;
	CommandScheduler&                                 m_scheduler;
	// Declared first among the owners: imported chunks outlive every buffer bound to them.
	std::unique_ptr<HostImport>                       m_import;
	std::unique_ptr<HostImport>                       m_guest_compute_read_import;
	std::vector<std::unique_ptr<Buffer>>               m_guest_compute_read_buffers;
	FaultManager                                      m_fault_manager;
	Buffer                                            m_gds_buffer;
	Buffer                                            m_bda_pagetable_buffer;
	Common::SlotVector<Buffer>                        m_slot_buffers;
	Common::LeastRecentlyUsedCache<BufferId, uint64_t> m_lru_cache;
	BufferMap                                         m_buffers;
	uint64_t                                          m_buffer_set_epoch = 0;
	uint64_t                                          m_sync_uploads     = 0;
	uint64_t                                          m_sync_other       = 0;
	PageTable                                         m_page_table;
	RangeSet                                          m_gpu_modified_ranges;
	// KYTY_CP_PIPELINE: the GPU thread's program lookups test the ranges while the back thread runs.
	std::mutex                                        m_gpu_ranges_mutex;
	struct OwnedWrite {
		uint64_t             vaddr = 0, tick = 0;
		std::vector<uint8_t> bytes;
	};
	// OverlayOwnedWrites, oldest first: the CP pipeline's front and back threads both read backings.
	std::vector<OwnedWrite> m_owned_writes;
	std::mutex              m_owned_mutex;
	std::atomic<size_t>     m_owned_count {0};
	// One per TileManager::ColorClearSlots key slot.
	std::array<RangeSet, 8>                           m_checked_color_metadata;
	std::atomic<uint64_t>                             m_color_metadata_epoch {0};
	ImageHeapPolicy::WatchedRanges                    m_watched_metadata;
	// Leaf lock: taken under TextureCache::m_lock (WritePublishTick), never takes another lock.
	std::mutex                                        m_pending_mutex;
	std::vector<PendingPublish>                       m_pending_publishes;
	std::unique_ptr<ReadbackQueue>                    m_readback_queue;
	MultiLevelPageTable<uint64_t, 16, 44, 16>         m_write_ticks;
	std::vector<std::pair<uint64_t, uint64_t>> m_import_demoted; // GPU thread (SealLateReads)
	uint64_t m_import_shader = 0; // listed compute shader binding now (KYTY_MEM_IMPORT_SHADERS)
	// KYTY_MEM_IMPORT: latest tick that may read each 64 KiB of imported memory (BeforeCpuWrite).
	MultiLevelPageTable<uint64_t, 16, 44, 16>         m_read_ticks;
	// KYTY_UNMAP_RANGE_WAIT: latest tick that bound a cached buffer over each 64 KiB (reads and writes).
	MultiLevelPageTable<uint64_t, 16, 44, 16>         m_use_ticks;
	// The last chunks NoteUse wrote and their tick: a binding inside them at the same tick is skipped.
	// shortcut: one slot, so draws alternating large ranges still walk their chunks; keep one per buffer if
	// a profile shows NoteUse.
	uint64_t                                          m_use_first = 1, m_use_last = 0, m_use_tick = 0;
	void                                              NoteUse(uint64_t vaddr, uint64_t size);
	struct SideCopy {
		uint64_t begin = 0, end = 0, tick = 0;
	};
	std::vector<SideCopy> m_side_copies; // readback-queue copies that may still run (GPU thread)
	// KYTY_EAGER_READBACK. Leaf lock, like m_pending_mutex.
	bool                                        m_eager = false;
	uint32_t                                    m_sync_download = 0; // GPU thread: DownloadBufferMemory<false> waiting
	std::mutex                                  m_eager_mutex;
	RangeSet                                    m_eager_pages; // read back while GPU-written, never forgotten
	std::vector<EagerWrite>                     m_eager_writes;
	std::vector<std::shared_ptr<EagerPublish>> m_eager_publishes;
	uint64_t              m_side_completed = 0;
	MemoryTracker                                     m_memory_tracker;
	BufferCachePolicy::PendingRanges                  m_bda_sync;
	StreamBuffer                                      m_staging_buffer;
	struct BatchRange {
		vk::Buffer buffer;
		uint64_t   begin = 0;
		uint64_t   end   = 0;
	};
	uint32_t                m_upload_batch_depth = 0;
	std::vector<BatchRange> m_batch_ranges; // destinations copied since the batch's leading barrier
	struct DeferredCopy {
		uint64_t address;
		uint8_t* destination;
		uint64_t size;
	};
	bool                                              m_deferring_uploads = false;
	bool                                              m_reprotect_batch   = false;
	std::mutex                                        m_deferred_mutex; // deferred protections + copies
	std::vector<DeferredCopy>                         m_deferred_copies;
	const bool                                        m_stream_host_cached;
	StreamBuffer                                      m_stream_buffer;
	// KYTY_AB_FLAG=stream_host_cached: a ring in the default memory for the forced-off arm.
	std::unique_ptr<StreamBuffer>                     m_stream_default;
	// KYTY_STREAM_REUSE: stream copies of CPU-dirty ranges (front and back thread, never at once).
	std::unique_ptr<StreamReuse::Table> m_stream_reuse = std::make_unique<StreamReuse::Table>();
	StreamBuffer                                      m_download_buffer;
	StreamBuffer                                      m_device_buffer;
	TextureCache&                                     m_texture_cache;
	uint64_t                                          m_total_used_memory  = 0;
	uint64_t m_trigger_gc_memory  = 1ull * 1024 * 1024 * 1024;
	uint64_t m_critical_gc_memory = 2ull * 1024 * 1024 * 1024;
	uint64_t m_gc_tick            = 0;
};

// KYTY_LATE_READ_PROF=N (measurement, default 0): late-read detector for a static guest-memory
// mapping. Guest ranges that a draw or dispatch reads (vertex, index, descriptor buffers, indirect
// arguments) are hashed when the command processor binds them, then again in a priority operation once
// the host GPU completed that work, ahead of any label released after them. A range whose bytes
// changed with no emulator-side backing write overlapping it in between (label delivery, readback
// publication, CP write) was rewritten by the guest while the GPU could still read it. One batch in N
// is checked. "PERF lateread" lines (KYTY_PERF_STATS=1).
// KYTY_WFAULT_DELAY_US=N (measurement, default 0): every guest-thread write fault spins N us before it
// is resolved (slope test, "PERF wfault" lines).
// Unhandled guest fault with KYTY_MEM_IMPORT_LOG: BufferCache::DescribeFault of the import cache, if any.
void DescribeImportFault(const uint64_t* values, size_t count);

namespace LateRead {
enum class Site : uint8_t { None, Vertex, Index, Descriptor, Indirect, Count };
[[nodiscard]] bool Enabled() noexcept;
// The ObtainBuffer reads inside the scope come from `site`.
class Scope {
public:
	explicit Scope(Site site) noexcept;
	~Scope();
	KYTY_CLASS_NO_COPY(Scope);

private:
	Site m_previous;
};
// Any thread, before and after the write: the emulator writes guest bytes through the backing
// (kernel/memory.cpp TryWriteBacking) or the command processor writes them directly (WRITE_DATA,
// end-of-pipe labels written at release).
void NoteBackingWrite(uint64_t vaddr, uint64_t size, bool cp = false) noexcept;
void Report(double seconds, uint64_t frames);
// KYTY_MEM_IMPORT_WATCH=1 (with KYTY_MEM_IMPORT; 0 = off): the safety net checks every batch, but a
// bound imported range is copied only when the guest is about to write one of its pages, which are
// write-protected at bind.
// With KYTY_LATE_READ_PROF also set, the copy at bind runs too and both verdicts are compared.
[[nodiscard]] int WatchMode() noexcept;
// g_cpu_dirty_hook (region lock held): the guest is about to write [vaddr, vaddr + size).
void BeforeCpuDirty(uint64_t vaddr, uint64_t size);
} // namespace LateRead

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_BUFFERCACHE_H_
