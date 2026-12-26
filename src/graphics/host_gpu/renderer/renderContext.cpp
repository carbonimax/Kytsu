#include "graphics/host_gpu/renderer/renderContext.h"

#include "common/assert.h"
#include "common/logging/log.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/renderer/cache/recorderHostCopy.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/unmapWaitPolicy.h"
#include "graphics/presentation/videoOut.h"
#include "kernel/memory.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <vector>

namespace Libs::Graphics {

RenderContext::RenderContext(GraphicContext& graphics)
    : m_graphics(graphics), m_render_executor(*this), m_command_scheduler(*this, graphics),
      m_descriptor_heap(graphics, m_command_scheduler.GetMasterSemaphore()), m_sampler_cache(graphics),
      m_buffer_cache(graphics, m_command_scheduler, m_page_manager, m_texture_cache),
      m_texture_cache(graphics, m_command_scheduler, m_page_manager, m_buffer_cache),
      m_image_heap(*this, m_page_manager), m_pipeline_cache(graphics, &m_image_heap),
      m_occlusion_queries(graphics, m_command_scheduler), m_host_gpu_clock(graphics) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	m_command_scheduler.MarkMainRecorder();
	if (graphics.ray_query_enabled) {
		m_ray_tracing = std::make_unique<RayTracing>(*this);
	}
}

RenderContext::~RenderContext() {
	ShutdownGpu();
	m_command_scheduler.Shutdown();
}

void RenderContext::InitializeGpu(VideoOut::VideoOutDriver* video_out) {
	EXIT_IF(m_gpu != nullptr);
	m_video_out = video_out;
	m_gpu       = std::make_unique<GuestGpu>(*this);
}

void RenderContext::ShutdownGpu() {
	if (m_gpu != nullptr) {
		m_gpu->Shutdown();
		// KYTY_EOP_AT_GPU: label deliveries may still queue fix-ups on the guest GPU (refused once
		// it stops); they finish before it is destroyed. The GPU thread submitted everything.
		if (EopAtGpu::Enabled() && m_command_scheduler.Active()) {
			m_command_scheduler.DrainPriorityOperations();
		}
		m_gpu.reset();
	}
	if (m_video_out != nullptr) {
		if (m_command_scheduler.Active()) {
			m_command_scheduler.Finish();
		}
		m_command_scheduler.DrainPriorityOperations();
		m_video_out = nullptr;
	}
}

GuestGpu& RenderContext::GetGpu() const {
	EXIT_IF(m_gpu == nullptr);
	return *m_gpu;
}

VideoOut::VideoOutDriver& RenderContext::GetVideoOut() const {
	EXIT_IF(m_video_out == nullptr);
	return *m_video_out;
}

bool RenderContext::HandleFault(PageFaultAccess access, uint64_t fault_vaddr) noexcept {
	// The host reports the faulting byte, not the instruction's access width. Both caches
	// resolve its page; guessing a width can cross the end of a valid guest mapping.
	// Only reads and writes are tracking faults: an execute or unknown access is not resolved here
	// (it would otherwise publish GPU bytes as a read and report the fault handled).
	constexpr uint64_t fault_size = 1;
	// KYTY_CP_PIPELINE: a GPU-thread fault resolves through the caches the back thread uses.
	CpPipeline::NoteFrontFault(fault_vaddr);
	CpPipeline::Drain();
	if ((access != PageFaultAccess::Read && access != PageFaultAccess::Write) || !IsMapped(fault_vaddr, fault_size)) {
		return false;
	}
	// The access retries once the image write-backs over its page land.
	if (WaitWriteBacks(fault_vaddr, fault_size)) {
		return true;
	}
	if (access == PageFaultAccess::Write) {
		m_buffer_cache.InvalidateFaultMemory(fault_vaddr);
		m_texture_cache.InvalidateMemory(fault_vaddr, fault_size, RefreshProf::CpuFault);
		m_image_heap.InvalidateMemory(fault_vaddr, fault_size);
	} else {
		m_buffer_cache.ReadFaultMemory(fault_vaddr);
	}
	return true;
}

