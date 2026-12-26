#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RENDERCONTEXT_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RENDERCONTEXT_H_

#include "common/abi.h"
#include "common/assert.h"
#include "common/common.h"
#include "common/threads.h"
#include "graphics/host_gpu/pageManager.h"
#include "graphics/host_gpu/rangeSet.h"
#include "graphics/host_gpu/renderer/cache/bufferCache.h"
#include "graphics/host_gpu/renderer/cache/samplerCache.h"
#include "graphics/host_gpu/renderer/cache/textureCache.h"
#include "graphics/host_gpu/renderer/commandScheduler.h"
#include "graphics/host_gpu/renderer/hostGpuClock.h"
#include "graphics/host_gpu/renderer/occlusionQueries.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/pipeline/descriptorHeap.h"
#include "graphics/host_gpu/renderer/pipeline/imageHeap.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/rayTracing.h"
#include "kernel/eventQueue.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <memory>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <utility>
#include <vector>

namespace Libs::VideoOut {
class VideoOutDriver;
}

namespace Libs::Graphics {

class GuestGpu;

class RenderContextLock final {
public:
	explicit RenderContextLock(Common::Mutex& mutex):m_mutex(mutex) { m_mutex.Lock(); ++s_depth; }
	~RenderContextLock() { --s_depth; m_mutex.Unlock(); }
	RenderContextLock(const RenderContextLock&)=delete;
	RenderContextLock& operator=(const RenderContextLock&)=delete;
	[[nodiscard]] static bool HeldBySelf() { return s_depth!=0; }
private:
	Common::Mutex& m_mutex;
	inline static thread_local unsigned s_depth=0;
};
[[nodiscard]] bool TryGpuCodeContextEntry(Common::Mutex& mutex);
class RenderContext {
public:
	explicit RenderContext(GraphicContext& graphics);
	~RenderContext();
	KYTY_CLASS_NO_COPY(RenderContext);

	[[nodiscard]] GraphicContext&           GetGraphics() const noexcept { return m_graphics; }
	void                                    InitializeGpu(VideoOut::VideoOutDriver* video_out);
	void                                    ShutdownGpu();
	[[nodiscard]] GuestGpu&                 GetGpu() const;
	[[nodiscard]] VideoOut::VideoOutDriver& GetVideoOut() const;
	// False without a display (GPU capture replay): flips are dropped.
	[[nodiscard]] bool                      HasVideoOut() const { return m_video_out != nullptr; }

	Common::Mutex&      GetMutex() { return m_mutex; }
	CommandScheduler&   GetCommandScheduler() { return m_command_scheduler; }
	PipelineCache&      GetPipelineCache() { return m_pipeline_cache; }
	DescriptorHeap&     GetDescriptorHeap() { return m_descriptor_heap; }
	ImageHeap&          GetImageHeap() { return m_image_heap; }
	SamplerCache&       GetSamplerCache() { return m_sampler_cache; }
	BufferCache&        GetBufferCache() { return m_buffer_cache; }
	TextureCache&       GetTextureCache() { return m_texture_cache; }
	RenderExecutor&     GetRenderExecutor() { return m_render_executor; }
	OcclusionQueries&   GetOcclusionQueries() { return m_occlusion_queries; }
	HostGpuClock&       GetHostGpuClock() { return m_host_gpu_clock; }
	RayTracing*         GetRayTracing() { return m_ray_tracing.get(); } // With ray queries only.

