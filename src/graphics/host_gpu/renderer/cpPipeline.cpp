#include "graphics/host_gpu/renderer/cpPipeline.h"

#include "common/assert.h"
#include "common/guestMemory.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/host_gpu/renderer/cpEngagePolicy.h"
#include "graphics/host_gpu/renderer/cpPendingWrites.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#if defined(KYTY_FEX_GUEST)
#include "fex/fexGuest.h"
#endif
#include "graphics/shader/recompiler/ir/passes/SrtWalker.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <utility>

namespace Libs::Graphics::CpPipeline {

namespace {

// Queue depth, and the ring it lives in: deeper only while Stalled() (KYTY_CP_PIPELINE_STALL_MS), so that
// the back thread sees new pipelines further ahead during a long frame.
constexpr uint64_t Slots        = 32;
// Outside a stall (KYTY_CP_PIPELINE_SLOTS): the front runs ahead through bursts while the back drains.
constexpr uint64_t DefaultSlots = 128;
constexpr uint64_t StallSlots   = 256;
// Spin this long before sleeping on the other side (a draw's back part takes a few microseconds).
constexpr auto SpinTime = std::chrono::microseconds(50);

struct State {
	std::unique_ptr<std::array<DrawRecord, StallSlots>> slots;
	void*                                          context  = nullptr;
	ExecuteFn                                      execute  = nullptr;
	RelookupFn                                     relookup = nullptr;
	FeedbackFn                                     feedback = nullptr;

	// Records published by the front / finished by the back (monotonic counts).
	std::atomic<uint64_t> head {0};
	std::atomic<uint64_t> tail {0};
	// Front only: records whose guess feedback was applied.
	uint64_t reclaimed = 0;

	std::atomic<DrawRecord*> request {nullptr};
	// Bumped by the back after each record and each request; the front sleeps on it.
	std::atomic<uint32_t> back_event {0};
	std::atomic<bool>     back_sleeping {false};
	std::atomic<bool>     front_sleeping {false};