bool RenderContext::WaitWriteBacks(uint64_t vaddr, uint64_t size) {
	const auto tick = m_texture_cache.WriteBackTick(vaddr, size);
	if (tick == 0) {
		return false;
	}
	// The GPU thread can fault inside a draw, so it submits without running deferred operations.
	if (GuestGpu::IsGpuThread()) {
		m_command_scheduler.Wait(tick);
	} else if (tick == m_command_scheduler.CurrentTick()) {
		GetGpu().SendCommandSync([this, tick] { m_command_scheduler.Wait(tick); });
	}
	m_command_scheduler.WaitPriorityOperations(tick);
	return true;
}

bool RenderContext::InvalidateMemory(uint64_t vaddr, uint64_t size) {
	// Host I/O into the range, even one running past its mapping, would fail on its inaccessible
	// pages, and a later write-back would overwrite it.
	(void)WaitWriteBacks(vaddr, size);
	if (!IsMapped(vaddr, size)) {
		return false;
	}
	m_buffer_cache.InvalidateMemory(vaddr, size);
	m_texture_cache.InvalidateMemory(vaddr, size);
	m_image_heap.InvalidateMemory(vaddr, size);
	return true;
}

RenderContext::CompletedWrite RenderContext::WriteCompletedLabel(uint64_t vaddr, const void* data,
                                                                uint64_t size) {
	// The store comes first: a cache upload racing with it either copies the new bytes or is
	// redone, because the invalidation below marks them CPU-modified after the store.
	if (!Libs::LibKernel::Memory::TryWriteBacking(vaddr, data, size)) {
		return CompletedWrite::NotBacking;
	}
	if (!IsMapped(vaddr, size)) {
		return CompletedWrite::Done;
	}
	if (!m_buffer_cache.InvalidateCompletedWrite(vaddr, size)) {
		return CompletedWrite::GpuOwned;
	}
	m_texture_cache.InvalidateMemory(vaddr, size, RefreshProf::Label);
	m_image_heap.InvalidateMemory(vaddr, size);
	return CompletedWrite::Done;
}

void RenderContext::TrySendGpuCommand(Common::UniqueFunction<void>&& command) {
	if (m_gpu != nullptr && !m_gpu->IsStopping()) {
		m_gpu->SendCommand(std::move(command));
	}
}

