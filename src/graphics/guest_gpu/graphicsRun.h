#ifndef EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_
#define EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_

#include "common/abi.h"
#include "common/common.h"
#include "common/threads.h"
#include "common/uniqueFunction.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/flipGcPolicy.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <utility>
#include <vector>
#include <mutex>
#include <semaphore>
#include <span>
#include <string>
#include <thread>
#include <type_traits>

namespace Libs::Graphics {

class RenderContext;

class GuestGpu final {
public:
	explicit GuestGpu(RenderContext& renderer);
	~GuestGpu();
	KYTY_CLASS_NO_COPY(GuestGpu);

	void               Shutdown();
	[[nodiscard]] bool IsStopping();
	// A take-back's last resort publishes the retained writers as a host command does (GPU thread).
	[[nodiscard]] static bool PublishRetainedForTakeBack();
	// address/size: guest bytes a ReadMemory operation can write (0: undeclared).
	void               SendCommand(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin=LibKernel::Memory::CommandOriginGuest::Unknown,uint64_t address=0,uint64_t size=0);
	[[nodiscard]] bool TrySendCommand(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin=LibKernel::Memory::CommandOriginGuest::Unknown,uint64_t address=0,uint64_t size=0,bool fault_service=false,bool revalidates=false);
	// address and size name the guest bytes a ReadMemory serves, so that a wait loop can serve it (ProcessOneRuntimeUnmap).
	// fault_service: only recorded with the command, for NoteReadRecapture; no sender sets it.
	[[nodiscard]] bool TrySendCommandSync(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin=LibKernel::Memory::CommandOriginGuest::Unknown,uint64_t address=0,uint64_t size=0,bool fault_service=false,bool revalidates=false);
	// A caller holding the guest epoch (E): as TrySendCommandSync, but takes the command back unstarted (`withdrawn`) once an
	// in-place CP loop is refused E after the send (NoteInPlaceEpochBusy): that loop serves no such command, so both would wait.
	[[nodiscard]] bool TrySendCommandSyncYieldingEpoch(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin,bool& withdrawn,bool revalidates=false);
	// Each CP authority attempt refused for a busy E counts (GpuCodeAuthority::TryAcquire via NoteCpEpochBusy).
	void               NoteInPlaceEpochBusy() noexcept { m_inplace_epoch_busy.fetch_add(1,std::memory_order_acq_rel); }
	// The operation owns its captures and may complete after the caller times out.
	[[nodiscard]] bool TrySendCommandSyncUntil(Common::UniqueFunction<bool>&& command, std::chrono::steady_clock::time_point deadline);
	void               SendCommandSync(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin=LibKernel::Memory::CommandOriginGuest::Unknown,uint64_t address=0,uint64_t size=0);
	enum class RuntimeUnmapSelection { ReleaseOnly, Either };
	LibKernel::Memory::CommandOriginGuest ProcessOneRuntimeUnmap(std::chrono::steady_clock::time_point deadline, RuntimeUnmapSelection selection);
	void               LogRetryWitness(const char* epoch_event, const char* queue_event, const LibKernel::Memory::GpuCodeRefusal& first, const LibKernel::Memory::GpuCodeRefusal& last);
	[[nodiscard]] static std::chrono::steady_clock::time_point RuntimeUnmapDeadline() noexcept;
	// Retries blocked submissions now instead of after the 100 ms stall timeout.
	void               Wake();
	[[nodiscard]] bool TryWake(uint64_t release_ticket = 0);
	// GPU thread: runs the commands other threads queued (also while it waits for a flip slot).
	void               ProcessCommands(const void* packet_consumer = nullptr);
	[[nodiscard]] bool HasPendingCommands() const noexcept {
		return m_pending_commands.load(std::memory_order_acquire) != 0;
	}

