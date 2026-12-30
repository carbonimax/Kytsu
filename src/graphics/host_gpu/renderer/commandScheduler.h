#ifndef EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_
#define EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_

#include "common/common.h"
#include "kernel/memory.h"
#include "common/uniqueFunction.h"
#include "graphics/host_gpu/renderer/dynamicState.h"
#include "graphics/host_gpu/renderer/masterSemaphore.h"
#include "graphics/host_gpu/renderer/render.h"

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <queue>
#include <source_location>
#include <thread>
#include <vector>

namespace Libs::Graphics {

class Buffer;

class CommandScheduler {
public:
	CommandScheduler(RenderContext& context, GraphicContext& graphics);
	~CommandScheduler();
	KYTY_CLASS_NO_COPY(CommandScheduler);

	void           Begin(HW::Context& registers, HW::UserConfig& user_config, HW::Shader& shaders);
	void           EndRendering();
	void           Flush(std::source_location origin = std::source_location::current());
	void           Flush(SubmitInfo& submit, std::source_location origin = std::source_location::current());
	void           Finish(std::source_location origin = std::source_location::current());
	[[nodiscard]] bool FinishUntil(std::chrono::steady_clock::time_point deadline, std::source_location origin = std::source_location::current());
	CommandBuffer& BeginCommand();
	uint64_t       Submit(SubmitInfo submit = {}, std::source_location origin = std::source_location::current());
	// Called at the start of every submission (GPU thread), while set: work recorded earlier
	// may read host memory that is filled late (KYTY_PROTECT_COALESCE deferred uploads).
	void SetPreSubmit(void (*callback)(void*), void* context) noexcept {
		m_pre_submit         = callback;
		m_pre_submit_context = context;
	}
	// Called after the pre-submit callback, while set (KYTY_EAGER_READBACK downloads; GPU thread).
	void SetLatePreSubmit(void (*callback)(void*), void* context) noexcept {
		m_late_pre_submit         = callback;
		m_late_pre_submit_context = context;
	}
	// The next submission waits for `value` of `semaphore` (readback-queue copies that read
	// buffers later commands may overwrite).
	void WaitBeforeNextSubmit(vk::Semaphore semaphore, uint64_t value) noexcept {
		m_external_wait       = semaphore;
		m_external_wait_value = std::max(m_external_wait_value, value);
	}
	// Deferred callbacks can observe an externally owned drain, but cannot initiate shutdown:
	// the priority runner cannot join itself.
	void                      Shutdown();
	void                      Wait(uint64_t tick, std::source_location origin = std::source_location::current());
	// Waits for submitted work through tick, including Metal completion on MoltenVK.
	void                      WaitRetired(uint64_t tick, std::source_location origin = std::source_location::current());
	void                      PopPendingOperations();
	// Start of a draw, dispatch or PSSR packet: stamps the held releases with the tick being
	// recorded, then pops. Everything the previous operation took is recorded by then.
	void                      StartOperation();
	void                      DrainPriorityOperations();
	void                      WaitPriorityOperations(uint64_t tick);
	// True while WaitPriorityOperations(tick) would block.
	[[nodiscard]] bool        PriorityOperationsPending(uint64_t tick);
	// WaitPriorityOperations with a deadline; false when it expires first.
	[[nodiscard]] bool        WaitPriorityOperationsUntil(uint64_t tick, std::chrono::steady_clock::time_point deadline);
	// True once every fence submitted at or before `tick` is signaled, polling until the deadline.
	[[nodiscard]] bool        WaitFencesUntil(uint64_t tick, std::chrono::steady_clock::time_point deadline);
	// Guest-memory completions use the priority queue; normal callbacks maintain GPU resources.
	void                      DeferOperation(Common::UniqueFunction<void>&& operation);
	// Held until the next StartOperation (or Finish/Shutdown) stamps it: a handle taken before a
	// command-buffer restart may still be recorded into the restarted buffer.
	void                      DeferRelease(Common::UniqueFunction<void>&& operation);
	// [begin, end): the guest memory the operation may read or write (KYTY_UNMAP_RANGE_WAIT); the
	// default is all of it, an empty range none.
	void                      DeferPriorityOperation(Common::UniqueFunction<void>&& operation, uint64_t begin = 0, uint64_t end = UINT64_MAX, bool after_submission_fence = false);
	[[nodiscard]] bool        HasPendingPriorityOperations();
	// A queued or running priority operation may touch [vaddr, vaddr + size).
	[[nodiscard]] bool        HasPendingPriorityOperations(uint64_t vaddr, uint64_t size);
	[[nodiscard]] static bool InDeferredOperation() noexcept;
	[[nodiscard]] LibKernel::Memory::DirectCpuStatus PrepareGpuCodeCapture(const std::shared_ptr<LibKernel::Memory::GpuCodePreparation>& preparation);
	[[nodiscard]] bool GpuCodePreparing() const noexcept;
	[[nodiscard]] const void* GpuCodeConsumer() const noexcept {
		return m_gpu_code_preparation && m_gpu_code_preparation->RetainsConsumer() ? m_gpu_code_preparation->consumer : nullptr;
	}
	[[nodiscard]] bool OwnsGpuCodeCapture();
	// Returns what GpuCodePreparation::CancelForCommand returns: always false.
	bool CancelGpuCodePreparation(LibKernel::Memory::GpuCodePreparation::CancelReason reason,const void* packet_consumer=nullptr) noexcept;
    void RetainGuestRootGuest(std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> root);
    void ReapGuestRoots();
	[[nodiscard]] bool GuestRootsEmpty() const noexcept { return m_guest_roots.empty(); } // GPU thread, after a reap
	// GPU thread: the retained PM4 roots after a fence poll that waits for nothing and runs no
	// callback: how many, how many on a retired tick (ReapGuestRoots then releases them), whether the newest is on the open tick.
	struct GuestRootsState {
		size_t count   = 0;
		size_t retired = 0;
		bool   open    = false;
	};
	[[nodiscard]] GuestRootsState PollGuestRoots();
	// Waits for the newest retained root's tick, then reaps: true when no root is left. Never waits for the open tick, nor while a
	// GPU code capture is open (false).
	[[nodiscard]] bool RetireGuestRoots();
	[[nodiscard]] bool NoPrivateCallbacksGuest(bool try_only=false);
	// Queued operations, releases, priority operations, and the running priority tick (0: none).
	[[nodiscard]] std::array<uint64_t,4> PendingCallbacks();
	// GPU writes to guest bytes that no read watch covers, by class: NoteUnwatchedGpuWrite notes one,
	// UnwatchedGpuWriteInFlight ties the noted classes to the open tick and returns the first one not retired, or Count. Nothing
	// calls either in this build.
	enum class UnwatchedWrite : uint32_t { Undownloadable, Metadata, Unregistered, WatchLost, Imported, Count };
	void NoteUnwatchedGpuWrite(UnwatchedWrite write) noexcept { m_unwatched_gpu_write.fetch_or(1u << uint32_t(write), std::memory_order_release); }
	[[nodiscard]] UnwatchedWrite UnwatchedGpuWriteInFlight() {
		const uint32_t noted = m_unwatched_gpu_write.exchange(0, std::memory_order_acq_rel);
		for (uint32_t i = 0; i < uint32_t(UnwatchedWrite::Count); i++) {
			if ((noted & (1u << i)) != 0) m_unwatched_gpu_write_tick[i] = CurrentTick();
		}
		for (uint32_t i = 0; i < uint32_t(UnwatchedWrite::Count); i++) {
			if (m_unwatched_gpu_write_tick[i] != 0 && !IsFree(m_unwatched_gpu_write_tick[i])) return UnwatchedWrite(i);
		}
		return UnwatchedWrite::Count;
	}
	// Read only: a submission hook or wait the next submission would run. No caller in this build.
	[[nodiscard]] bool SubmitHooksPending() const noexcept;
	// Local scheduler state only. Callers retain any fence required for resource release.
	[[nodiscard]] bool HasRetiredEmptyLocalBuffer() { return CheckRetiredLocalBuffer(nullptr); }
	// If supplied, enqueue completion on the proven retired tick with the priority worker.
	// A draw upload tick requires the caller's empty-buffer proof before the target acquisition.
	[[nodiscard]] bool TryReuseRetiredSharedQueue(Common::UniqueFunction<void> completion = {}, uint64_t draw_upload_tick = 0);
	[[nodiscard]] bool TryDrainRetiredReleases();
 // Only CP startup may turn the constructor command into this exact retired bootstrap state.
 [[nodiscard]] bool RetireBootstrap();
	[[nodiscard]] bool CommandOpen() const noexcept { return !m_command.IsInvalid(); } // Flush as Finish would submit
	[[nodiscard]] bool PristinePrivateMemory() const noexcept { return (CurrentTick()==1 || (m_private_bootstrap_retired && !Active() && CurrentTick()==2)) && m_command.IsInvalid(); }

