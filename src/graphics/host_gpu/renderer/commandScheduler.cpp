#include "graphics/host_gpu/renderer/commandScheduler.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/guestMemory.h"
#include "common/onceValue.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/gpuMarkers.h"
#include "graphics/host_gpu/memTrackProf.h"
#include "graphics/host_gpu/renderer/cache/recorderHostCopy.h"
#include "graphics/host_gpu/renderer/cache/streamBuffer.h"
#include "graphics/host_gpu/renderer/cmdRecord.h"
#include "graphics/host_gpu/renderer/cpEngagePolicy.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "kernel/memory.h"
#if defined(KYTY_FEX_GUEST)
#include "fex/fexGuest.h"
#endif
#include "graphics/host_gpu/renderer/unmapWaitPolicy.h"
#include "graphics/host_gpu/renderer/uploadHeadCheck.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <type_traits>

namespace Libs::Graphics {

static thread_local CommandScheduler* g_deferred_callback_scheduler = nullptr;

// KYTY_FEX_FIXTURE_ALIAS_READ: P never waits on itself; refused with the counters first, also where KYTY_FINAL empties EXIT_IF.
static void ExitIfAliasReadPrioritySelfWait(const CommandScheduler* scheduler) {
	if (Common::GuestMemory::AliasReadFixture() && g_deferred_callback_scheduler == scheduler) {
		LibKernel::Memory::PrintAliasReadCounters();
		EXIT("ALIAS_READ refuse=priority_self_wait\n");
	}
}

namespace {

// KYTY_CP_RECORD_THREAD with KYTY_CP_RECORD_SUBMIT: the main queue submission, run by the recorder
// thread after the command buffer's recorded calls (CmdRecord::Call copies this record).
struct DeferredSubmit {
	GraphicContext*   graphics;
	std::array<vk::CommandBuffer, 2> buffers;
	uint32_t          buffer_count;
	SubmitInfo        submit;
	uint64_t          tick;

	static void Run(void* data) {
		auto& d = *static_cast<DeferredSubmit*>(data);
		vk::TimelineSemaphoreSubmitInfo timeline_info {};
		timeline_info.waitSemaphoreValueCount   = d.submit.num_wait_semaphores;
		timeline_info.pWaitSemaphoreValues      = d.submit.wait_ticks.data();
		timeline_info.signalSemaphoreValueCount = d.submit.num_signal_semaphores;
		timeline_info.pSignalSemaphoreValues    = d.submit.signal_ticks.data();

		vk::SubmitInfo submit_info {};
		submit_info.pNext                = &timeline_info;
		submit_info.waitSemaphoreCount   = d.submit.num_wait_semaphores;
		submit_info.pWaitSemaphores      = d.submit.wait_semaphores.data();
		submit_info.pWaitDstStageMask    = d.submit.wait_stages.data();
		submit_info.commandBufferCount   = d.buffer_count;
		submit_info.pCommandBuffers      = d.buffers.data();
		submit_info.signalSemaphoreCount = d.submit.num_signal_semaphores;
		submit_info.pSignalSemaphores    = d.submit.signal_semaphores.data();
		vk::Result result;
		{
			Common::LockGuard lock(d.graphics->queue_mutex);
			result = d.graphics->queue.submit(1, &submit_info, nullptr);
			++d.graphics->queue_work_serial;
		}
		if (result != vk::Result::eSuccess) {
			d.graphics->ReportDeviceLost(result, "vkQueueSubmit");
			EXIT("vkQueueSubmit failed: %s, tick=%" PRIu64 "\n", vk::to_string(result).c_str(),
			     d.tick);
		}
	}
};
static_assert(std::is_trivially_copyable_v<DeferredSubmit>);

} // namespace

CommandScheduler::CommandPool::CommandPool(GraphicContext& graphics, MasterSemaphore& master)
    : m_graphics(graphics), m_master(master) {
	EXIT_IF(graphics.queue_family == static_cast<uint32_t>(-1));
	vk::CommandPoolCreateInfo create {};
	create.queueFamilyIndex = graphics.queue_family;
	create.flags            = vk::CommandPoolCreateFlagBits::eTransient |
	                          vk::CommandPoolCreateFlagBits::eResetCommandBuffer;
	const auto result       = graphics.device.createCommandPool(&create, nullptr, &m_pool);
	EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess || m_pool == nullptr);
}

CommandScheduler::CommandPool::~CommandPool() {
	m_graphics.device.destroyCommandPool(m_pool, nullptr);
}

size_t CommandScheduler::CommandPool::Grow() {
	const auto first = m_ticks.size();
	m_ticks.resize(first + GrowStep);
	m_buffers.resize(first + GrowStep);

	vk::CommandBufferAllocateInfo allocate {};
	allocate.commandPool        = m_pool;
	allocate.level              = vk::CommandBufferLevel::ePrimary;
	allocate.commandBufferCount = static_cast<uint32_t>(GrowStep);
	EXIT_IF(m_graphics.device.allocateCommandBuffers(&allocate, m_buffers.data() + first) !=
	        vk::Result::eSuccess);
	return first;
}