	// Submitted command memory is borrowed and must remain valid until GPU execution completes.
	// identity_pm4: the commands' registration (LibKernel::Memory::HoldIdentityPm4), kept until the CP leaves them.
	void Submit(std::span<const uint32_t> commands, std::shared_ptr<const void> identity_pm4 = {});
	void SubmitCompute(uint32_t queue, std::span<const uint32_t> commands, std::shared_ptr<const void> identity_pm4 = {});
	void SubmitGuestRootGraphics(std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> root);
	void SubmitComputeGuestRoot(uint32_t queue,std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> root);
	void SubmitFlipPreparation(uint64_t request_id);
	// Insert an ordered graphics drain; only a previous suspend point can block the caller.
	void SuspendPoint();
	// Wait for guest command processing, including all compute queues (not native GPU completion).
	void              WaitForIdle();
	// Same, giving up once every queued submission stayed blocked (waiting on memory nobody writes)
	// for timeout_ms; busy work that progresses is waited for. Also true, without the timeout, once
	// every queued submission is blocked and its command memory is in `may_stay` (capture replay).
	bool              WaitForIdle(uint32_t timeout_ms, std::span<const uint32_t* const> may_stay = {});
	// Capture replay, after WaitForIdle: drops the queued (blocked) submissions; returns how many.
	uint32_t          DropQueued();
	// Capture replay, before the first submission: a queue's (0 or a compute queue as in SubmitCompute)
	// command processor state from GpuCapture::CpState; false for another build's layout.
	bool              RestoreCpState(uint32_t queue, std::span<const uint8_t> bytes);
	// Diagnostics: one line per queued submission (queue, commands, depth, next packet dwords).
	[[nodiscard]] std::string DescribeQueued();
	[[nodiscard]] int GetFrameNum() const;
	// Submissions whose first words changed between the submit and their execution.
	[[nodiscard]] uint64_t ChangedSubmissions() const noexcept {
		return m_changed_submissions.load(std::memory_order_relaxed);
	}

	[[nodiscard]] static bool IsGpuThread() noexcept;
	// Inside a packet handler called by the command processor's packet loop (not the CP pipeline
	// back thread, nor a handler called directly).
	[[nodiscard]] static bool InPacketHandler() noexcept;
	// KYTY_CP_PIPELINE back thread: runs GPU-thread code paths (never guest code).
	static void MarkHostGpuThread() noexcept;
	// GPU thread: KYTY_REPROTECT_BATCH flush at a guest sync point (see BufferCache).
	void FlushBatchedUploads();
#if defined(KYTY_FEX_TEST_HOOKS)
	void ObtainReadBufferForTest(uint64_t address, uint64_t size);
	void FillGpuBufferForTest(uint64_t address, uint64_t size, uint32_t value);
#endif
	void FlushWrittenProtect();

private:
	static constexpr uint32_t ComputePipeCount     = 7;
	static constexpr uint32_t QueuesPerComputePipe = 8;
	static constexpr uint32_t ComputeQueueCount    = ComputePipeCount * QueuesPerComputePipe;
	static constexpr uint32_t ComputeQueueBase     = 0x20;
	static constexpr uint32_t QueueCount           = 1 + ComputeQueueCount;

	enum class SubmissionType { Commands, FlipPreparation, SuspendPoint };

	struct CommandEntry {
		Common::UniqueFunction<void> operation;
		LibKernel::Memory::CommandOriginGuest origin=LibKernel::Memory::CommandOriginGuest::Unknown;
		uint64_t address=0,size=0;
		bool fault_service=false;
		std::shared_ptr<const std::atomic<bool>> claimed; // set: taken back by its sender, never run (TrySendCommandSyncYieldingEpoch)
		// A set-flip family effect (RenderContext::SetFlipMemoryEffectGuest) that takes the memory operation lock only by a try or
		// under the CP authority when it runs, reads the mapping again under it and is sent again on a retry: an in-place wait loop
		// may serve a runtime unmap queued behind it (ProcessOneRuntimeUnmap).
		bool revalidates=false;
		[[nodiscard]] bool Withdrawn() const noexcept { return claimed && claimed->load(std::memory_order_acquire); }
	};
	static_assert(std::is_nothrow_move_constructible_v<CommandEntry> && std::is_nothrow_move_assignable_v<CommandEntry>);

	struct Submission {
		SubmissionType            type     = SubmissionType::Commands;
		uint32_t                  queue_id = 0;
		std::span<const uint32_t> commands;
		Pm4Execution              execution;
		std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> root;
		std::shared_ptr<const void> identity_pm4; // identity view: the in-place commands, registered from the submit until the root cursor takes them
		bool                      started         = false;
		uint32_t                  capture_submit  = UINT32_MAX; // GpuCapture::RecordSubmit index
		bool                      blocked         = false;
		uint64_t                  flip_request_id = 0;
		bool                      yielded         = false;
		// The first words as submitted (none when unread), to tell a command buffer reused too early.
		std::array<uint32_t, 8>               first_words {};
		uint32_t                              first_word_count = 0;
		std::chrono::steady_clock::time_point submitted_at {};
	};