	// Resolver behind LibKernel::Memory::HandleGpuFault: Read publishes GPU-written bytes, Write
	// invalidates the cached copies; Execute/Unknown return false. Takes locks and may wait for the
	// GPU (not async-signal-safe).
	[[nodiscard]] bool HandleFault(PageFaultAccess access, uint64_t fault_vaddr) noexcept;
	// LibKernel::Memory::ServeCpuWriteWatch, on a guest thread: the CPU-only part of a HandleFault write on one
	// tracker page that the BufferCache alone write-watches. No guest resource scope, CP back thread or texture
	// write-back may be active; never drains, waits for the GPU or sends it work, and applies no read-ahead.
	[[nodiscard]] bool TryCpuWriteFault(uint64_t page);
	// The caller pins this Direct page while the CP publishes it and, for a store, invalidates its GPU views.
	[[nodiscard]] bool TryCpuGpuFault(uint64_t page,bool write);
	// GPU thread: publishes the GPU-only bytes of the range to the guest backing (exact buffer
	// readback when `buffers`, image downloads) and marks its images as holding none; `gate` counts a publication. False when
	// bytes stay GPU-only: inside a DirectCpu scope or on the CP back thread, over a retained image, or unpublishable.
	[[nodiscard]] bool PublishNativeBiased(uint64_t address,uint64_t size,PerfStats::Counter gate,bool buffers);
	// Publishes the whole buffers and images overlapping the range; drop then retires them. Nothing reaches it in this build: its
	// callers are NativeLastResort and the admission of a deferred capture span (m_native_capture_yield), never set.
	[[nodiscard]] bool YieldNativeBiased(uint64_t address,uint64_t size,PerfStats::Counter gate,bool drop);
	// GPU thread: retires the cached buffers reaching past the pages of the range that hold
	// only backing bytes, with no image publication over their extent. False when such a buffer is left (GPU-only bytes,
	// a pending publish or write-back, a busy lock), or outside the GPU thread.
	[[nodiscard]] bool RetireCleanBuffersPast(uint64_t address,uint64_t size);
	// False when a registered buffer, a retained view or a write-back covers bytes of
	// `image` outside `kept`; a whole download of the image would replace those with its own, perhaps older, texels.
	[[nodiscard]] bool NativeImageAuthority(GuestRange image,GuestRange kept);
	// Before a publication of `range`: the cause ("overflow", "locked") when an image it selects lacks that authority past
	// `kept` or cannot be listed, counted as a refusal of `gate`; null when every such image may be downloaded whole.
	[[nodiscard]] const char* NativeSelectionRefusal(GuestRange range,GuestRange kept,PerfStats::Counter gate);
 [[nodiscard]] std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch> GuestComputeOwner() const noexcept { return std::atomic_load(&m_guest_compute_owner); }
 [[nodiscard]] bool CopyGuestComputeBacking(uint64_t address,void* data,uint64_t size,bool copy_private=true);
 // A draw resource scope also serves the target leases its draw already holds (null outside one).
 void SetGuestDrawTargets(const std::vector<LibKernel::Memory::DirectCpuLease>* targets) noexcept { m_guest_draw_targets=targets; }
 // The attachment snapshots GuestDrawAttachmentSnapshot answers from.
 void SetGuestDrawAttachmentSnapshots(std::span<const LibKernel::Memory::DirectGpuDrawAttachment> attachments) noexcept { m_guest_draw_attachments=attachments; }
 [[nodiscard]] std::span<const uint8_t> GuestDrawAttachmentSnapshot(uint64_t address,uint64_t size) const noexcept;
 [[nodiscard]] bool HasGuestDrawTargets() const noexcept { return m_guest_draw_targets!=nullptr; }
 // `cpu_only`: unused.
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus BeginGuestComputeResources(std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch> owner,bool retry_texture_lock=false,std::chrono::steady_clock::time_point deadline={},GuestRange borrowed={},bool overwrite_borrowed=false,uint64_t draw_upload_tick=0,bool cpu_only=false);
 void EndGuestComputeResources();
 [[nodiscard]] ImageId BorrowedGuestImage(GuestRange range,bool storage=false) const;
 [[nodiscard]] std::shared_ptr<const LibKernel::Memory::DirectCpuRecord> RetainGuestImageWriter(uint64_t page) const;
 [[nodiscard]] bool PublishRetainedGuestImage(GuestRange range={});
 [[nodiscard]] bool HasRetainedGuestImages() const noexcept { return bool(std::atomic_load(&m_retained_guest_images)); }
 [[nodiscard]] bool HasPartialRetainedGuestImages() const noexcept;
 // The existing PM4 label and borrow path is only defined for the original single-image handoff.
 [[nodiscard]] GuestRange RetainedGuestImageRange() const;
 [[nodiscard]] ImageId RetainedGuestImageId(GuestRange range) const;
 [[nodiscard]] std::array<std::shared_ptr<const LibKernel::Memory::DirectCpuRecord>,2> RetainedGuestImageWriters() const;
 [[nodiscard]] bool DeferRetainedGuestLabel(uint64_t address,uint64_t value);
 // Completion may expose the label with the bytes still protected by the retained writer.
 [[nodiscard]] bool SignalRetiredGuestLabel();
 [[nodiscard]] bool HasRetainedGuestLabel() const noexcept { return m_retained_guest_label.has_value(); }
#if defined(KYTY_FEX_TEST_HOOKS)
 [[nodiscard]] bool RetainGuestComputeImageForTest(GuestRange range) { return RetainGuestComputeImage(range); }
#endif
 // Bounded retirement of `tick` for a guest resource scope; on expiry it stops with the scope still held.
 void WaitGuestScopeTick(uint64_t tick,const char* scope,std::chrono::steady_clock::time_point deadline={});
 [[nodiscard]] static bool ReuseGuestDrawScopeRetirement();
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus WaitGuestComputeRetired(const LibKernel::Memory::DirectGpuResourceBatch& owner,std::chrono::steady_clock::time_point deadline);
	[[nodiscard]] bool InvalidateMemory(uint64_t vaddr, uint64_t size);
	[[nodiscard]] bool InvalidateMemoryUntil(uint64_t vaddr, uint64_t size, std::chrono::steady_clock::time_point deadline);
	// KYTY_EOP_AT_GPU: an end-of-pipe label delivered at host-GPU completion, on any thread but the
	// GPU thread's caches are never waited for. Written through the backing, then the trackers see
	// it as a guest write. NotBacking: nothing written. GpuOwned: written to the backing only, a
	// readback of GPU bytes would overwrite it (the caller writes it again from the GPU thread).
	enum class CompletedWrite { Done, NotBacking, GpuOwned };
	[[nodiscard]] CompletedWrite WriteCompletedLabel(uint64_t vaddr, const void* data, uint64_t size);
	// KYTY_EOP_AT_GPU: queues `command` on the GPU thread unless the guest GPU is stopping.
	void TrySendGpuCommand(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin=LibKernel::Memory::CommandOriginGuest::Unknown);
	[[nodiscard]] bool WakeGuestMemoryWait(bool try_only = false, uint64_t release_ticket = 0) noexcept;
	[[nodiscard]] bool IsMapped(uint64_t vaddr, uint64_t size) const noexcept;
	void DescribeRange(uint64_t vaddr,uint64_t size,bool* registered,bool* gpu_modified);
	[[nodiscard]] bool IsAnyMapped(uint64_t vaddr, uint64_t size) const noexcept;
	void RestorePageProtection(uint64_t vaddr, uint64_t size) noexcept {
		m_page_manager.RestoreProtection(vaddr, size);
	}
	// After a guest protection change (sceKernelMprotect): watched pages get their watch back.
	// Returns the pages protected.
	uint64_t RestoreGuestProtection(uint64_t vaddr, uint64_t size, Common::VirtualMemory::Mode mode) noexcept {
		return m_page_manager.RestoreProtection(vaddr, size, mode, true);
	}
	[[nodiscard]] bool DescribeNearestMapping(uint64_t vaddr, uint64_t* begin,
	                                           uint64_t* end) const noexcept;
	[[nodiscard]] GuestGpuScopeRetry GpuScopeFault(uint64_t vaddr, PageFaultAccess access) const noexcept {
		return m_page_manager.GpuScopeFault(vaddr, access);
	}
	void               MapMemory(uint64_t vaddr, uint64_t size);
	// FEX build: true only when no mapped range covers a byte of the interval; a busy lock answers false.
	[[nodiscard]] bool MappedRangesDisjoint(uint64_t vaddr, uint64_t size) const noexcept;
	[[nodiscard]] bool WithFreshProgramRange(uint64_t address,uint64_t size,const std::function<void()>& commit);
	void               UnmapMemory(uint64_t vaddr,uint64_t size,LibKernel::Memory::CommandOriginGuest origin=LibKernel::Memory::CommandOriginGuest::UnmapMemory);
	// One GPU-thread pass over [address, size) ranges, each handled as by UnmapMemory, in order.
	void               UnmapMemoryBatch(std::span<const std::pair<uint64_t, uint64_t>> ranges);
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus TryGpuCodeAdmission(const std::shared_ptr<LibKernel::Memory::GpuCodePreparation>& preparation);
	// `clean_registered`: a cached range that holds no GPU-only byte reads as its backing (reads through the native route).
	// `direct_draw` (the direct draw route): no capture window is owned; none may be open either.
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus TryGpuCodeClean(std::span<const LibKernel::Memory::DirectCpuAlias> aliases,bool clean_registered=false,bool direct_draw=false);
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus PrepareDirectCpuAccess(const LibKernel::Memory::DirectCpuLease& lease,bool color_target);
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus PreparePm4PrefixWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,bool retired);
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus WithPm4PrefixWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect,bool retired);
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus PreparePrivateCodeCpuRead(uint64_t storage,uint64_t size);
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus ExecuteGuestComputeBufferFill(const ComputeCpuSnapshot& snapshot);
	const char* PrivateMemoryEffectGuest(uint64_t address,uint64_t size,const std::function<const char*()>& effect);
	const char* DirectGuardEffect(uint64_t address,std::chrono::steady_clock::time_point deadline,std::function<const char*()> effect);
	[[nodiscard]] bool DirectGuardReady(uint64_t address);
	// yield_epoch: the caller holds E and can retry without it; returns AGC_SET_FLIP_CP_EPOCH_YIELD, effect not run, when an in-place CP loop waits for E.
	const char* SetFlipMemoryEffectGuest(const std::function<const char*()>& effect,LibKernel::Memory::CommandOriginGuest origin=LibKernel::Memory::CommandOriginGuest::SetFlipMemoryEffect,bool yield_epoch=false);
	const char* PrepareSetFlipMemory(std::span<const LibKernel::Memory::AgcSetFlipView> views);
    const char* WithLoaderCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect);
	const char* WithSetFlipCpuWrite(std::span<const LibKernel::Memory::AgcSetFlipView> views,const std::function<const char*()>& effect);
	uint64_t PrivateRuntimeAllocationGuest(const std::function<uint64_t()>& allocate);
	bool PreparePrivateRuntime(uint64_t address,uint64_t size);
	void               PrepareBda();
	void               RunGarbageCollector();
	// KYTY_UNMAP_RANGE_WAIT: one "PERF unmapwait" line (unmap waits since the last one).
	static void        ReportUnmapWait(double seconds, uint64_t frames);
	// KernelBatchMap2: one pass over `ranges` merged reserved targets; `skipped` entry unmaps it covered.
	static void        NoteUnmapBatch(uint64_t ranges, uint64_t skipped);

	void AddInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id);
	void DeleteInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id);
	void TriggerInterrupt(int event_id, uint32_t context_id);