vk::CommandBuffer CommandScheduler::CommandPool::Commit() {
	auto       gpu_tick = m_master.KnownGpuTick();
	const auto search   = [this, &gpu_tick](size_t begin, size_t end) -> std::optional<size_t> {
		for (size_t index = begin; index < end; ++index) {
			if (gpu_tick >= m_ticks[index]) {
				m_ticks[index] = m_master.CurrentTick();
				return index;
			}
		}
		return std::nullopt;
	};

	auto found = search(m_hint, m_ticks.size());
	if (!found) {
		m_master.Refresh();
		gpu_tick = m_master.KnownGpuTick();
		found    = search(m_hint, m_ticks.size());
	}
	if (!found) {
		found = search(0, m_hint);
	}
	if (!found) {
		found           = Grow();
		m_ticks[*found] = m_master.CurrentTick();
	}

	m_hint = (*found + 1) % m_ticks.size();
	return m_buffers[*found];
}

bool CommandScheduler::InDeferredOperation() noexcept {
	return g_deferred_callback_scheduler != nullptr;
}

CommandScheduler::CommandScheduler(RenderContext& context, GraphicContext& graphics)
    : m_master(graphics), m_context(context), m_graphics(graphics),
      m_command_pool(graphics, m_master), m_command(*this),
      m_priority_thread([this](std::stop_token stop) { PriorityOperationsThread(stop); }),
      m_release_waits_for_fence(graphics.release_waits_for_submission_fence) {}

CommandScheduler::~CommandScheduler() {
	Shutdown();
	RetireFences(UINT64_MAX);
	for (const auto fence: m_free_fences) {
		m_graphics.device.destroyFence(fence, nullptr);
	}
}

void CommandScheduler::Shutdown() {
	CancelGpuCodePreparation(LibKernel::Memory::GpuCodePreparation::CancelReason::SchedulerShutdown);
	if (m_record_main) {
		CmdRecord::DrainAll();
	}
	{
		std::unique_lock lock(m_operation_mutex);
		if (m_operation_state == OperationState::Closed) {
			return;
		}
		if (g_deferred_callback_scheduler == this) {
			EXIT_IF(m_operation_state == OperationState::Open);
			// A priority callback cannot join its own runner, while a normal callback can be
			// executing inside the shutdown owner's final PopPendingOperations. The owning
			// thread will finish shutdown after this callback returns.
			return;
		}
		if (m_operation_state == OperationState::Draining) {
			m_operation_available.wait(
			    lock, [this] { return m_operation_state == OperationState::Closed; });
			return;
		}
		SealReleasesLocked();
		m_operation_state = OperationState::Draining;
	}
	if (!m_command.IsInvalid()) {
		Submit();
	}
	m_master.Wait(CurrentTick() - 1);
	if (m_release_waits_for_fence) {
		RetireFences(UINT64_MAX);
	}
	PopPendingOperations();
    m_guest_roots.clear();
	DrainPriorityOperations();
	{
		std::lock_guard lock(m_operation_mutex);
		m_priority_thread.request_stop();
	}
	m_operation_available.notify_all();
	if (m_priority_thread.joinable()) {
		m_priority_thread.join();
	}
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(!m_pending_operations.empty() || !m_pending_releases.empty() ||
		        !m_unsealed_releases.empty() || !m_priority_operations.empty() ||
		        m_priority_active_tick != 0);
		m_operation_state = OperationState::Closed;
	}
	m_operation_available.notify_all();
}

bool CommandScheduler::RetireBootstrap() {
 if (!GuestGpu::IsGpuThread() || InDeferredOperation() || Active() || CurrentTick()!=1 || m_command.IsInvalid() || m_private_bootstrap_retired || GpuCodePreparing() || !m_guest_roots.empty() || m_pre_submit || m_external_wait_value) return false;
 {
  std::lock_guard lock(m_operation_mutex);
  if (m_operation_state!=OperationState::Open) return false;
 }
 if (!NoPrivateCallbacksGuest()) return false;
 // Called before the CP queue loop: this unbound command can contain constructor work only.
 const uint64_t tick=Submit();
 WaitRetired(tick); WaitPriorityOperations(tick); PopPendingOperations();
 if (tick!=1 || CurrentTick()!=2 || Active() || !m_command.IsInvalid() || !NoPrivateCallbacksGuest()) return false;
 {
  std::lock_guard lock(m_operation_mutex);
  if (m_operation_state!=OperationState::Open) return false;
 }
 m_private_bootstrap_retired=true;
 std::fputs("BOOTSTRAP_RETIRED tick=1\n",stderr);
 return true;
}

void CommandScheduler::Begin(HW::Context& registers, HW::UserConfig& user_config,
                             HW::Shader& shaders) {
	// KYTY_CP_PIPELINE: the GPU thread reads the command buffer state only once the back is idle.
	CpPipeline::Drain();
	{
		std::lock_guard lock(m_operation_mutex);
		EXIT_IF(m_operation_state != OperationState::Open);
	}
	m_command.Bind(registers, user_config, shaders);

	if (m_command.IsInvalid()) {
		BeginNext();
	}
}

void CommandScheduler::EndRendering() {
	// Fork: the CP pipeline's front thread waits for the back thread's recorded draws first.
	CpPipeline::Drain();
	m_command.EndRendering();
}