	std::array<std::atomic<uint64_t>, static_cast<size_t>(Stat::Count)> stats {};
	std::atomic<uint64_t> drains_waited {0};
	std::atomic<uint64_t> drain_wait_ns {0};
	std::atomic<uint64_t> full_waits {0};
	std::atomic<uint64_t> full_wait_ns {0};
	std::atomic<uint64_t> relookups {0};
	std::atomic<uint64_t> back_busy_ns {0};
	// KYTY_QUEUE_WRITER_DRAWS.
	std::atomic<uint64_t> writers_queued {0};
	std::atomic<uint64_t> write_ranges {0};
	std::atomic<uint64_t> hazards {0};
	std::atomic<uint64_t> hazards_stale {0};
	std::atomic<uint64_t> walk_redos {0};
	std::atomic<uint64_t> verify_writers {0};
	std::atomic<uint64_t> verify_hits {0};
	std::atomic<uint64_t> verify_faults {0};
	std::atomic<uint64_t> verify_mismatches {0};
	std::atomic<uint64_t> pending_faults {0};
	// "PERF cpindirect" (GPU thread only).
	std::array<std::array<uint64_t, 4>, static_cast<size_t>(ArgsClass::Count)> args {}; // count, drain, lookup, rest
	std::array<uint64_t, 5> packet_hist {}; // records 1, 2-3, 4-15, 16-63, 64+
	uint64_t                packet_records = 0, packet_ns = 0, packet_drains = 0, packet_drain_ns = 0;
	// "PERF cpsnapshot" (GPU thread only): snapshots handed to records, ranges in their read lists, ranges copied,
	// vectors traded.
	uint64_t snapshots = 0, snapshot_reads = 0, snapshot_reads_copied = 0, snapshot_traded = 0;
	// KYTY_QUEUE_INDIRECT_DRAWS=2 (back thread).
	std::atomic<uint64_t> walk_checked {0};
	std::atomic<uint64_t> walk_unchecked {0};
	std::atomic<uint64_t> walk_mismatches {0};
	std::atomic<uint64_t> read_checks {0};
	std::atomic<uint64_t> read_diffs {0};
};

uint64_t NowNs() noexcept {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

State& S() noexcept {
	static State state;
	return state;
}

thread_local bool t_back        = false;
thread_local bool t_in_lookup   = false;
thread_local bool t_heap_inline = false;
// KYTY_QUEUE_WRITER_DRAWS, front only: queued writers' ranges, and a lookup that met one unfinished.
thread_local PendingWrites t_pending;
thread_local bool          t_stale_lookup = false;
// Verify mode: the ranges the inline writer being run is predicted to write.
thread_local const std::vector<std::pair<uint64_t, uint64_t>>* t_verify_predicted = nullptr;
thread_local bool                                              t_verify_active    = false;
HeapFn            g_heap_hook   = nullptr;

bool WalkHazards(const uint64_t* addresses, size_t count, size_t stride) noexcept;

DrawRecord& Slot(uint64_t index) noexcept {
	return (*S().slots)[index % StallSlots];
}

void Serve() noexcept {
	auto& s   = S();
	auto* rec = s.request.load(std::memory_order_acquire);
	if (rec == nullptr) return;
	s.relookup(s.context, *rec);
	s.request.store(nullptr, std::memory_order_seq_cst);
	s.request.notify_one();
}

void ApplyFeedback() noexcept {
	auto&      s    = S();
	const auto tail = s.tail.load(std::memory_order_acquire);
	while (s.reclaimed < tail) {
		s.feedback(s.context, Slot(s.reclaimed));
		s.reclaimed++;
	}
}

void NotifyFront() noexcept {
	auto& s = S();
	s.back_event.fetch_add(1, std::memory_order_seq_cst);
	if (s.front_sleeping.load(std::memory_order_seq_cst)) {
		s.back_event.notify_one();
	}
}

// Front: wait until `done()` holds, serving re-lookup requests unless inside a lookup.
template <typename Done>
void FrontWait(Done&& done) noexcept {
	auto&      s     = S();
	const auto start = std::chrono::steady_clock::now();
	for (;;) {
		if (!t_in_lookup && s.request.load(std::memory_order_acquire) != nullptr) {
			Serve();
			continue;
		}
		const auto event = s.back_event.load(std::memory_order_seq_cst);
		if (done()) return;
		if (std::chrono::steady_clock::now() - start < SpinTime) {
			std::this_thread::yield();
			continue;
		}
		s.front_sleeping.store(true, std::memory_order_seq_cst);
		if (!done() && (t_in_lookup || s.request.load(std::memory_order_seq_cst) == nullptr)) {
			s.back_event.wait(event, std::memory_order_seq_cst);
		}
		s.front_sleeping.store(false, std::memory_order_seq_cst);
	}
}

void BackThread() {
	KYTY_PROFILER_THREAD("Thread_GpuBack");
	t_back = true;
	// The back part runs GPU-thread code paths (caches, recording, inline fault resolution).
	GuestGpu::MarkHostGpuThread();
	PerfStats::MarkGpuThread();
#if defined(KYTY_FEX_GUEST)
	Loader::FexGuest::EnableHardwareTsoHostThread("cp_back");
#endif
	auto& s = S();
	for (;;) {
		const auto tail = s.tail.load(std::memory_order_relaxed);
		if (s.head.load(std::memory_order_acquire) == tail) {
			const auto start = std::chrono::steady_clock::now();
			while (s.head.load(std::memory_order_acquire) == tail &&
			       std::chrono::steady_clock::now() - start < SpinTime) {
				std::this_thread::yield();
			}
			while (s.head.load(std::memory_order_seq_cst) == tail) {
				s.back_sleeping.store(true, std::memory_order_seq_cst);
				if (s.head.load(std::memory_order_seq_cst) == tail) {
					s.head.wait(tail, std::memory_order_seq_cst);
				}
				s.back_sleeping.store(false, std::memory_order_seq_cst);
			}
		}
		const auto start = NowNs();
		s.execute(s.context, Slot(tail));
		s.back_busy_ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
		s.tail.store(tail + 1, std::memory_order_seq_cst);
		NotifyFront();
	}
}

} // namespace

int Mode() noexcept {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	const auto mode = static_cast<int>(Common::Once(mode_once, [] {
		// KYTY_FEX_FIXTURE_ALIAS_READ: records run inline on the GPU thread, no back thread (fixed at load, before any Mode()).
		if (Common::GuestMemory::AliasReadFixture()) {
			return 2;
		}
		const char* value = std::getenv("KYTY_CP_PIPELINE");
		const int   m     = value != nullptr ? std::atoi(value) : 1;
		return m == 0 || m == 2 ? m : 1;
	}));
	return mode;
}

static uint64_t StallUs() noexcept {
	static std::atomic<int64_t> stall_us_once {Common::OnceUnset};
	return static_cast<uint64_t>(Common::Once(stall_us_once, [] {
		const char* value = std::getenv("KYTY_CP_PIPELINE_STALL_MS");
		return value != nullptr ? std::strtoull(value, nullptr, 10) * 1000ull : 100000ull;
	}));
}

bool Engaged() noexcept {
	static std::atomic<int64_t> min_frame_us_once {Common::OnceUnset};
	const auto min_frame_us = static_cast<uint64_t>(Common::Once(min_frame_us_once, [] {
		const char* value = std::getenv("KYTY_CP_PIPELINE_MIN_FRAME_MS");
		return value != nullptr ? std::strtoull(value, nullptr, 10) * 1000ull : SlowFrameUs;
	}));
	const auto stall_us = StallUs();
	if (Mode() == 2) return true;
	const auto recent = PerfStats::RecentFrameUs();
	return EngagedFor(recent, recent >= min_frame_us || stall_us == 0 ? 0 : PerfStats::SincePresentUs(),
	                  min_frame_us, stall_us);
}

bool Stalled() noexcept {
	const auto stall_us = StallUs();
	return stall_us != 0 && PerfStats::SincePresentUs() >= stall_us;
}

// KYTY_CP_PIPELINE_SLOTS=N (default 128, clamped to 32-256): queue depth outside a stall. Hot-switchable
// (KYTY_AB_FLAG=cp_slots: arm 0 queues 32); the ring always holds StallSlots.
static bool QueueFullAt(uint64_t queued) noexcept {
	static std::atomic<int64_t> slots_once {Common::OnceUnset};
	const auto slots = static_cast<uint64_t>(Common::Once(slots_once, [] {
		const char* value = std::getenv("KYTY_CP_PIPELINE_SLOTS");
		return static_cast<int64_t>(
		    std::clamp<uint64_t>(value != nullptr ? std::strtoull(value, nullptr, 10) : DefaultSlots, Slots, StallSlots));
	}));
	// The flag name is compared once, so both A/B arms pay the same cost.
	static std::atomic<int64_t> driven_once {Common::OnceUnset};
	const auto driven = static_cast<bool>(Common::Once(driven_once, [] {
		const char* flag = std::getenv("KYTY_AB_FLAG");
		return flag != nullptr && std::strcmp(flag, "cp_slots") == 0;
	}));
	return QueueFull(queued, driven && PerfStats::AbArmOff() ? Slots : slots, StallSlots, Stalled);
}

void Init(void* context, ExecuteFn execute, RelookupFn relookup, FeedbackFn feedback) {
	auto& s = S();
	if (s.slots != nullptr || Mode() == 0) return;
	s.context  = context;
	s.execute  = execute;
	s.relookup = relookup;
	s.feedback = feedback;
	s.slots    = std::make_unique<std::array<DrawRecord, StallSlots>>();
	if (WriterDrawsMode() != 0) {
		ShaderRecompiler::IR::SetWalkHazardHook(&WalkHazards);
	}
	if (Mode() == 1) {
		// Detached: it only ever waits for work or runs a record, and dies with the process.
		std::thread(BackThread).detach();
	}
}

bool IsBackThread() noexcept {
	return t_back;
}

bool FrontActive() noexcept {
	return Mode() != 0 && !t_back && GuestGpu::IsGpuThread();
}

bool BackIdle() noexcept {
	auto& s = S();
	return s.tail.load(std::memory_order_acquire) == s.head.load(std::memory_order_acquire);
}

uint64_t Finished() noexcept {
	return S().tail.load(std::memory_order_acquire);
}

uint64_t Published() noexcept {
	return S().head.load(std::memory_order_acquire);
}

const DrawRecord& Queued(uint64_t index) noexcept {
	return Slot(index);
}

void Drain() noexcept {
	if (!FrontActive() || S().slots == nullptr) return;
	auto& s = S();
	if (s.tail.load(std::memory_order_acquire) != s.head.load(std::memory_order_relaxed)) {
		const auto start = NowNs();
		FrontWait([&] {
			if (s.tail.load(std::memory_order_acquire) == s.head.load(std::memory_order_relaxed)) {
				return true;
			}
			return t_in_lookup && s.request.load(std::memory_order_acquire) != nullptr;
		});
		s.drains_waited.fetch_add(1, std::memory_order_relaxed);
		s.drain_wait_ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
	}
	FrontWait([&] {
		if (s.tail.load(std::memory_order_acquire) == s.head.load(std::memory_order_relaxed)) {
			return true;
		}
		// Parked on a request this lookup cannot serve: it touches nothing until served.
		return t_in_lookup && s.request.load(std::memory_order_acquire) != nullptr;
	});
	if (!t_in_lookup) ApplyFeedback();
	if (!t_pending.Empty()) {
		t_pending.Expire(s.tail.load(std::memory_order_acquire));
		t_pending.ClearShadow();
	}
}

void Poll() noexcept {
	if (S().slots == nullptr || t_in_lookup || !FrontActive()) return;
	if (S().request.load(std::memory_order_acquire) != nullptr) Serve();
}

void SetInLookup(bool on) noexcept {
	t_in_lookup = on;
}

bool InLookup() noexcept {
	return t_in_lookup;
}

DrawRecord& Acquire() noexcept {
	auto&      s    = S();
	const auto head = s.head.load(std::memory_order_relaxed);
	if (QueueFullAt(head - s.tail.load(std::memory_order_acquire))) {
		const auto start = NowNs();
		FrontWait([&] { return !QueueFullAt(head - s.tail.load(std::memory_order_acquire)); });
		s.full_waits.fetch_add(1, std::memory_order_relaxed);
		s.full_wait_ns.fetch_add(NowNs() - start, std::memory_order_relaxed);
	}
	ApplyFeedback();
	auto& rec          = Slot(head);
	rec.feedback_valid = false;
	return rec;
}

void Publish() noexcept {
	auto&      s    = S();
	const auto head = s.head.load(std::memory_order_relaxed);
	if (Mode() == 2) {
		s.execute(s.context, Slot(head));
		s.head.store(head + 1, std::memory_order_release);
		s.tail.store(head + 1, std::memory_order_release);
		return;
	}
	s.head.store(head + 1, std::memory_order_seq_cst);
	if (s.back_sleeping.load(std::memory_order_seq_cst)) {
		s.head.notify_one();
	}
}

void RequestRelookup(DrawRecord& record) noexcept {
	auto& s = S();
	if (!t_back) {
		// Inline mode: the GPU thread runs the record outside any lookup.
		s.relookup(s.context, record);
		return;
	}
	s.relookups.fetch_add(1, std::memory_order_relaxed);
	s.request.store(&record, std::memory_order_seq_cst);
	NotifyFront();
	while (s.request.load(std::memory_order_acquire) != nullptr) {
		s.request.wait(&record, std::memory_order_acquire);
	}
}

void SetHeapHook(HeapFn hook) noexcept {
	g_heap_hook = hook;
}

void NoteHeapAcquire() noexcept {
	if (!t_in_lookup || t_heap_inline || S().slots == nullptr || !FrontActive()) return;
	Drain();
	g_heap_hook(S().context);
	t_heap_inline = true;
}

bool TakeHeapInline() noexcept {
	return std::exchange(t_heap_inline, false);
}

int WriterDrawsMode() noexcept {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	return static_cast<int>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_QUEUE_WRITER_DRAWS");
		const int   m     = value != nullptr ? std::atoi(value) : 1;
		return m == 0 || m == 2 ? m : 1;
	}));
}