	void              Enqueue(Submission submission);
	void              NoteFirstWords(Submission& submission) const;
	// Reports a change only: the submission runs as it is now.
	void              CheckFirstWords(const Submission& submission);
	void              PublishParkedGuestCompute();
	bool              Process(Submission& submission);
	// GPU capture: the frame boundary (`frame_end`) or a scope boundary (GpuCapture::ScopeBoundary).
	void              CaptureBoundary(bool frame_end);
	static void       ThreadRun(void* data);
	CommandProcessor& GetProcessor(uint32_t queue_id);
	// Graphics processing yields at a packet boundary when compute work was queued since `seen`.
	bool ShouldYieldToCompute(uint64_t& seen) const;

	RenderContext&                                 m_renderer;
	Common::Mutex                                  m_queue_mutex;
	std::mutex                                     m_shutdown_mutex;
	Common::CondVar                                m_work_available;
	Common::CondVar                                m_idle;
	std::array<std::deque<Submission>, QueueCount> m_queues;
	std::deque<CommandEntry>                      m_commands;
	std::atomic_uint32_t                           m_pending_commands {0};
	std::atomic_uint64_t                           m_inplace_epoch_busy {0};
	std::atomic_uint64_t                           m_compute_enqueued {0};
	uint32_t                                       m_next_queue        = 0;
	uint32_t                                       m_submission_count  = 0;
	bool                                           m_processing        = false;
	bool                                           m_accepting         = true;
	bool                                           m_stopping          = false;
	bool                                           m_wake_pending      = false;
	uint64_t                                       m_cp_release_ticket = 0; // under m_queue_mutex
	bool                                           m_cp_release_signaled = false;
	bool                                           m_stalled           = false; // every front blocked, no progress since
	bool                                           m_shutdown_complete = false;
	std::binary_semaphore                          m_suspend_point_ready {1};

	std::unique_ptr<CommandProcessor>                                m_gfx_cp;
	std::array<std::unique_ptr<CommandProcessor>, ComputeQueueCount> m_compute_cp;

	uint64_t        m_submit_id = 0;
	uint64_t        m_parked_guest_compute_submit = 0; // GPU thread only.
	std::atomic_int m_done_num = 0;
	std::atomic_uint64_t m_changed_submissions {0};
	FlipGcPolicy    m_flip_gc; // GPU thread
	std::jthread    m_thread;

	friend class CommandProcessor;
#if defined(KYTY_FEX_TEST_HOOKS)
	friend void ::GuestFixtures::WatchLoadTextureRendererContracts();
#endif
};

// KYTY_EOP_AT_GPU (graphicsRun.cpp): RELEASE_MEM labels released by the command processor that
// reach guest memory only at host-GPU completion ("pending" until then).
namespace EopAtGpu {
// KYTY_EOP_AT_GPU is 1 or 2.
[[nodiscard]] bool Enabled() noexcept;
// The import turned out unavailable (device creation or BufferCache, before any label is released):
// the KYTY_EOP_AT_GPU=1 that KYTY_MEM_IMPORT_TITLES set for it goes back to 0. True if it was set so;
// an explicit KYTY_EOP_AT_GPU stays.
bool WithdrawTitleDefault() noexcept;
// GPU thread: `bytes` holds a copy of guest memory [address, address + size) about to be used by
// GPU work recorded now; overlays the pending label bytes (as if written at release). Returns true
// when it changed something.
bool OverlayPending(uint64_t address, void* bytes, uint64_t size) noexcept;
// The pending labels overlapping [address, address + size) as (start, size); mode 1 only.
void PendingRanges(uint64_t address, uint64_t size, std::vector<std::pair<uint64_t, uint32_t>>& out) noexcept;
// Command-processor reads of a value that may be a pending label.
[[nodiscard]] uint32_t ReadFront32(const volatile uint32_t* address) noexcept;
[[nodiscard]] uint64_t ReadFront64(const volatile uint64_t* address) noexcept;
} // namespace EopAtGpu
} // namespace Libs::Graphics

#endif /* EMULATOR_INCLUDE_EMULATOR_GRAPHICS_GRAPHICSRUN_H_ */