void CommandScheduler::Flush(std::source_location origin) {
	SubmitInfo submit;
	Flush(submit, origin);
}

void CommandScheduler::Flush(SubmitInfo& submit, std::source_location origin) {
	PerfStats::ScopedTimer back_timer(PerfStats::Counter::BackFlushNs, PerfStats::BackProfEnabled());
	if (PerfStats::BackProfEnabled()) PerfStats::Add(PerfStats::Counter::BackFlushCount, 1);
	CpPipeline::Drain();
	Submit(submit, origin);
	BeginNext();
}

void CommandScheduler::Finish(std::source_location origin) {
	CpPipeline::Drain();
	CheckActive();
	{
		std::lock_guard lock(m_operation_mutex);
		SealReleasesLocked();
	}
	if (!m_command.IsInvalid()) {
		Submit({}, origin);
	}
	m_master.Wait(CurrentTick() - 1);
	BeginNext();
	PopPendingOperations();
}

// Finish with a deadline, without popping: PopReady and callbacks may wait for fences and priority
// operations without bound, so the caller pops once its bounded waits passed. False begins nothing.
bool CommandScheduler::FinishUntil(std::chrono::steady_clock::time_point deadline, std::source_location origin) {
	CpPipeline::Drain();
	CheckActive();
	if (!m_command.IsInvalid()) {
		Submit({}, origin);
	}
	const auto tick = CurrentTick() - 1;
	if (!m_master.WaitUntil(tick, deadline)) {
		return false;
	}
	BeginNext();
	return true;
}

bool CommandScheduler::CheckRetiredLocalBuffer(const LibKernel::Memory::GpuCodePreparation* capture, std::queue<PendingOperation>* releases, bool draw_uploads) {
	const bool own_capture = capture && m_gpu_code_preparation.get() == capture &&
	                         capture->phase == LibKernel::Memory::GpuCodePreparation::Phase::Submit;
	if (!GuestGpu::IsGpuThread() || InDeferredOperation() || !Active() || !m_release_waits_for_fence ||
	    (!own_capture && (GpuCodePreparing() || GpuCodeConsumer())) || m_pre_submit || m_late_pre_submit ||
	    m_graphics.host_memory_import_enabled || m_external_wait_value > m_external_waited ||
	    !m_guest_roots.empty() || !CpPipeline::BackIdle()) return false;
	if (m_command.IsInvalid() || m_command.m_handle_used.load(std::memory_order_relaxed) != draw_uploads || m_command.m_rendering ||
	    m_command.m_upload_post_pending || m_command.m_draw_write_stages || (m_record_main && !CmdRecord::Idle())) return false;
	const auto previous = CurrentTick() - 1;
	if (previous == 0 || !m_master.IsFree(previous)) return false;
	std::unique_lock operations(m_operation_mutex, std::try_to_lock);
	if (!operations.owns_lock() || m_operation_state != OperationState::Open || !m_pending_operations.empty() ||
	    (!releases && !m_pending_releases.empty()) || !m_priority_operations.empty() || m_priority_active_tick != 0) return false;
	std::unique_lock fences(m_fence_mutex, std::try_to_lock);
	if (!fences.owns_lock() || m_retired_tick != previous || !m_submitted_fences.empty()) return false;
	if (releases) releases->swap(m_pending_releases);
	return true;
}

bool CommandScheduler::CheckRetiredSharedQueueLocked(const LibKernel::Memory::GpuCodePreparation* capture, std::queue<PendingOperation>* releases, bool draw_uploads) {
	return !m_graphics.queue_has_external_producer && !m_graphics.readback_queue &&
	       m_last_direct_queue_serial != 0 && m_last_direct_queue_serial == m_graphics.queue_work_serial &&
	       CheckRetiredLocalBuffer(capture, releases, draw_uploads);
}

bool CommandScheduler::TryReuseRetiredSharedQueue(Common::UniqueFunction<void> completion, uint64_t draw_upload_tick) {
	// The draw proved the buffer empty before recording only its target upload.
	if (draw_upload_tick && (draw_upload_tick != CurrentTick() || completion)) return false;
	if (!m_graphics.queue_mutex.TryLock()) return false;
	const auto unlock=[this](void*) { m_graphics.queue_mutex.Unlock(); };
	const std::unique_ptr<void,decltype(unlock)> queue_scope(this,unlock);
	if (!CheckRetiredSharedQueueLocked(nullptr, nullptr, draw_upload_tick != 0)) return false;
	if (!completion) return true;
	{
		std::unique_lock operations(m_operation_mutex, std::try_to_lock);
		// A producer could have added work since the retirement check. Keep its callback order.
		if (!operations.owns_lock() || m_operation_state != OperationState::Open || !m_pending_operations.empty() ||
		    !m_pending_releases.empty() || !m_priority_operations.empty() || m_priority_active_tick != 0) return false;
		m_priority_operations.push({std::move(completion), CurrentTick() - 1, false});
		m_priority_ranges.emplace_back(0, UINT64_MAX); // m_priority_ranges parallels m_priority_operations; the range is unknown here
	}
	m_operation_available.notify_one();
	return true;
}