	[[nodiscard]] bool Active() const noexcept { return m_command.m_registers != nullptr; }
	// The render context's scheduler: its command buffers are the ones KYTY_CP_RECORD_THREAD
	// records on the recorder thread (see cmdRecord.h).
	void MarkMainRecorder() noexcept { m_record_main = true; }
	// The current command buffer is recorded on the recorder thread (CmdRecord::Call reaches it).
	[[nodiscard]] bool Capturing() const noexcept { return m_capturing; }
	// KYTY_IDLE_SUBMIT=N (default 8, 0 = off; GPU thread, command processor between packets): true when
	// the command buffer being recorded holds at least N draws or dispatches and the GPU completed
	// everything submitted before it. The caller then submits it (earlier submission only: same
	// commands, same order, same interrupts and labels), so an idle GPU starts on recorded work.
	// KYTY_IDLE_SUBMIT_PASS=0: not while a rendering pass is open (the submission would end it).
	[[nodiscard]] static bool IdleSubmitEnabled();
	[[nodiscard]] bool        IdleSubmitDue();
	void                           CheckActive() const;
	CommandBuffer&                 Current();
	// KYTY_CP_PIPELINE front: the same buffer without the validity check (the back may be switching it).
	CommandBuffer& CurrentUnchecked() noexcept { return m_command; }
	[[nodiscard]] uint64_t         CurrentTick() const noexcept { return m_master.CurrentTick(); }
	[[nodiscard]] bool             IsFree(uint64_t tick);
	[[nodiscard]] MasterSemaphore& GetMasterSemaphore() noexcept { return m_master; }
	[[nodiscard]] DynamicState&    GetDynamicState() noexcept { return m_dynamic_state; }
	[[nodiscard]] RenderContext&   Context() const noexcept { return m_context; }
	[[nodiscard]] GraphicContext&  Graphics() const noexcept { return m_graphics; }

private:
	class CommandPool {
	public:
		CommandPool(GraphicContext& graphics, MasterSemaphore& master);
		~CommandPool();
		KYTY_CLASS_NO_COPY(CommandPool);