bool RenderContext::IsMapped(uint64_t vaddr, uint64_t size) const noexcept {
	if (!GuestRange {vaddr, size}.Valid()) {
		return false;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges.Contains(vaddr, size);
}

bool RenderContext::IsAnyMapped(uint64_t vaddr, uint64_t size) const noexcept {
	if (!GuestRange {vaddr, size}.Valid()) {
		return false;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges.Intersects(vaddr, size);
}

bool RenderContext::DescribeNearestMapping(uint64_t vaddr, uint64_t* begin,
                                            uint64_t* end) const noexcept {
	std::shared_lock lock(m_mapped_ranges_mutex);
	return m_mapped_ranges.Nearest(vaddr, begin, end);
}

namespace {

struct UnmapStats {
	std::array<std::atomic<uint64_t>, static_cast<size_t>(UnmapWait::Reason::Count)> reasons {};
	std::atomic<uint64_t> calls {0}, full {0}, wait_ns {0};
	// Scoped waits: nothing used the range in flight, waited for a submitted tick, submitted first.
	std::atomic<uint64_t> idle {0}, waited {0}, submitted {0};
	// =2: checked unmaps, and the ones the full finish still changed (bytes, GPU-written state, a
	// later write tick still running, a priority operation on the range).
	std::atomic<uint64_t> verified {0}, miss_bytes {0}, miss_state {0}, miss_write {0}, miss_priority {0};
	// KernelBatchMap2 passes, their ranges and the entry unmaps they replaced.
	std::atomic<uint64_t> batches {0}, batch_ranges {0}, batch_skipped {0};
};
UnmapStats g_unmap_stats;

} // namespace

bool RenderContext::WaitUnmapRange(uint64_t vaddr, uint64_t size) {
	auto& st = g_unmap_stats;
	// A draw the CP pipeline's back thread is still recording may bind the range.
	CpPipeline::Drain();
	// Stream copies the recorder makes later read guest bytes without a use tick; the command loop
	// drains them before each command, but an unmap run inline on the GPU thread does not.
	RecorderHostCopy::DrainPending();
	UnmapWait::State state;
	state.texture      = m_texture_cache.IsRegionRegistered(vaddr, size);
	state.image_heap   = m_image_heap.HasMemory(vaddr, size);
	state.gpu_modified = m_buffer_cache.UnmapNeedsFinish(vaddr, size);
	state.import       = m_buffer_cache.ImportActive();
	state.priority     = m_command_scheduler.HasPendingPriorityOperations(vaddr, size);
	state.current_tick = m_command_scheduler.CurrentTick();
	state.use_tick     = std::max(m_buffer_cache.LatestUseTick(vaddr, size),
	                              m_any_range_tick.load(std::memory_order_relaxed));
	const auto decision = UnmapWait::Decide(state);
	st.reasons[static_cast<size_t>(decision.reason)].fetch_add(1, std::memory_order_relaxed);
	if (decision.reason != UnmapWait::Reason::Scoped) {
		return false;
	}
	if (decision.wait_tick == 0 || m_command_scheduler.IsFree(decision.wait_tick)) {
		st.idle.fetch_add(1, std::memory_order_relaxed);
	} else {
		(decision.wait_tick == state.current_tick ? st.submitted : st.waited).fetch_add(1, std::memory_order_relaxed);
		// The tick being recorded is submitted first.
		m_command_scheduler.Wait(decision.wait_tick);
	}
	// Publications queued by that submission (eager readbacks of its writes) land before the unmap.
	if (m_command_scheduler.HasPendingPriorityOperations(vaddr, size)) {
		m_command_scheduler.WaitPriorityOperations(m_command_scheduler.CurrentTick() - 1);
	}
	// Completed deferred operations run as after a finish (fault scans register buffers they found).
	m_command_scheduler.PopPendingOperations();
	if (UnmapWait::Mode() != 2) {
		return true;
	}
	// Verify: what the full finish still changes on the range was missed by the scoped wait.
	st.verified.fetch_add(1, std::memory_order_relaxed);
	static thread_local std::vector<uint8_t> before;
	static thread_local std::vector<uint8_t> after;
	const auto bytes = std::min<uint64_t>(size, 1u << 20);
	before.resize(bytes);
	after.resize(bytes);
	const bool read           = Libs::LibKernel::Memory::TryReadBacking(vaddr, before.data(), bytes);
	const bool gpu_modified   = m_buffer_cache.UnmapNeedsFinish(vaddr, size);
	const auto write_tick     = m_buffer_cache.UnmapVerifyWriteTick(vaddr, size);
	const bool write_running  = write_tick != 0 && write_tick != UINT64_MAX && !m_command_scheduler.IsFree(write_tick);
	const bool priority       = m_command_scheduler.HasPendingPriorityOperations(vaddr, size);
	const auto tick           = m_command_scheduler.CurrentTick();
	m_command_scheduler.Finish();
	m_command_scheduler.WaitPriorityOperations(tick);
	if (read && Libs::LibKernel::Memory::TryReadBacking(vaddr, after.data(), bytes) && before != after) {
		st.miss_bytes.fetch_add(1, std::memory_order_relaxed);
	}
	if (gpu_modified || m_buffer_cache.UnmapNeedsFinish(vaddr, size)) {
		st.miss_state.fetch_add(1, std::memory_order_relaxed);
	}
	if (write_running) {
		st.miss_write.fetch_add(1, std::memory_order_relaxed);
	}
	if (priority) {
		st.miss_priority.fetch_add(1, std::memory_order_relaxed);
	}
	return true;
}

void RenderContext::NoteUnmapBatch(uint64_t ranges, uint64_t skipped) {
	auto& st = g_unmap_stats;
	st.batches.fetch_add(1, std::memory_order_relaxed);
	st.batch_ranges.fetch_add(ranges, std::memory_order_relaxed);
	st.batch_skipped.fetch_add(skipped, std::memory_order_relaxed);
}

void RenderContext::ReportUnmapWait(double seconds, uint64_t frames) {
	auto&      st   = g_unmap_stats;
	const auto take = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
	const auto calls = take(st.calls);
	if (calls == 0 || seconds <= 0.0) {
		return;
	}
	std::array<uint64_t, static_cast<size_t>(UnmapWait::Reason::Count)> r {};
	for (size_t i = 0; i < r.size(); i++) {
		r[i] = take(st.reasons[i]);
	}
	using R          = UnmapWait::Reason;
	const auto at    = [&](R reason) { return r[static_cast<size_t>(reason)]; };
	const auto wait  = static_cast<double>(take(st.wait_ns)) / 1e6;
	std::printf("PERF unmapwait %.1fs: mode=%d frames=%" PRIu64 " calls=%" PRIu64 " wait=%.2fms(%.3fms/frame) full=%" PRIu64
	            " scoped=%" PRIu64 "(idle=%" PRIu64 " waited=%" PRIu64 " submitted=%" PRIu64 ") fallback texture=%" PRIu64
	            " heap=%" PRIu64 " import=%" PRIu64 " gpu=%" PRIu64 " priority=%" PRIu64 " untracked=%" PRIu64
	            " verify checked=%" PRIu64 " miss bytes=%" PRIu64 " state=%" PRIu64 " write=%" PRIu64 " priority=%" PRIu64
	            " batch passes=%" PRIu64 " ranges=%" PRIu64 " skipped=%" PRIu64 "\n",
	            seconds, UnmapWait::Mode(), frames, calls, wait, frames != 0 ? wait / static_cast<double>(frames) : 0.0,
	            take(st.full), at(R::Scoped), take(st.idle), take(st.waited), take(st.submitted), at(R::Texture),
	            at(R::ImageHeap), at(R::Import), at(R::GpuModified), at(R::Priority), at(R::Untracked), take(st.verified),
	            take(st.miss_bytes), take(st.miss_state), take(st.miss_write), take(st.miss_priority), take(st.batches),
	            take(st.batch_ranges), take(st.batch_skipped));
}

void RenderContext::MapMemory(uint64_t vaddr, uint64_t size) {
	std::lock_guard lock(m_mapped_ranges_mutex);
	m_mapped_ranges.Add(vaddr, size);
	m_buffer_cache.QueueBdaSync(vaddr, size);
}

void RenderContext::UnmapRangeOnGpuThread(uint64_t vaddr, uint64_t size) {
	// KYTY_REPROTECT_BATCH: batched protections and copies may cover this range; they read and
	// protect the old mapping, so they are applied before the range goes away. Guest commands
	// already flush first; this also covers a command run inline on a GPU thread.
	m_buffer_cache.FlushBatchedUploads();
	auto& st = g_unmap_stats;
	st.calls.fetch_add(1, std::memory_order_relaxed);
	// Check cache ownership on the GPU thread. Guest-memory callbacks can still
	// access a range with no cached data, so they must finish before it is unmapped.
	if (m_command_scheduler.Active() &&
	    (m_buffer_cache.IsRegionRegistered(vaddr, size) || m_texture_cache.IsRegionRegistered(vaddr, size) ||
	     m_command_scheduler.HasPendingPriorityOperations())) {
		const auto start = std::chrono::steady_clock::now();
		if (UnmapWait::Mode() == 0 || !WaitUnmapRange(vaddr, size)) {
			st.full.fetch_add(1, std::memory_order_relaxed);
			const auto tick = m_command_scheduler.CurrentTick();
			m_command_scheduler.Finish();
			m_command_scheduler.WaitPriorityOperations(tick);
		}
		st.wait_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
		                                               std::chrono::steady_clock::now() - start)
		                                               .count()),
		                     std::memory_order_relaxed);
	}
	m_buffer_cache.InvalidateMemory(vaddr, size);
	// KYTY_MEM_IMPORT: imported buffers name physical pages the guest may map elsewhere now.
	m_buffer_cache.DropImported(vaddr, size);
	m_texture_cache.UnmapMemory(vaddr, size);
	m_image_heap.UnmapMemory(vaddr, size);
	std::lock_guard lock(m_mapped_ranges_mutex);
	m_mapped_ranges.Subtract(vaddr, size);
}