bool CommandScheduler::TryDrainRetiredReleases() {
	std::queue<PendingOperation> releases;
	if (!m_graphics.queue_mutex.TryLock()) return false;
	const auto unlock=[this](void*) { m_graphics.queue_mutex.Unlock(); };
	std::unique_ptr<void,decltype(unlock)> queue_scope(this,unlock);
	// Only destruction callbacks are eligible. The empty buffer cannot reference their resources.
	if (!CheckRetiredSharedQueueLocked(nullptr, &releases)) return false;
	queue_scope.reset();
	while (!releases.empty()) {
		RunOperation(std::move(releases.front().callback));
		releases.pop();
	}
	return true;
}

void CommandScheduler::Wait(uint64_t tick, std::source_location origin) {
	CpPipeline::Drain();
	EXIT_IF(tick > CurrentTick());
	if (tick == CurrentTick()) {
		CheckActive();
		// A stream-buffer wrap can wait while a draw is being prepared through a reference to
		// Current(). The wrapper stays stable while its pooled Vulkan buffer is retired. Deferred
		// resources are released only at the next GPU operation boundary.
		const auto submitted_tick = Submit({}, origin);
		EXIT_IF(submitted_tick != tick);
		if (PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::SchedulerWaitSubmits, 1);
		m_master.Wait(tick);
		BeginNext();
	} else {
		m_master.Wait(tick);
	}
}

void CommandScheduler::WaitRetired(uint64_t tick, std::source_location origin) {
	m_master.Wait(tick);
	if (m_release_waits_for_fence) {
		const auto retired=RetireFences(tick);
		EXIT_IF(retired < tick);
	}
}

void CommandScheduler::PopPendingOperations() {
	if (GpuCodePreparing()) return;
	// The identity view keeps the previous Refresh cadence. Elsewhere PopReady refreshes only on a miss, as on main.
	if (Common::GuestMemory::guest_identity) m_master.Refresh();
	PopReady(m_pending_operations, UINT64_MAX);
	if (m_release_waits_for_fence) {
		const auto retired=RetireFences(0);
		PopReady(m_pending_releases, retired);
	}
    ReapGuestRoots();
}

void CommandScheduler::PopReady(std::queue<PendingOperation>& queue, uint64_t retired_tick) {
	for (;;) {
		PendingOperation operation;
		{
			std::lock_guard lock(m_operation_mutex);
			if (queue.empty() || !IsFree(queue.front().tick) ||
			    queue.front().tick > retired_tick) {
				return;
			}
			operation = std::move(queue.front());
			queue.pop();
		}
		WaitPriorityOperations(operation.tick);
		RunOperation(std::move(operation.callback));
	}
}

void CommandScheduler::StartOperation() {
	{
		std::lock_guard lock(m_operation_mutex);
		SealReleasesLocked();
	}
	if (UploadHeadEnabled()) {
		m_command.m_touches.StartOperation();
	}
	PopPendingOperations();
}

void CommandScheduler::DeferOperation(Common::UniqueFunction<void>&& operation) {
	QueueOperation(m_pending_operations, std::move(operation));
}

void CommandScheduler::DeferRelease(Common::UniqueFunction<void>&& operation) {
	CheckActive();
	EXIT_IF(!operation);
	{
		std::lock_guard lock(m_operation_mutex);
		if (m_operation_state == OperationState::Open) {
			m_unsealed_releases.push_back(std::move(operation));
			return;
		}
	}
	QueueOperation(m_release_waits_for_fence ? m_pending_releases : m_pending_operations, std::move(operation));
}

// The last tick anything was recorded in: the one being recorded, else the last submitted.
void CommandScheduler::SealReleasesLocked() {
	const auto tick  = m_command.IsInvalid() ? CurrentTick() - 1 : CurrentTick();
	auto&      queue = m_release_waits_for_fence ? m_pending_releases : m_pending_operations;
	for (auto& release: m_unsealed_releases) {
		queue.push({std::move(release), tick});
	}
	m_unsealed_releases.clear();
}

void CommandScheduler::DeferPriorityOperation(Common::UniqueFunction<void>&& operation, uint64_t begin, uint64_t end, bool after_submission_fence) {
	QueueOperation(m_priority_operations, std::move(operation), begin, end, after_submission_fence);
}

void CommandScheduler::QueueOperation(std::queue<PendingOperation>& queue, Common::UniqueFunction<void>&& operation, uint64_t begin, uint64_t end, bool after_submission_fence) {
	const bool priority = &queue == &m_priority_operations;
	CheckActive();
	EXIT_IF(!operation);
	std::unique_lock lock(m_operation_mutex);
	EXIT_IF(GpuCodePreparing());
	EXIT_IF(after_submission_fence && (!priority || !m_release_waits_for_fence || m_operation_state != OperationState::Open));
	if (m_operation_state == OperationState::Open) {
		queue.push({std::move(operation), CurrentTick(), after_submission_fence});
		if (priority) {
			m_priority_ranges.emplace_back(begin, end);
			m_priority_ranged += begin < end ? 1 : 0;
		}
		lock.unlock();
		if (priority) {
			// Threads in WaitPriorityOperations wait on it too.
			m_operation_available.notify_all();
		}
		return;
	}
	if (g_deferred_callback_scheduler != this) {
		m_operation_available.wait(lock,
		                           [this] { return m_operation_state == OperationState::Closed; });
	}
	lock.unlock();
	operation();
}