private:
 friend class RenderExecutor;
#if defined(KYTY_FEX_TEST_HOOKS)
 friend void ::GuestFixtures::WatchLoadTextureRendererContracts();
#endif
	struct InterruptEqRegistration {
		LibKernel::EventQueue::KernelEqueue eq       = LibKernel::EventQueue::KERNEL_EQUEUE_INVALID;
		int                                 event_id = 0;
	};

	// Waits for the image write-backs over the range's pages; returns whether any overlapped.
	bool WaitWriteBacks(uint64_t vaddr, uint64_t size);
	bool InvalidateMappedMemory(uint64_t vaddr, uint64_t size, std::chrono::steady_clock::time_point deadline);
	// KYTY_UNMAP_RANGE_WAIT (GPU thread, UnmapMemory): waits for the work that used the range and
	// returns true, or returns false when the caller must finish the queue.
	bool WaitUnmapRange(uint64_t vaddr, uint64_t size);
	void FinishPriorityOperations();
	// GPU thread (or teardown): UnmapMemory's work for one range.
	void UnmapRangeOnGpuThread(uint64_t vaddr, uint64_t size);

	GraphicContext&           m_graphics;
	Common::Mutex             m_mutex;
 std::shared_ptr<LibKernel::Memory::DirectGpuResourceBatch> m_guest_compute_owner;
 struct GuestComputePageWatch { Common::VirtualMemory::Mode cpu; bool gpu_may_write; };
 void SetGuestComputeWatches(bool enabled);
 std::vector<std::pair<uint64_t,GuestComputePageWatch>> m_guest_compute_watches;
 size_t m_guest_compute_watched=0;
 struct RetainedGuestImage {
  GuestRange range;
  ImageId image;
  std::shared_ptr<const LibKernel::Memory::DirectCpuRecord> writer;
  [[nodiscard]] bool SelectedBy(GuestRange requested) const noexcept {
   return requested.Empty() || (requested.address<range.End() && range.address<requested.End());
  }
 };
 struct RetainedGuestImages {
  std::array<RetainedGuestImage,2> images{};
  size_t count=0;
  bool paired=false;
  [[nodiscard]] std::span<const RetainedGuestImage> Views() const noexcept { return std::span(images).first(count); }
 };
 // PM4 callers must resolve overlapping backing reads and resource acquisitions before enabling this handoff.
 [[nodiscard]] bool RetainGuestComputeImage(GuestRange range) { return RetainGuestComputeImages(std::span(&range,1)); }
 [[nodiscard]] bool RetainGuestComputeImages(std::span<const GuestRange> ranges);
 std::shared_ptr<const RetainedGuestImages> m_retained_guest_images;
 std::array<std::weak_ptr<const LibKernel::Memory::DirectCpuRecord>,2> m_published_guest_image_writers;
 [[nodiscard]] bool PublishedGuestImageWritersPinned() const;
 GuestRange m_borrowed_guest_image{};
 bool m_overwrite_borrowed_guest_image=false;
 struct RetainedGuestLabel { LibKernel::Memory::DirectCpuLease lease; uint64_t value; };
 std::optional<RetainedGuestLabel> m_retained_guest_label;
 uint64_t m_retained_guest_readback_tick=0;
 uint64_t m_retained_guest_producer_tick=0; // Command processor only.
 void NoteRetainedGuestImageWrite();
 void StoreRetainedGuestLabel();
 [[nodiscard]] bool RecordRetainedGuestImage(GuestRange range);
 void CompleteRetainedGuestImage(GuestRange range={});
 const std::vector<LibKernel::Memory::DirectCpuLease>* m_guest_draw_targets=nullptr;
 // Unused deferred range and drop flag. Admission copies the requested range to m_native_capture_published before the
 // attempt. No reader checks that field.
 GuestRange m_native_capture_yield{};
 GuestRange m_native_capture_published{};
 bool m_native_capture_yield_drop=false;
 // Never set in this build: always null, with an empty object.
 const char* m_native_yield_cause=nullptr;
 [[nodiscard]] static bool NativeYieldTransient(const char* cause) noexcept;
 GuestRange m_native_yield_object{};
 // The named refusal of the last take-back, with the range of its object.
 // No caller in this build. A transient cause requests a retry only while the suspension budget allows it. The default cause
 // is null and the default object is empty.
 [[nodiscard]] LibKernel::Memory::DirectCpuStatus NativeYieldRefusal(uint64_t address,uint64_t size,std::optional<bool> last_resort_drop={},const char* cause=nullptr,GuestRange object={});
 // The last resort of a refused take-back (drain, retained writer, patient retry).
 [[nodiscard]] bool NativeLastResort(uint64_t address,uint64_t size,bool drop,const char* cause);
 [[nodiscard]] bool LastResortDrain(bool patient);
 [[nodiscard]] bool RetainedGuestImagesPublishable();
 std::span<const LibKernel::Memory::DirectGpuDrawAttachment> m_guest_draw_attachments;
	RenderExecutor            m_render_executor;
	CommandScheduler          m_command_scheduler;
	DescriptorHeap            m_descriptor_heap;
	SamplerCache              m_sampler_cache;
	PageManager               m_page_manager;
	BufferCache               m_buffer_cache;
	TextureCache              m_texture_cache;
	ImageHeap                 m_image_heap;
	PipelineCache             m_pipeline_cache; // Warm-up needs the image heap's descriptor layout.
	OcclusionQueries          m_occlusion_queries;
	HostGpuClock              m_host_gpu_clock;
	mutable std::shared_mutex m_mapped_ranges_mutex;
	RangeSet                  m_mapped_ranges;
	std::unique_ptr<GuestGpu> m_gpu;
	std::mutex m_guard_cp_mutex;
	bool m_guard_cp_open=false;
	VideoOut::VideoOutDriver* m_video_out = nullptr;
	bool m_private_runtime_allocation=false;
	uint64_t m_private_effect_address=0,m_private_effect_size=0;
	bool                      m_fault_process_pending = false;
	// KYTY_UNMAP_RANGE_WAIT: latest tick with work that may reach any guest range (device-address
	// shader memory, ray queries, the fault scan).
	std::atomic<uint64_t>     m_any_range_tick {0};

	std::unique_ptr<RayTracing> m_ray_tracing;

	Common::Mutex                        m_interrupt_mutex;
	std::vector<InterruptEqRegistration> m_interrupt_eqs;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_RENDERCONTEXT_H_