bool QueueWriterDraws() noexcept {
	return WriterDrawsMode() == 1 && !PerfStats::AbOff("queue_writer_draws");
}

static int IndirectDrawsMode() noexcept {
	static std::atomic<int64_t> mode_once {Common::OnceUnset};
	return static_cast<int>(Common::Once(mode_once, [] {
		const char* value = std::getenv("KYTY_QUEUE_INDIRECT_DRAWS");
		const int   m     = value != nullptr ? std::atoi(value) : 1;
		return m == 0 || m == 2 ? m : 1;
	}));
}

bool QueueIndirectDraws() noexcept {
	return IndirectDrawsMode() != 0 && !PerfStats::AbOff("queue_indirect_draws");
}

bool VerifyIndirectDraws() noexcept {
	return IndirectDrawsMode() == 2;
}

WalkPatch& FrontWalkPatch() noexcept {
	static thread_local WalkPatch patch;
	return patch;
}

void CheckWalkPatch(const WalkPatch& patch, const HW::Shader& shaders) noexcept {
	auto& s = S();
	for (uint32_t i = 0; i < patch.count; i++) {
		const auto location = patch.location[i];
		const auto& vs      = shaders.GetVs();
		const uint32_t* slot = nullptr;
		if (location >= Pm4::SPI_SHADER_USER_DATA_GS_0 &&
		    location < Pm4::SPI_SHADER_USER_DATA_GS_0 + HW::UserSgprInfo::SGPRS_MAX) {
			slot = &vs.gs_user_sgpr.value[location - Pm4::SPI_SHADER_USER_DATA_GS_0];
		} else if (location >= Pm4::SPI_SHADER_USER_DATA_HS_0 &&
		           location < Pm4::SPI_SHADER_USER_DATA_HS_0 + HW::UserSgprInfo::SGPRS_MAX) {
			slot = &vs.hs_user_sgpr.value[location - Pm4::SPI_SHADER_USER_DATA_HS_0];
		}
		if (slot == nullptr) {
			s.walk_unchecked.fetch_add(1, std::memory_order_relaxed);
			continue;
		}
		s.walk_checked.fetch_add(1, std::memory_order_relaxed);
		if (*slot != patch.value[i] && s.walk_mismatches.fetch_add(1, std::memory_order_relaxed) < 16) {
			std::printf("CpPipeline: verify: queued indirect record has 0x%08x at SH 0x%x, patched 0x%08x\n", *slot,
			            location, patch.value[i]);
		}
	}
}