bool CommandScheduler::HasPendingPriorityOperations() {
	std::lock_guard lock(m_operation_mutex);
	return !m_priority_operations.empty() || m_priority_active_tick != 0;
}

bool CommandScheduler::HasPendingPriorityOperations(uint64_t vaddr, uint64_t size) {
	std::lock_guard lock(m_operation_mutex);
	if (m_priority_active_tick != 0 &&
	    UnmapWait::Overlaps(m_priority_active_range.first, m_priority_active_range.second, vaddr, size)) {
		return true;
	}
	// Most of the time only flips and interrupts are queued: no scan.
	return m_priority_ranged != 0 && std::ranges::any_of(m_priority_ranges, [&](const auto& range) {
		return UnmapWait::Overlaps(range.first, range.second, vaddr, size);
	});
}

void CommandScheduler::PriorityOperationsThread(std::stop_token stop) {
	MemTrackProf::SetThreadKind(MemTrackProf::ThreadKind::Deferred, "deferred");
#if defined(KYTY_FEX_GUEST)
	// guest_identity: this host thread writes guest memory (deferred GPU readbacks, labels) that guest threads poll.
	if (Common::GuestMemory::guest_identity) Loader::FexGuest::EnableHardwareTsoHostThread("priority_ops");
#endif
	while (!stop.stop_requested()) {
		PendingOperation operation;
		{
			std::unique_lock lock(m_operation_mutex);
			m_operation_available.wait(lock, [this, &stop] {
				return stop.stop_requested() || !m_priority_operations.empty();
			});
			if (stop.stop_requested()) {
				return;
			}
			operation = std::move(m_priority_operations.front());
			m_priority_operations.pop();
			m_priority_active_tick  = operation.tick;
			m_priority_active_range = m_priority_ranges.front();
			m_priority_ranges.pop_front();
			m_priority_ranged -= m_priority_active_range.first < m_priority_active_range.second ? 1 : 0;
		}
		m_master.Wait(operation.tick);
		if (!stop.stop_requested()) {
			if (operation.after_submission_fence) {
				// The timeline may signal before Submit registers its fence under the queue lock.
				{ Common::LockGuard submitted(m_graphics.queue_mutex); }
				// Do not hold the fence mutex while waiting alongside bounded CP waits.
				EXIT_IF(!WaitFencesUntil(operation.tick, std::chrono::steady_clock::time_point::max()));
			}
			RunOperation(std::move(operation.callback));
		}
		{
			std::lock_guard lock(m_operation_mutex);
			m_priority_active_tick = 0;
		}
		m_operation_available.notify_all();
	}
}

void CommandScheduler::DrainPriorityOperations() {
	ExitIfAliasReadPrioritySelfWait(this);
	EXIT_IF(g_deferred_callback_scheduler == this);
	std::unique_lock lock(m_operation_mutex);
	m_operation_available.wait(
	    lock, [this] { return m_priority_operations.empty() && m_priority_active_tick == 0; });
}

void CommandScheduler::WaitPriorityOperations(uint64_t tick) {
	ExitIfAliasReadPrioritySelfWait(this);
	EXIT_IF(g_deferred_callback_scheduler == this);
	std::unique_lock lock(m_operation_mutex);
	m_operation_available.wait(lock, [this, tick] {
		const bool active_before_or_at =
		    m_priority_active_tick != 0 && m_priority_active_tick <= tick;
		const bool queued_before_or_at =
		    !m_priority_operations.empty() && m_priority_operations.front().tick <= tick;
		return !active_before_or_at && !queued_before_or_at;
	});
}

bool CommandScheduler::PriorityOperationsPending(uint64_t tick) {
	std::lock_guard lock(m_operation_mutex);
	return (m_priority_active_tick != 0 && m_priority_active_tick <= tick) ||
	       (!m_priority_operations.empty() && m_priority_operations.front().tick <= tick);
}

bool CommandScheduler::WaitPriorityOperationsUntil(uint64_t tick, std::chrono::steady_clock::time_point deadline) {
	ExitIfAliasReadPrioritySelfWait(this);
	EXIT_IF(g_deferred_callback_scheduler == this);
	std::unique_lock lock(m_operation_mutex);
	return m_operation_available.wait_until(lock, deadline, [this, tick] {
		const bool active_before_or_at = m_priority_active_tick != 0 && m_priority_active_tick <= tick;
		const bool queued_before_or_at =
		    !m_priority_operations.empty() && m_priority_operations.front().tick <= tick;
		return !active_before_or_at && !queued_before_or_at;
	});
}

