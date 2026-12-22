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
#include "graphics/host_gpu/renderer/pipeline/descriptorHeap.h"
#include "graphics/host_gpu/renderer/pipeline/imageHeap.h"
#include "graphics/host_gpu/renderer/pipeline/pipelineCache.h"
#include "graphics/host_gpu/renderer/rayTracing.h"
#include "kernel/eventQueue.h"

#include <atomic>
#include <memory>
#include <shared_mutex>
#include <span>
#include <utility>
#include <vector>

namespace Libs::VideoOut {
class VideoOutDriver;
}

namespace Libs::Graphics {

class GuestGpu;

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
	[[nodiscard]] bool InvalidateMemory(uint64_t vaddr, uint64_t size);
	// KYTY_EOP_AT_GPU: an end-of-pipe label delivered at host-GPU completion, on any thread but the
	// GPU thread's caches are never waited for. Written through the backing, then the trackers see
	// it as a guest write. NotBacking: nothing written. GpuOwned: written to the backing only, a
	// readback of GPU bytes would overwrite it (the caller writes it again from the GPU thread).
	enum class CompletedWrite { Done, NotBacking, GpuOwned };
	[[nodiscard]] CompletedWrite WriteCompletedLabel(uint64_t vaddr, const void* data, uint64_t size);
	// KYTY_EOP_AT_GPU: queues `command` on the GPU thread unless the guest GPU is stopping.
	void TrySendGpuCommand(Common::UniqueFunction<void>&& command);
	[[nodiscard]] bool IsMapped(uint64_t vaddr, uint64_t size) const noexcept;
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
	void               MapMemory(uint64_t vaddr, uint64_t size);
	void               UnmapMemory(uint64_t vaddr, uint64_t size);
	// One GPU-thread pass over [address, size) ranges, each handled as by UnmapMemory, in order.
	void               UnmapMemoryBatch(std::span<const std::pair<uint64_t, uint64_t>> ranges);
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
	struct InterruptEqRegistration {
		LibKernel::EventQueue::KernelEqueue eq       = LibKernel::EventQueue::KERNEL_EQUEUE_INVALID;
		int                                 event_id = 0;
	};

	// Waits for the image write-backs over the range's pages; returns whether any overlapped.
	bool WaitWriteBacks(uint64_t vaddr, uint64_t size);
	// KYTY_UNMAP_RANGE_WAIT (GPU thread, UnmapMemory): waits for the work that used the range and
	// returns true, or returns false when the caller must finish the queue.
	bool WaitUnmapRange(uint64_t vaddr, uint64_t size);
	// GPU thread (or teardown): UnmapMemory's work for one range.
	void UnmapRangeOnGpuThread(uint64_t vaddr, uint64_t size);

	GraphicContext&           m_graphics;
	Common::Mutex             m_mutex;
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
	VideoOut::VideoOutDriver* m_video_out = nullptr;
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