bool SkipQueuedReads() noexcept {
	static std::atomic<int64_t> once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(once, [] {
		const char* value = std::getenv("KYTY_QUEUED_READS_SKIP");
		return value == nullptr || std::atoi(value) != 0;
	}));
	return enabled && !PerfStats::AbOff("queued_reads_skip");
}

bool SwapQueuedState() noexcept {
	static std::atomic<int64_t> once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(once, [] {
		const char* value = std::getenv("KYTY_QUEUED_STATE_SWAP");
		return value == nullptr || std::atoi(value) != 0;
	}));
	return enabled && !PerfStats::AbOff("queued_state_swap");
}

void NoteSnapshot(size_t reads, bool copied, uint32_t traded) noexcept {
	auto& s = S();
	s.snapshots++;
	s.snapshot_reads += reads;
	s.snapshot_reads_copied += copied ? reads : 0;
	s.snapshot_traded += traded;
}

void NoteIndirectReadCheck(bool same) noexcept {
	auto& s = S();
	s.read_checks.fetch_add(1, std::memory_order_relaxed);
	if (!same && s.read_diffs.fetch_add(1, std::memory_order_relaxed) < 16) {
		std::printf("CpPipeline: verify: indirect records or count changed across a drain\n");
	}
}

bool IndirectProfEnabled() noexcept {
	static std::atomic<int64_t> once {Common::OnceUnset};
	return static_cast<bool>(Common::Once(once, [] {
		const char* value = std::getenv("KYTY_CP_INDIRECT_PROF");
		return PerfStats::Enabled() && value != nullptr && std::atoi(value) != 0;
	}));
}