bool CommandScheduler::WaitFencesUntil(uint64_t tick, std::chrono::steady_clock::time_point deadline) {
	for (;;) {
		{
			std::lock_guard lock(m_fence_mutex);
			const auto pending = std::find_if(m_submitted_fences.begin(), m_submitted_fences.end(), [&](const auto& submitted) {
				if (submitted.tick > tick) return false;
				const auto result = m_graphics.device.getFenceStatus(submitted.fence);
				if (result != vk::Result::eSuccess && result != vk::Result::eNotReady) {
					m_graphics.ReportDeviceLost(result, "vkGetFenceStatus");
					EXIT("vkGetFenceStatus failed: %s, tick=%" PRIu64 "\n", vk::to_string(result).c_str(), submitted.tick);
				}
				return result == vk::Result::eNotReady;
			});
			if (pending == m_submitted_fences.end()) return true;
		}
		if (std::chrono::steady_clock::now() >= deadline) return false;
		std::this_thread::sleep_for(std::chrono::microseconds(100));
	}
}

void CommandScheduler::RunOperation(Common::UniqueFunction<void>&& operation) {
	auto* previous                = g_deferred_callback_scheduler;
	g_deferred_callback_scheduler = this;
	operation();
	g_deferred_callback_scheduler = previous;
}

// Record completion in submission order before resetting or recycling each fence.
uint64_t CommandScheduler::RetireFences(uint64_t wait_tick) {
	std::lock_guard lock(m_fence_mutex);
	while (!m_submitted_fences.empty()) {
		auto&      front = m_submitted_fences.front();
		const auto result =
		    front.tick <= wait_tick
		        ? m_graphics.device.waitForFences(1, &front.fence, VK_TRUE, UINT64_MAX)
		        : m_graphics.device.getFenceStatus(front.fence);
		if (result == vk::Result::eNotReady) {
			break;
		}
		m_graphics.ReportDeviceLost(result, "vkWaitForFences");
		EXIT_NOT_IMPLEMENTED(result != vk::Result::eSuccess);
		m_retired_tick = front.tick;
		EXIT_NOT_IMPLEMENTED(m_graphics.device.resetFences(1, &front.fence) != vk::Result::eSuccess);
		m_free_fences.push_back(front.fence);
		m_submitted_fences.pop_front();
	}
	return m_retired_tick;
}

vk::Fence CommandScheduler::AcquireFence() {
	RetireFences(0);
	std::lock_guard lock(m_fence_mutex);
	if (!m_free_fences.empty()) {
		const auto fence = m_free_fences.back();
		m_free_fences.pop_back();
		return fence;
	}
	vk::FenceCreateInfo create {};
	vk::Fence           fence = nullptr;
	EXIT_NOT_IMPLEMENTED(m_graphics.device.createFence(&create, nullptr, &fence) != vk::Result::eSuccess);
	return fence;
}

bool CommandScheduler::IsFree(uint64_t tick) {
	if (m_master.IsFree(tick)) {
		return true;
	}
	m_master.Refresh();
	return m_master.IsFree(tick);
}

void CommandScheduler::CheckActive() const {
	EXIT_IF(!Active());
}

CommandBuffer& CommandScheduler::Current() {
	EXIT_IF(m_command.IsInvalid());
	return m_command;
}

// KYTY_CP_RECORD_MIN_FRAME_MS=M (default 19, 0 = always): the recorder thread takes a command buffer only
// while presented frames are at least M ms apart on average (PerfStats::RecentFrameUs). At the display
// rate the GPU thread has time to spare and the hand-off only delays the submission.
static uint64_t RecordMinFrameUs() {
	static std::atomic<int64_t> value_once {Common::OnceUnset};
	const auto value = static_cast<uint64_t>(Common::Once(value_once, [] {
		const char* env = std::getenv("KYTY_CP_RECORD_MIN_FRAME_MS");
		return env != nullptr ? std::strtoull(env, nullptr, 10) * 1000ull : CpPipeline::SlowFrameUs;
	}));
	return value;
}

CommandBuffer& CommandScheduler::BeginCommand() {
	EXIT_IF(!m_command.IsInvalid());
	m_command.m_buffer = m_command_pool.Commit();
	if (m_record_main) {
		const bool capture = PerfStats::RecentFrameUs() >= RecordMinFrameUs();
		if (m_capturing && !capture) {
			// The previous buffer's deferred submission reaches the queue before any direct one.
			CmdRecord::DrainAll();
		}
		m_capturing = capture;
		// Before Begin: with KYTY_CP_RECORD_SUBMIT the recorder thread also begins the buffer.
		CmdRecord::SetTarget(capture ? m_command.m_buffer : vk::CommandBuffer {});
		// Not for the presenter's scheduler, which begins its command buffers on another thread.
		if (UploadHeadMode() == 2) {
			UploadHead::Check::Begin(m_command.m_buffer);
		}
	}
	m_command.Begin();
	GpuMarkers::SetCommandBuffer(m_record_main ? GpuMarkers::Stream::Render : GpuMarkers::Stream::Present,
	                             m_command.m_buffer, CurrentTick());
	m_dynamic_state.Invalidate();
	m_work_at_begin = PerfStats::t_work_recorded.load(std::memory_order_relaxed);
	return m_command;
}