void RenderContext::UnmapMemory(uint64_t vaddr, uint64_t size) {
	const std::pair<uint64_t, uint64_t> range {vaddr, size};
	UnmapMemoryBatch({&range, 1});
}

void RenderContext::UnmapMemoryBatch(std::span<const std::pair<uint64_t, uint64_t>> ranges) {
	if (ranges.empty()) {
		return;
	}
	if (CommandScheduler::InDeferredOperation()) {
		EXIT("unsupported memory unmap from an asynchronous GPU completion, "
		     "addr=0x%016" PRIx64 " size=0x%016" PRIx64 " ranges=%zu\n",
		     ranges.front().first, ranges.front().second, ranges.size());
	}
	const auto unmap = [this, ranges] {
		for (const auto& [vaddr, size]: ranges) {
			UnmapRangeOnGpuThread(vaddr, size);
		}
	};
	// Shutdown still owns the GPU while queued rendering drains, but its command lane no
	// longer accepts external work. Use the guest GPU's state for the teardown route.
	if (m_gpu == nullptr || m_gpu->IsStopping()) {
		unmap();
		return;
	}
	m_gpu->SendCommandSync(unmap);
}

void RenderContext::PrepareBda() {
	BufferCache::UploadBatch upload_batch(m_buffer_cache);
	[[maybe_unused]] static const bool logged = [] {
		Log::WriteToConsoleAndLog("GPU: using buffer device address (BDA) shader memory access.\n");
		return true;
	}();
	m_fault_process_pending = true;
	// A BDA shader can reach any mapped range, with or without a pending sync.
	m_any_range_tick.store(m_command_scheduler.CurrentTick(), std::memory_order_relaxed);
	// Most draws find nothing queued: skip the mapped-ranges lock for them.
	if (!m_buffer_cache.HasPendingBdaSync()) {
		return;
	}
	std::shared_lock lock(m_mapped_ranges_mutex);
	m_buffer_cache.SynchronizeBda(m_mapped_ranges);
}