void NoteArgsFallback(ArgsClass c, uint64_t drain_ns, uint64_t lookup_ns, uint64_t rest_ns) noexcept {
	auto& a = S().args[static_cast<size_t>(c)];
	a[0]++;
	a[1] += drain_ns;
	a[2] += lookup_ns;
	a[3] += rest_ns;
}

void NoteIndirectPacket(uint32_t records, uint64_t handler_ns) noexcept {
	auto& s = S();
	s.packet_hist[records <= 1 ? 0 : records <= 3 ? 1 : records <= 15 ? 2 : records <= 63 ? 3 : 4]++;
	s.packet_records += records;
	s.packet_ns += handler_ns;
}

void NoteIndirectPacketDrain(uint64_t ns) noexcept {
	S().packet_drains++;
	S().packet_drain_ns += ns;
}

void NotePendingWrite(uint64_t address, uint64_t size, bool shadow) noexcept {
	auto& s = S();
	if (t_pending.Size() >= 64) {
		t_pending.Expire(s.tail.load(std::memory_order_acquire));
	}
	// A queued range belongs to the record about to be published; a shadow one to the inline
	// writer that ran (no record), which every later drain retires.
	t_pending.Add(address, address + size, s.head.load(std::memory_order_relaxed), shadow);
	if (!shadow) s.write_ranges.fetch_add(1, std::memory_order_relaxed);
}