// KYTY_IDLE_SUBMIT=N (default 8, 0 = off): at least N draws/dispatches recorded.
static uint64_t IdleSubmitMinWork() {
	static std::atomic<int64_t> value_once {Common::OnceUnset};
	const auto value = static_cast<uint64_t>(Common::Once(value_once, [] {
		const char* env = std::getenv("KYTY_IDLE_SUBMIT");
		return env != nullptr ? std::strtoull(env, nullptr, 10) : 8ull;
	}));
	return value;
}

bool CommandScheduler::IdleSubmitEnabled() {
	return IdleSubmitMinWork() != 0;
}

// KYTY_IDLE_SUBMIT_PASS=0: never end an open rendering pass for an idle submission (default 1).
static bool IdleSubmitSplitsPasses() {
	static const bool value = [] {
		const char* env = std::getenv("KYTY_IDLE_SUBMIT_PASS");
		return env == nullptr || env[0] != '0';
	}();
	return value;
}

// KYTY_IDLE_SUBMIT_MIN_FRAME_MS=M (default 19, 0 = always): only while presented frames are at least M ms apart
// on average: a slow game is usually held back by the command processor, while a game at the display
// rate is held back by the GPU or the display, where splitting its passes only adds GPU work.
static uint64_t IdleSubmitMinFrameUs() {
	static std::atomic<int64_t> value_once {Common::OnceUnset};
	const auto value = static_cast<uint64_t>(Common::Once(value_once, [] {
		const char* env = std::getenv("KYTY_IDLE_SUBMIT_MIN_FRAME_MS");
		return env != nullptr ? std::strtoull(env, nullptr, 10) * 1000ull : CpPipeline::SlowFrameUs;
	}));
	return value;
}

bool CommandScheduler::IdleSubmitDue() {
	const auto work = PerfStats::t_work_recorded.load(std::memory_order_relaxed);
	if (m_command.IsInvalid() || work - m_work_at_begin < IdleSubmitMinWork()) {
		return false;
	}
	if (!IdleSubmitSplitsPasses() && m_command.Rendering()) {
		return false;
	}
	if (PerfStats::RecentFrameUs() < IdleSubmitMinFrameUs()) {
		return false;
	}
	// The work hint also counts preparation attempts and fills that finished on the CPU.
	if (Common::GuestMemory::base && HasRetiredEmptyLocalBuffer()) {
		m_work_at_begin = work;
		if (PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::IdleRetirementReuses, 1);
		return false;
	}
	const auto submitted = CurrentTick() - 1;
	if (m_master.KnownGpuTick() >= submitted) {
		return true;
	}
	// At most one semaphore query per 50 us (other waits refresh the known tick too).
	const auto now = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                           std::chrono::steady_clock::now().time_since_epoch())
	                                           .count());
	if (now - m_idle_refresh_ns < 50'000ull) {
		return false;
	}
	m_idle_refresh_ns = now;
	m_master.Refresh();
	return m_master.KnownGpuTick() >= submitted;
}

vk::CommandBuffer CommandScheduler::RecordUploadHead() {
	if (m_head_pool == nullptr) {
		m_head_pool = std::make_unique<CommandPool>(m_graphics, m_master);
	}
	const auto                 buffer = m_head_pool->Commit(); // of the tick being submitted
	vk::CommandBufferBeginInfo begin {};
	begin.flags      = vk::CommandBufferUsageFlagBits::eOneTimeSubmit;
	const auto begun = buffer.begin(&begin);
	EXIT_NOT_IMPLEMENTED(begun != vk::Result::eSuccess);
	m_command.RecordHeadUploads(buffer);
	const auto ended = buffer.end();
	EXIT_NOT_IMPLEMENTED(ended != vk::Result::eSuccess);
	PerfStats::Add(PerfStats::Counter::UploadHeadSubmits, 1);
	return buffer;
}