void RenderContext::RunGarbageCollector() {
	m_pipeline_cache.NextFrame();
	if (m_fault_process_pending) {
		m_fault_process_pending = false;
		m_buffer_cache.ProcessFaultBuffer();
		// The scan's completion registers buffers over the faulted ranges.
		m_any_range_tick.store(m_command_scheduler.CurrentTick(), std::memory_order_relaxed);
	}
	m_image_heap.RunGarbageCollector();
	m_texture_cache.ProcessDownloadImages();
	m_texture_cache.RunGarbageCollector();
	m_buffer_cache.RunGarbageCollector();
	if (m_ray_tracing) {
		m_ray_tracing->RunGarbageCollector();
	}
}

void RenderContext::AddInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it != m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.push_back({eq, event_id});
}

void RenderContext::DeleteInterruptEq(LibKernel::EventQueue::KernelEqueue eq, int event_id) {
	Common::LockGuard lock(m_interrupt_mutex);

	auto it = std::find_if(
	    m_interrupt_eqs.begin(), m_interrupt_eqs.end(),
	    [eq, event_id](const auto& entry) { return entry.eq == eq && entry.event_id == event_id; });
	if (it == m_interrupt_eqs.end()) {
		return;
	}

	m_interrupt_eqs.erase(it);
}

void RenderContext::TriggerInterrupt(int event_id, uint32_t context_id) {
	std::vector<InterruptEqRegistration> registrations;
	{
		Common::LockGuard lock(m_interrupt_mutex);
		for (const auto& registration: m_interrupt_eqs) {
			if (registration.event_id == event_id) {
				registrations.push_back(registration);
			}
		}
	}

	const auto ident = static_cast<uintptr_t>(event_id);
	auto*      data  = reinterpret_cast<void*>((static_cast<uintptr_t>(context_id) << 16u) | ident);
	for (const auto& registration: registrations) {
		const auto result = LibKernel::EventQueue::KernelTriggerEvent(
		    registration.eq, ident, LibKernel::EventQueue::KERNEL_EVFILT_GRAPHICS, data);
		if (result == LibKernel::KERNEL_ERROR_EBADF || result == LibKernel::KERNEL_ERROR_ENOENT) {
			DeleteInterruptEq(registration.eq, registration.event_id);
			continue;
		}
		EXIT_NOT_IMPLEMENTED(result != OK);
	}
}

} // namespace Libs::Graphics