bool TakeStaleLookup() noexcept {
	return std::exchange(t_stale_lookup, false);
}

namespace {

// The slow part of ReadHazard: something is pending on this thread.
bool CheckHazard(uint64_t begin, uint64_t end) noexcept {
	auto&      s   = S();
	const auto hit = t_pending.Overlap(begin, end, s.tail.load(std::memory_order_acquire));
	if (!hit.found) return false;
	if (hit.shadow) {
		s.verify_hits.fetch_add(1, std::memory_order_relaxed);
		return false;
	}
	s.hazards.fetch_add(1, std::memory_order_relaxed);
	Drain();
	if (s.tail.load(std::memory_order_acquire) > hit.record) return true;
	// Inside a lookup with the back parked on a re-lookup: this lookup's reads may be stale.
	s.hazards_stale.fetch_add(1, std::memory_order_relaxed);
	t_stale_lookup = true;
	return false;
}

bool WalkHazards(const uint64_t* addresses, size_t count, size_t stride) noexcept {
	if (!ReadHazards(addresses, count, stride)) return false;
	S().walk_redos.fetch_add(1, std::memory_order_relaxed);
	return true;
}

} // namespace

bool ReadHazard(uint64_t address, uint64_t size) noexcept {
	if (t_pending.Empty()) [[likely]] return false;
	return CheckHazard(address, address + size);
}

bool ReadHazards(const uint64_t* addresses, size_t count, size_t stride) noexcept {
	bool drained = false;
	for (size_t i = 0; i < count && !t_pending.Empty(); i++) {
		drained |= CheckHazard(addresses[i * stride], addresses[i * stride] + sizeof(uint32_t));
	}
	return drained;
}

void NoteFrontFault(uint64_t address) noexcept {
	if (t_pending.Empty()) return;
	auto&      s   = S();
	const auto hit = t_pending.Overlap(address, address + 1, s.tail.load(std::memory_order_acquire));
	if (!hit.found) return;
	(hit.shadow ? s.verify_faults : s.pending_faults).fetch_add(1, std::memory_order_relaxed);
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
		std::printf("CpPipeline: GPU-thread fault at 0x%016" PRIx64 " inside a %s writer range\n", address,
		            hit.shadow ? "shadow" : "queued");
	}
}

void BeginVerifyDraw(const std::vector<std::pair<uint64_t, uint64_t>>* predicted) noexcept {
	t_verify_predicted = predicted;
	t_verify_active    = true;
}

void EndVerifyDraw() noexcept {
	t_verify_active    = false;
	t_verify_predicted = nullptr;
}

void NoteBoundWrite(uint64_t address, uint64_t size) noexcept {
	if (!t_verify_active || size == 0) return;
	const auto end     = address + size;
	const bool covered = t_verify_predicted != nullptr &&
	                     std::ranges::any_of(*t_verify_predicted, [&](const auto& r) {
		                     return r.first <= address && end <= r.first + r.second;
	                     });
	if (covered) return;
	S().verify_mismatches.fetch_add(1, std::memory_order_relaxed);
	static std::atomic<uint32_t> logged {0};
	if (logged.fetch_add(1, std::memory_order_relaxed) < 32) {
		std::printf("CpPipeline: verify: writer binds 0x%016" PRIx64 "+0x%" PRIx64 " outside its predicted ranges\n",
		            address, size);
	}
}

void Note(Stat stat) noexcept {
	S().stats[static_cast<size_t>(stat)].fetch_add(1, std::memory_order_relaxed);
}