		vk::CommandBuffer Commit();

	private:
		static constexpr size_t GrowStep = 4;

		size_t Grow();

		GraphicContext&                m_graphics;
		MasterSemaphore&               m_master;
		vk::CommandPool                m_pool = nullptr;
		std::vector<vk::CommandBuffer> m_buffers;
		std::vector<uint64_t>          m_ticks;
		size_t                         m_hint = 0;
	};

	enum class OperationState { Open, Draining, Closed };

	struct PendingOperation {
		Common::UniqueFunction<void> callback;
		uint64_t                     tick = 0;
		bool                         after_submission_fence = false;
	};

	struct SubmittedFence {
		uint64_t  tick = 0;
		vk::Fence fence = nullptr;
	};

	[[nodiscard]] bool CheckRetiredLocalBuffer(const LibKernel::Memory::GpuCodePreparation* capture, std::queue<PendingOperation>* releases = nullptr, bool draw_uploads = false);
	// Requires the shared Vulkan queue lock.
	[[nodiscard]] bool CheckRetiredSharedQueueLocked(const LibKernel::Memory::GpuCodePreparation* capture, std::queue<PendingOperation>* releases = nullptr, bool draw_uploads = false);
	void BeginNext(std::source_location origin = std::source_location::current());
	// KYTY_UPLOAD_HEAD: the command buffer that runs before the current one in its submission.
	[[nodiscard]] vk::CommandBuffer RecordUploadHead();
	void PriorityOperationsThread(std::stop_token stop);
	void QueueOperation(std::queue<PendingOperation>& queue, Common::UniqueFunction<void>&& operation, uint64_t begin = 0, uint64_t end = UINT64_MAX, bool after_submission_fence = false);
	void PopReady(std::queue<PendingOperation>& queue, uint64_t retired_tick);
	void SealReleasesLocked();
	vk::Fence AcquireFence();
	uint64_t RetireFences(uint64_t wait_tick);
	void RunOperation(Common::UniqueFunction<void>&& operation);