uint64_t CommandScheduler::Submit(SubmitInfo submit, std::source_location origin) {
	EXIT_IF(GpuCodePreparing() && !m_gpu_code_flush);
	CpSplitProf::NoteSubmitOrWait();
	// KYTY_CP_PIPELINE: the GPU thread reads the command buffer state only once the back is idle.
	CpPipeline::Drain();
	EXIT_IF(m_command.IsInvalid());
	const bool locally_retired_empty = PerfStats::BindProfEnabled() && HasRetiredEmptyLocalBuffer();
	if (m_pre_submit != nullptr) [[unlikely]] {
		m_pre_submit(m_pre_submit_context);
	}
	if (m_late_pre_submit != nullptr) [[unlikely]] {
		m_late_pre_submit(m_late_pre_submit_context);
	}

	if (m_external_wait_value > m_external_waited) {
		if (submit.num_wait_semaphores < SubmitInfo::MaxSemaphores) {
			submit.AddWait(m_external_wait, m_external_wait_value);
		} else {
			vk::SemaphoreWaitInfo wait {};
			wait.semaphoreCount = 1;
			wait.pSemaphores    = &m_external_wait;
			wait.pValues        = &m_external_wait_value;
			RequireVulkanSuccess(m_graphics.device.waitSemaphores(&wait, UINT64_MAX), "external vkWaitSemaphores");
		}
		m_external_waited = m_external_wait_value;
	}
	if (m_graphics.host_memory_import_enabled) {
		// KYTY_MEM_IMPORT: buffers are guest memory; their GPU writes become visible to the host
		// by the time the tick is signalled (guest readers wait for the tick, see BufferCache).
		m_command.EndRendering();
		vk::MemoryBarrier2 host {};
		host.srcStageMask  = vk::PipelineStageFlagBits2::eAllCommands;
		host.srcAccessMask = vk::AccessFlagBits2::eMemoryWrite;
		host.dstStageMask  = vk::PipelineStageFlagBits2::eHost;
		host.dstAccessMask = vk::AccessFlagBits2::eHostRead | vk::AccessFlagBits2::eHostWrite;
		vk::DependencyInfo dependency {};
		dependency.memoryBarrierCount = 1;
		dependency.pMemoryBarriers    = &host;
		m_command.Handle().pipelineBarrier2(dependency);
	}
	m_command.End();
	if (m_record_main) {
		CmdRecord::SetTarget(nullptr);
	}
	std::array<vk::CommandBuffer, 2> buffers {m_command.m_buffer};
	uint32_t                         buffer_count = 1;
	if (!m_command.m_head_copies.empty()) {
		buffers      = {RecordUploadHead(), m_command.m_buffer};
		buffer_count = 2;
	}
	auto& graphics = m_graphics;
	EXIT_IF(graphics.queue == nullptr);

	vk::Result result;
	uint64_t   tick;
	// Hosts whose releases wait for a submission fence submit directly (the fence belongs to the
	// submission the GPU thread retires).
	const auto fence = m_gpu_code_flush ? m_gpu_code_fence : m_release_waits_for_fence ? AcquireFence() : vk::Fence{};
	if (m_capturing && !m_release_waits_for_fence && CmdRecord::DefersSubmit()) {
		tick = m_master.NextTick();
		submit.AddSignal(m_master.Handle(), tick);
		DeferredSubmit deferred {};
		deferred.graphics = &graphics;
		deferred.buffers  = buffers;
		deferred.buffer_count = buffer_count;
		deferred.submit   = submit;
		deferred.tick     = tick;
		CmdRecord::Call(&DeferredSubmit::Run, &deferred, sizeof(deferred));
		result = vk::Result::eSuccess;
	} else {
		CmdRecord::Drain(); // End may be queued; wait before taking the queue lock.
		if (!m_gpu_code_flush) graphics.queue_mutex.Lock();
		const auto unlock_queue=[&](void*) { if (!m_gpu_code_flush) graphics.queue_mutex.Unlock(); };
		std::unique_ptr<void,decltype(unlock_queue)> queue_scope(&graphics,unlock_queue);
		tick = m_master.NextTick();
		submit.AddSignal(m_master.Handle(), tick);

		vk::TimelineSemaphoreSubmitInfo timeline_info {};
		timeline_info.waitSemaphoreValueCount   = submit.num_wait_semaphores;
		timeline_info.pWaitSemaphoreValues      = submit.wait_ticks.data();
		timeline_info.signalSemaphoreValueCount = submit.num_signal_semaphores;
		timeline_info.pSignalSemaphoreValues    = submit.signal_ticks.data();

		vk::SubmitInfo submit_info {};
		submit_info.pNext                = &timeline_info;
		submit_info.waitSemaphoreCount   = submit.num_wait_semaphores;
		submit_info.pWaitSemaphores      = submit.wait_semaphores.data();
		submit_info.pWaitDstStageMask    = submit.wait_stages.data();
		submit_info.commandBufferCount   = buffer_count;
		submit_info.pCommandBuffers      = buffers.data();
		submit_info.signalSemaphoreCount = submit.num_signal_semaphores;
		submit_info.pSignalSemaphores    = submit.signal_semaphores.data();

		{
			result = graphics.queue.submit(1, &submit_info, fence);
		}
		m_last_direct_queue_serial = ++graphics.queue_work_serial;
		if (fence != nullptr && result == vk::Result::eSuccess) {
			if (m_gpu_code_flush) m_submitted_fences.push_back({tick,fence});
			else { std::lock_guard fences(m_fence_mutex); m_submitted_fences.push_back({tick,fence}); }
		}
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::QueueSubmits);
	PerfStats::Add(PerfStats::Counter::Submits, 1);
	PerfStats::NoteSubmitOrigin(origin, locally_retired_empty);
	if (m_gpu_code_flush && PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::GuestCodeCaptureSubmits, 1);

	if (result != vk::Result::eSuccess) {
		graphics.ReportDeviceLost(result, "vkQueueSubmit");
		// Submits run in order: the work that lost the device can be older than this tick. Refresh
		// would exit on a lost device, so report the last tick already confirmed.
		EXIT("vkQueueSubmit failed: %s, tick=%" PRIu64 ", last completed tick=%" PRIu64 "\n",
		     vk::to_string(result).c_str(), tick, m_master.KnownGpuTick());
	}

	m_command.m_buffer = nullptr;
	return tick;
}

void CommandScheduler::BeginNext(std::source_location origin) {
	CheckActive();
	BeginCommand();
}

#include "graphics/host_gpu/renderer/gpuCodePreparation.inc.h"

} // namespace Libs::Graphics