void Report(double seconds) noexcept {
	if (Mode() == 0) return;
	auto&      s    = S();
	const auto take = [](std::atomic<uint64_t>& v) { return v.exchange(0, std::memory_order_relaxed); };
	const auto ms   = [](uint64_t ns) { return static_cast<double>(ns) / 1e6; };
	uint64_t   st[static_cast<size_t>(Stat::Count)];
	for (size_t i = 0; i < std::size(st); i++) st[i] = take(s.stats[i]);
	const auto drains = take(s.drains_waited);
	const auto drain  = take(s.drain_wait_ns);
	const auto fulls  = take(s.full_waits);
	const auto full   = take(s.full_wait_ns);
	std::printf("PERF cppipe %.1fs: queued=%" PRIu64 " inline_heap=%" PRIu64 " inline_writes=%" PRIu64
	            " fallback_args=%" PRIu64 " fallback_targets=%" PRIu64 " fallback_shaders=%" PRIu64 " fallback_fast=%" PRIu64
	            " drain_waits=%" PRIu64 "(%.0fms) full_waits=%" PRIu64 "(%.0fms) relookups=%" PRIu64
	            " back_busy=%.0fms\n",
	            seconds, st[0], st[1], st[2], st[3], st[4], st[5], st[6], drains, ms(drain), fulls, ms(full),
	            take(s.relookups), ms(take(s.back_busy_ns)));
	{
		// Not atomic: the GPU thread writes them and also reports.
		static constexpr const char* Names[] = {"dump", "gpu", "gpu_refused", "walk", "walk_empty", "empty"};
		std::printf("PERF cpindirect %.1fs:", seconds);
		for (size_t i = 0; i < std::size(Names); i++) {
			auto& a = s.args[i];
			std::printf(" %s=%" PRIu64 "(%.1f/%.1f/%.1fms)", Names[i], a[0], ms(a[1]), ms(a[2]), ms(a[3]));
			a = {};
		}
		std::printf(" packets=%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 "/%" PRIu64 " records=%" PRIu64
		            " handler=%.1fms packet_drains=%" PRIu64 "(%.1fms)",
		            s.packet_hist[0], s.packet_hist[1], s.packet_hist[2], s.packet_hist[3], s.packet_hist[4],
		            s.packet_records, ms(s.packet_ns), s.packet_drains, ms(s.packet_drain_ns));
		if (VerifyIndirectDraws()) {
			// Cumulative: the first mismatches are printed once.
			std::printf(" verify=%" PRIu64 "/%" PRIu64 " unchecked=%" PRIu64 " reads=%" PRIu64 "/%" PRIu64,
			            s.walk_checked.load(std::memory_order_relaxed), s.walk_mismatches.load(std::memory_order_relaxed),
			            s.walk_unchecked.load(std::memory_order_relaxed), s.read_checks.load(std::memory_order_relaxed),
			            s.read_diffs.load(std::memory_order_relaxed));
		}
		std::printf("\n");
		s.packet_hist    = {};
		s.packet_records = s.packet_ns = s.packet_drains = s.packet_drain_ns = 0;
	}
	std::printf("PERF cpsnapshot %.1fs: stages=%" PRIu64 " reads=%" PRIu64 " reads_copied=%" PRIu64
	            " traded=%" PRIu64 "/%" PRIu64 "\n",
	            seconds, s.snapshots, s.snapshot_reads, s.snapshot_reads_copied, s.snapshot_traded, s.snapshots * 5);
	s.snapshots = s.snapshot_reads = s.snapshot_reads_copied = s.snapshot_traded = 0;
	if (WriterDrawsMode() != 0) {
		std::printf("PERF cpwriters %.1fs: queued=%" PRIu64 " ranges=%" PRIu64 " hazards=%" PRIu64 " stale=%" PRIu64
		            " walk_redos=%" PRIu64 " queued_faults=%" PRIu64 " verify: writers=%" PRIu64 " hits=%" PRIu64
		            " faults=%" PRIu64 " mismatches=%" PRIu64 "\n",
		            seconds, take(s.writers_queued), take(s.write_ranges), take(s.hazards), take(s.hazards_stale),
		            take(s.walk_redos), take(s.pending_faults), take(s.verify_writers), take(s.verify_hits),
		            take(s.verify_faults), take(s.verify_mismatches));
	}
}

void NoteWriterQueued() noexcept {
	S().writers_queued.fetch_add(1, std::memory_order_relaxed);
}

void NoteWriterVerified() noexcept {
	S().verify_writers.fetch_add(1, std::memory_order_relaxed);
}

} // namespace Libs::Graphics::CpPipeline