    std::vector<std::pair<uint64_t,std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease>>> m_guest_roots;
	std::shared_ptr<LibKernel::Memory::GpuCodePreparation> m_gpu_code_preparation;
	bool m_gpu_code_flush=false;
 bool m_private_bootstrap_retired=false;
	vk::Fence m_gpu_code_fence=nullptr;
	MasterSemaphore              m_master;
	RenderContext&               m_context;
	GraphicContext&              m_graphics;
	CommandPool                  m_command_pool;
	// Its own pool: the recorder thread may be recording into a buffer of the other one.
	std::unique_ptr<CommandPool> m_head_pool;
	CommandBuffer                m_command;
	DynamicState                 m_dynamic_state;
	std::queue<PendingOperation> m_pending_operations;
	std::queue<PendingOperation> m_pending_releases;
	std::vector<Common::UniqueFunction<void>> m_unsealed_releases; // DeferRelease, not stamped yet
	std::queue<PendingOperation> m_priority_operations;
	std::mutex                   m_operation_mutex;
	std::condition_variable      m_operation_available;
	std::jthread                 m_priority_thread;
	uint64_t                     m_priority_active_tick = 0; // 0 while none runs
	// Guest ranges of m_priority_operations (same order) and of the running one.
	std::deque<std::pair<uint64_t, uint64_t>> m_priority_ranges;
	std::pair<uint64_t, uint64_t>             m_priority_active_range {0, 0};
	size_t m_priority_ranged = 0; // queued ranges that are not empty (flips and interrupts are)
	OperationState               m_operation_state      = OperationState::Open;
	const bool                   m_release_waits_for_fence;
	bool                         m_record_main = false;
	bool                         m_capturing   = false; // the recorder thread takes the current buffer
	// KYTY_IDLE_SUBMIT: PerfStats::t_work_recorded at BeginCommand, time of the last semaphore query.
	uint64_t m_work_at_begin   = 0;
	uint64_t m_idle_refresh_ns = 0;
	std::atomic<uint32_t> m_unwatched_gpu_write {0}; // NoteUnwatchedGpuWrite, one bit per class
	std::array<uint64_t, size_t(UnwatchedWrite::Count)> m_unwatched_gpu_write_tick {}; // GPU thread only
	std::mutex                   m_fence_mutex;
	std::deque<SubmittedFence>    m_submitted_fences;
	std::vector<vk::Fence>        m_free_fences;
	uint64_t                     m_retired_tick = 0;
	uint64_t                     m_last_direct_queue_serial = 0;
	void (*m_pre_submit)(void*)                         = nullptr;
	void*                        m_pre_submit_context   = nullptr;
	void (*m_late_pre_submit)(void*)                    = nullptr;
	void*                        m_late_pre_submit_context = nullptr;
	vk::Semaphore                m_external_wait        = nullptr;
	uint64_t                     m_external_wait_value  = 0;
	uint64_t                     m_external_waited      = 0;
};

} // namespace Libs::Graphics

#endif // EMULATOR_SRC_GRAPHICS_HOST_GPU_RENDERER_COMMANDSCHEDULER_H_
