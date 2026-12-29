#include "graphics/guest_gpu/graphicsRun.h"
#include "graphics/agcGuest.h"

#include "common/assert.h"
#include "common/debugCounters.h"
#include "common/logging/log.h"
#include "common/onceValue.h"
#include "common/profiler.h"
#include "common/stringUtils.h"
#include "common/threads.h"
#include "graphics/guest_gpu/command_processor/commandProcessor.h"
#include "graphics/guest_gpu/command_processor/pm4Dispatch.h"
#include "graphics/guest_gpu/gpuCapture.h"
#include "graphics/guest_gpu/hardwareContext.h"
#include "graphics/guest_gpu/pm4.h"
#include "graphics/guest_gpu/pssrProf.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/host_gpu/regionDefinitions.h"
#include "graphics/host_gpu/renderer/cache/recorderHostCopy.h"
#include "graphics/host_gpu/renderer/cpPendingWrites.h"
#include "graphics/host_gpu/renderer/cpPipeline.h"
#include "graphics/host_gpu/renderer/cpSplitProf.h"
#include "graphics/host_gpu/renderer/debug.h"
#include "graphics/host_gpu/renderer/mipStats.h"
#include "graphics/host_gpu/renderer/render.h"
#include "graphics/host_gpu/renderer/perfStats.h"
#include "graphics/host_gpu/renderer/renderContext.h"
#include "graphics/host_gpu/renderer/renderDraw.h"
#include "graphics/host_gpu/renderer/sync.h"
#include "graphics/presentation/videoOut.h"
#include "graphics/presentation/window.h"
#include "graphics/shader/shader.h"
#include "graphics/shader/shaderCompiler.h"
#include "kernel/memory.h"
#include "common/guestMemory.h"
#if defined(KYTY_FEX_GUEST)
#include "fex/fexGuest.h"
#endif
#include "libs/agc.h"
#include "libs/errno.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <type_traits>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <thread>
#include <utility>
#include <vector>

namespace Libs::LibKernel::Memory {
bool GpuCodePreparation::CancelForCommand(CancelReason reason,bool packet_boundary) noexcept {
  const bool boundary_unmap=packet_boundary && reason==CancelReason::ProcessCommandsUnmapMemory;
  const bool unmap=boundary_unmap || reason==CancelReason::ThreadRunUnmapMemory;
  const bool boundary_video=packet_boundary && reason==CancelReason::ProcessCommandsAvPlayerFrame;
  const bool video=boundary_video || reason==CancelReason::ThreadRunAvPlayerFrame;
  const bool thread_agc_dcb=reason==CancelReason::ThreadRunSetFlipAgcDcb;
  const bool boundary_agc_dcb=packet_boundary && reason==CancelReason::ProcessCommandsSetFlipAgcDcb;
  const bool agc_dcb=thread_agc_dcb || (boundary_agc_dcb && compute_retry_eligible);
  const bool draw_agc_dcb=(thread_agc_dcb || boundary_agc_dcb) && draw_retry_eligible;
  const bool boundary_guard=packet_boundary && reason==CancelReason::ProcessCommandsDirectGuardRestore;
  const bool guard_restore=boundary_guard || reason==CancelReason::ThreadRunDirectGuardRestore;
  // Every other named served command (fault windows, private and SetFlip effects, runtime allocation, EOP label repair) only
  // invalidates the selection: it is recaptured like an unmap. Fault windows publish GPU bytes, so they follow the ReadMemory rule.
  // ProcessCommands/ThreadRun pairs alternate in this range, ThreadRun odd.
  static_assert(uint8_t(CancelReason::ProcessCommandsFaultWindowAsync)%2==0 && uint8_t(CancelReason::ThreadRunSetFlipMapNamedFlexible)-uint8_t(CancelReason::ProcessCommandsFaultWindowAsync)==27);
  const auto raw=uint8_t(reason);
  const bool command=raw>=uint8_t(CancelReason::ProcessCommandsFaultWindowAsync) && raw<=uint8_t(CancelReason::ThreadRunSetFlipMapNamedFlexible) &&
                     reason!=CancelReason::ProcessCommandsUnmapMemory && reason!=CancelReason::ThreadRunUnmapMemory &&
                     reason!=CancelReason::ProcessCommandsSetFlipAgcDcb && reason!=CancelReason::ThreadRunSetFlipAgcDcb &&
                     raw>=uint8_t(CancelReason::ProcessCommandsPrivateMemoryEffect) && ((raw&1) || packet_boundary);
  const bool recapture=unmap || video || draw_agc_dcb || guard_restore || command;
  if(Graphics::GuestGpu::IsGpuThread() && (recapture || agc_dcb) &&
     (compute_retry_eligible || (recapture && draw_retry_eligible)) && consumer &&
     (phase==Phase::Ready || phase==Phase::Retiring ||
      (phase==Phase::Selecting && tick==0 && thread_agc_dcb && compute_retry_eligible) ||
      (phase==Phase::Submit && tick==0 && ((unmap && compute_retry_eligible) || (draw_agc_dcb && thread_agc_dcb)))) &&
     !copying.load(std::memory_order_acquire)) {
   const auto interrupted=video ? (boundary_video ? InterruptedPacketBoundaryAvPlayerFrame : InterruptedAvPlayerFrame) :
                          unmap ? (boundary_unmap ? InterruptedPacketBoundaryUnmap : InterruptedUnmap) :
                          guard_restore ? (boundary_guard ? InterruptedPacketBoundaryDirectGuardRestore : InterruptedDirectGuardRestore) :
                          command ? uint8_t(InterruptedCommand|raw) :
                          boundary_agc_dcb && draw_agc_dcb ? InterruptedPacketBoundaryDrawAgcDcb :
                          draw_agc_dcb ? InterruptedDrawAgcDcb : InterruptedAgcDcb;
   uint8_t expected=0;
   const bool applied=encoded_state.compare_exchange_strong(expected,interrupted,std::memory_order_acq_rel,std::memory_order_acquire);
   if(applied || expected==interrupted) {
    if(boundary_agc_dcb && compute_retry_eligible && Graphics::PerfStats::BindProfEnabled())
     std::fputs("GUEST_COMPUTE_INTERRUPT cause=packet_boundary_agc_dcb\n",stderr);
    return false;
   }
   const bool interrupted_by_video=expected==InterruptedAvPlayerFrame || expected==InterruptedPacketBoundaryAvPlayerFrame;
   // Guard restoration takes precedence over video and retains its stricter AGC policy.
   if(guard_restore && interrupted_by_video) {
    if(!video_with_agc_dcb && encoded_state.compare_exchange_strong(expected,interrupted,std::memory_order_acq_rel,std::memory_order_acquire)) return false;
   }
   else if(recapture && IsRecapture(expected)) { return false; }
   // A ReadMemory recapture crosses an AGC command as an unmap does.
   else if(agc_dcb && compute_retry_eligible &&
           (expected==InterruptedUnmap || expected==InterruptedPacketBoundaryUnmap || expected==InterruptedReadMemory || expected==InterruptedPacketBoundaryReadMemory || IsCommandRecapture(expected))) {
    if(Graphics::PerfStats::BindProfEnabled()) std::fputs("GUEST_COMPUTE_RECAPTURE cause=agc_dcb_after_unmap\n",stderr);
    return false;
   }
   else if((unmap || command) && expected==InterruptedAgcDcb && encoded_state.compare_exchange_strong(expected,interrupted,std::memory_order_acq_rel,std::memory_order_acquire)) {
    if(Graphics::PerfStats::BindProfEnabled()) std::fputs("GUEST_COMPUTE_RECAPTURE cause=unmap_after_agc_dcb\n",stderr);
    return false;
   }
   else if((agc_dcb && interrupted_by_video) || (video && expected==InterruptedAgcDcb &&
           encoded_state.compare_exchange_strong(expected,interrupted,std::memory_order_acq_rel,std::memory_order_acquire))) {
    video_with_agc_dcb=true;
    return false;
   }
  }
  Cancel(reason);
  return false;
 }
bool GpuCodePreparation::ReadmitAgcDcb(std::chrono::steady_clock::time_point now) noexcept {
  // A second SetFlip can arrive while the scheduler still owns the readmitted selection.
  const bool can_readmit=phase==Phase::Ready || phase==Phase::Retiring || (phase==Phase::Selecting && tick==0);
  if(!Graphics::GuestGpu::IsGpuThread() || !compute_retry_eligible || !consumer || !can_readmit || copying.load(std::memory_order_acquire) || now>=deadline) return false;
  uint8_t expected=InterruptedAgcDcb;
  if(!encoded_state.compare_exchange_strong(expected,0,std::memory_order_acq_rel,std::memory_order_acquire)) return false;
  // The scheduler still owns any fence associated with the previous tick.
  phase=Phase::Selecting;tick=0;return true;
 }
} // namespace Libs::LibKernel::Memory

namespace Libs::Graphics {

static thread_local CommandProcessor* g_current_processor = nullptr;
static thread_local Pm4Execution*     g_current_execution = nullptr;
static thread_local std::span<const uint32_t> g_current_packet;
// Also set on the CP pipeline back thread, which has no g_gpu_state.
static thread_local bool              g_gpu_thread        = false;
static thread_local GuestGpu*         g_gpu_state         = nullptr;
static thread_local bool              g_in_packet_handler = false; // KYTY_WRITTEN_SYNC_DEFER scope
static thread_local auto g_runtime_unmap_deadline = std::chrono::steady_clock::time_point::max();

// DirectGuestBits bit 8: the CP's scalar guest memory in place, as on x86. Refused (the current path then decides)
// while a publication, host copy or occlusion dump is queued (x86 runs them before
// the label), a scope or code capture is live, the GPU itself reaches guest memory (host import, readback queue,
// external producer), or a cache holds GPU-only bytes over these bytes: no read watch is relied upon. Nullopt: admitted.
// DirectGuestOrderRefusal is its address-free part (publications, scope, import), also used by bit 128 ACQUIRE_MEM.
static std::optional<PerfStats::Counter> DirectGuestOrderRefusal(RenderContext& renderer) {
	using C = PerfStats::Counter;
	auto& scheduler = renderer.GetCommandScheduler();
	if (scheduler.HasPendingPriorityOperations() || !RecorderHostCopy::NonePending() || renderer.GetOcclusionQueries().HasPendingDumps()) return C::DirectScalarPublication;
	if (!GuestGpu::IsGpuThread() || CpPipeline::IsBackThread() || CommandScheduler::InDeferredOperation() || RenderContextLock::HeldBySelf() ||
	    renderer.GuestComputeOwner() || renderer.HasGuestDrawTargets() || renderer.HasRetainedGuestImages() ||
	    scheduler.GpuCodePreparing() || scheduler.GpuCodeConsumer() != nullptr || PageManager::DeferringProtect()) return C::DirectScalarScope;
	const auto& graphics = scheduler.Graphics();
	if (graphics.host_memory_import_enabled || graphics.readback_queue || graphics.queue_has_external_producer) return C::DirectScalarImport;
	return std::nullopt;
}
static std::optional<PerfStats::Counter> DirectGuestScalarRefusal(RenderContext& renderer, uint64_t address, uint32_t width, uint64_t size = 0) {
	using C = PerfStats::Counter;
	using S = LibKernel::Memory::DirectCpuStatus;
	if (size == 0) size = width; // WRITE_DATA block: aligned on its dwords, clean over all its bytes
	if (address % width != 0) return C::DirectScalarAlign;
	if (const auto refusal = DirectGuestOrderRefusal(renderer)) return refusal;
	CpPipeline::Drain();
	// The direct path's refusals are not the caller's: kept out of its record.
	LibKernel::Memory::GpuCodeRefusal      own {};
	LibKernel::Memory::GpuCodeRefusalScope scope(own);
	auto clean = renderer.GetTextureCache().TryGpuCodeClean(address, size, nullptr, /*clean_registered=*/true);
	if (clean == S::Ready) clean = renderer.GetBufferCache().TryGpuCodeClean(address, size, /*clean_registered=*/true);
	if (clean != S::Ready) return C::DirectScalarDirty;
	return std::nullopt;
}

// DirectGuestBits bit 128 counters of one kind (PERF direct_cpmem).
struct DirectStoreCounters {
	PerfStats::Counter served, admitted, words, order, dirty, view, fault, consumed;
};
static constexpr DirectStoreCounters DirectWriteCounters {PerfStats::Counter::DirectWriteServed, PerfStats::Counter::DirectWriteAdmitted,
                                                          PerfStats::Counter::DirectWriteWords, PerfStats::Counter::DirectWriteOrder,
                                                          PerfStats::Counter::DirectWriteDirty, PerfStats::Counter::DirectWriteView,
                                                          PerfStats::Counter::DirectWriteFault, PerfStats::Counter::DirectWriteConsumed};

// DirectGuestBits bit 128: a scalar stored as x86 writes it when the CP reads the packet, with no retirement, no
// exclusive authority and no Commit. The caller holds a lease of the bytes (the PM4 prefix transaction or a Write lease):
// a VM mutation over them refuses meanwhile. Stored only when the bytes have one CPU view (the store fires the protection
// of its own view only), cover no word of this root the CP can still read (the current packet or after it; the cursor
// only advances, so consumed words are never read again by this root's stream), no cache is registered on them, and
// every bit 8 condition holds (no queued label or publication, no scope or capture, no import, no GPU-only bytes).
// Words already consumed are stored as the Commit path does (counted in consumed, a subset of served).
// One store-release under E shared; a fault writes nothing and the current path runs. WriteGuestDirect stores nothing in this
// build (Common::GuestMemory), so the current path always runs.
static bool StoreGuestScalarDirect(RenderContext& renderer, const DirectStoreCounters& c, uint64_t address, uint32_t width,
                                   std::span<const LibKernel::Memory::DirectCpuAlias> aliases, bool live_words, bool consumed_words,
                                   const std::function<uint64_t()>& value, std::chrono::steady_clock::time_point* publication=nullptr) {
#if defined(KYTY_FEX_GUEST)
	if (aliases.size() != 1) {
		PerfStats::Add(c.view, 1);
		return false;
	}
	// Acquire already refused these (pm4_prefix.allowed.unconsumed): a witness, expected at 0.
	if (live_words) { PerfStats::Add(c.words, 1); return false; }
	if (const auto refusal = DirectGuestScalarRefusal(renderer, address, width)) {
		PerfStats::Add(*refusal == PerfStats::Counter::DirectScalarDirty ? c.dirty : c.order, 1);
		return false;
	}
	if (renderer.GetBufferCache().IsRegionRegistered(address, width) || renderer.GetTextureCache().IsRegionRegistered(address, width)) {
		PerfStats::Add(c.view, 1);
		return false;
	}
	const auto stored = Loader::FexGuest::WriteGuestDirect(address, value(), width);
	if (stored != Loader::FexGuest::DirectGuestWrite::Served) {
		PerfStats::Add(stored == Loader::FexGuest::DirectGuestWrite::Fault ? c.fault : c.view, 1);
		return false;
	}
	if (publication) *publication=std::chrono::steady_clock::now();
	NoteGuestStore(address, width); // The store advances the global stream-store epoch.
	PerfStats::Add(c.served, 1);
	if (consumed_words) PerfStats::Add(c.consumed, 1);
	return true;
#else
	return false;
#endif
}

// Bit 8 reads: two equal, unfaulted copies through the guest view. False: the current read decides (always, in this build:
// ReadGuestDirect copies nothing, see Common::GuestMemory).
static bool ReadGuestScalarDirect(RenderContext& renderer, uint64_t address, uint32_t* words, uint32_t width) {
	if (!Common::GuestMemory::DirectGuestScalar()) return false;
	if (DirectGuestScalarRefusal(renderer, address, width)) {
		PerfStats::Add(PerfStats::Counter::DirectReadRefused, 1);
		return false;
	}
#if defined(KYTY_FEX_GUEST)
	// One CPU view only: the clean check and the watches are per view, an alias a cache holds would be read stale.
	LibKernel::Memory::GpuCodeRefusal      own {};
	LibKernel::Memory::GpuCodeRefusalScope scope(own);
	LibKernel::Memory::DirectCpuLease         lease;
	const auto access = width == 8 ? LibKernel::Memory::DirectCpuAccess::Read64 : LibKernel::Memory::DirectCpuAccess::Read32;
	const auto acquired = LibKernel::Memory::AcquireDirectCpu(address, access, lease);
	if (acquired != LibKernel::Memory::DirectCpuStatus::Ready || lease.Aliases().size() != 1) {
		PerfStats::Add(PerfStats::Counter::DirectReadRefused, 1);
		return false;
	}
	const auto read = Loader::FexGuest::ReadGuestDirect(8u, address, {words, width / 4u});
	if (read == Loader::FexGuest::DirectGuestRead::Served) return true;
	if (read != Loader::FexGuest::DirectGuestRead::Off) PerfStats::Add(PerfStats::Counter::DirectReadFault, 1);
#endif
	return false;
}

// KYTY_EOP_AT_GPU=1 (default 0): RELEASE_MEM labels reach guest memory when the host GPU has
// completed the work recorded before the packet, in stream order, instead of when the command
// processor reads the packet. The label write joins the interrupt in one priority operation of the
// command scheduler, whose single runner takes them in queue order once the master semaphore
// reached the packet's tick: delivery order = release order, one write per release (no merge).
// Until then the label is "pending": GPU-side readers keep today's view (label written at release)
// through the pending table: command-processor reads (WAIT_REG_MEM, COND_EXEC, branch, predication)
// and buffer-cache uploads of guest memory overlay the pending bytes, so the front never waits for
// its own end of pipe and later recorded work still sees the label. Labels on GPU-modified pages
// keep the immediate GPU-owned path (a guest sees them only through a readback, which waits for
// this point of the command stream). Timestamp labels (data_sel 3) keep the reference clock read
// with the packet, as with 0: only their delivery waits for completion (KYTY_GPU_CLOCK=host: they
// get the host GPU's time, see HostGpuClock).
// =2 (verify): labels are written immediately as with 0; the pending table and the completion
// operations run as with 1 and check the delivery order, that the label bytes reached memory, and
// that overlays agree with memory. Counters: "PERF eop" lines (KYTY_PERF_STATS=1).
namespace {

// EopAtGpu::WithdrawTitleDefault: the title list's EOP mode is off, its import being unavailable.
std::atomic<bool> g_eop_withdrawn {false};

int EopAtGpuMode() {
	static const int mode = [] {
		const char* value = std::getenv("KYTY_EOP_AT_GPU");
		return value != nullptr ? static_cast<int>(std::strtol(value, nullptr, 10)) : 0;
	}();
	return g_eop_withdrawn.load(std::memory_order_relaxed) ? 0 : mode;
}

// KYTY_EOP_AT_GPU_FLUSH=1 (with KYTY_EOP_AT_GPU=1, default 0): submit the command buffer after
// each deferred label, so the guest does not wait for the end of the slice to see it.
bool EopFlushEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_EOP_AT_GPU_FLUSH");
		return value != nullptr && std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

// KYTY_FLIP_GC=1 (default 0): age the caches at flips when no suspend point came since the previous
// flip (FlipGcPolicy). Off by default: a title with irregular suspend points (several in one flip
// interval, none in the next) would age its caches faster than today.
static bool FlipGcEnabled() {
	static const bool enabled = [] {
		const char* value = std::getenv("KYTY_FLIP_GC");
		return value != nullptr && std::strcmp(value, "0") != 0;
	}();
	return enabled;
}

uint64_t EopNowNs() {
	return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
	                                 std::chrono::steady_clock::now().time_since_epoch())
	                                 .count());
}

struct EopStats {
	std::atomic<uint64_t> deferred {0};       // labels written at completion
	std::atomic<uint64_t> gpu_owned {0};      // labels kept on the immediate GPU-owned path
	std::atomic<uint64_t> gds {0};            // GDS labels (drained, then written)
	std::atomic<uint64_t> interrupts {0};
	std::atomic<uint64_t> fixups {0};         // completions that found the bytes GPU-owned
	std::atomic<uint64_t> fallback {0};       // completions outside the backing, rewritten by the GPU thread
	std::atomic<uint64_t> latency_ns {0};     // packet to label delivery
	std::atomic<uint64_t> latency_max_ns {0};
	std::atomic<uint64_t> front_reads {0};    // front reads that hit a pending label
	std::atomic<uint64_t> front_passes {0};   // ... WAIT_REG_MEM that passed only because of it
	std::atomic<uint64_t> upload_overlays {0}; // buffer uploads that covered a pending label
	std::atomic<uint64_t> order_errors {0};   // delivery order differs from release order
	std::atomic<uint64_t> value_errors {0};   // label bytes not in memory after delivery
	std::atomic<uint64_t> overlay_diffs {0};  // verify: overlay and memory disagree
	std::atomic<uint64_t> overwritten {0};    // verify: guest rewrote the label before completion
	std::atomic<uint64_t> checked {0};        // completions checked
	std::atomic<uint64_t> host_clock {0};     // KYTY_GPU_CLOCK=host: timestamps with the host GPU's time
	std::atomic<uint64_t> packet_clock {0};   // ... and with the packet's (no free query)
};

EopStats g_eop_stats;

void NoteLatency(uint64_t released_ns) {
	const auto latency = EopNowNs() - released_ns;
	g_eop_stats.latency_ns.fetch_add(latency, std::memory_order_relaxed);
	auto max = g_eop_stats.latency_max_ns.load(std::memory_order_relaxed);
	while (latency > max && !g_eop_stats.latency_max_ns.compare_exchange_weak(max, latency, std::memory_order_relaxed)) {
	}
}

// Keep each release until delivery/repair; only bytes not replaced by newer releases apply.
// Retain completed coverage newer than the oldest pending release/repair that can need it.
class PendingLabels {
public:
	uint64_t Add(uint64_t address, uint32_t size, uint64_t value, bool pending) {
		std::lock_guard lock(m_mutex);
		NoteGuestStore(address, size); // KYTY_STREAM_REUSE: copies overlay pending labels
		if (m_entries.size() > 4096) {
			uint64_t oldest_pending = m_seq + 1;
			for (const auto& [base, entry] : m_entries) {
				if (entry.pending != 0) {
					oldest_pending = std::min(oldest_pending, entry.latest);
				}
			}
			std::erase_if(m_entries, [oldest_pending](const auto& item) {
				return item.second.pending == 0 && item.second.latest < oldest_pending;
			});
		}
		const auto seq = ++m_seq;
		m_entries.emplace(address, Entry {value, seq, size, pending ? 1u : 0u});
		if (pending) {
			m_pending.fetch_add(1, std::memory_order_release);
		}
		return seq;
	}

	void Delivered(uint64_t address, uint64_t seq) {
		std::lock_guard lock(m_mutex);
		const auto [begin, end] = m_entries.equal_range(address);
		uint32_t size = sizeof(uint64_t);
		for (auto it = begin; it != end; ++it) size = std::max(size, it->second.size);
		NoteGuestStore(address, size); // after the label store (backing or plain)
		for (auto it = begin; it != end; ++it) {
			if (it->second.latest == seq && it->second.pending != 0) {
				it->second.pending = 0;
				m_pending.fetch_sub(1, std::memory_order_release);
				break;
			}
		}
	}

	[[nodiscard]] bool AnyPending() const noexcept { return m_pending.load(std::memory_order_acquire) != 0; }

	// A pending label overlaps [address, address + size).
	[[nodiscard]] bool HasPending(uint64_t address, uint64_t size) {
		if (!AnyPending()) {
			return false;
		}
		std::lock_guard lock(m_mutex);
		bool            hit = false;
		ForEachPending(address, size, [&hit](uint64_t, const Entry&) { hit = true; });
		return hit;
	}

	void Ranges(uint64_t address, uint64_t size, std::vector<std::pair<uint64_t, uint32_t>>& out) {
		if (!AnyPending()) {
			return;
		}
		std::lock_guard lock(m_mutex);
		ForEachPending(address, size, [&out](uint64_t base, const Entry& entry) { out.emplace_back(base, entry.size); });
	}

	// Overlays the pending label bytes on `bytes`, a copy of guest memory [address, address + size).
	[[nodiscard]] bool Overlay(uint64_t address, uint64_t size, uint8_t* bytes) {
		if (!AnyPending()) {
			return false;
		}
		bool            hit = false;
		std::lock_guard lock(m_mutex);
		ForEachPending(address, size, [&](uint64_t base, const Entry& entry) {
			const auto mask  = UnreplacedMask(base, entry.size, entry.latest);
			const auto begin = std::max(base, address);
			const auto end   = std::min(base + entry.size, address + size);
			for (auto byte = begin; byte < end; byte++) {
				if ((mask & (1u << (byte - base))) != 0) {
					bytes[byte - address] = static_cast<uint8_t>(entry.value >> (8u * (byte - base)));
					hit = true;
				}
			}
		});
		return hit;
	}

	// GPU thread: Add and repair writes are serialized here. Keep this release pending
	// until its repair writes finish, then retire it with Delivered(address, seq).
	[[nodiscard]] uint8_t RepairMask(uint64_t address, uint32_t size, uint64_t seq) {
		std::lock_guard lock(m_mutex);
		return UnreplacedMask(address, size, seq);
	}

private:
	[[nodiscard]] uint8_t UnreplacedMask(uint64_t address, uint32_t size, uint64_t seq) {
		uint8_t mask = static_cast<uint8_t>((1u << size) - 1u);
		for (auto it = m_entries.lower_bound(address >= 7 ? address - 7 : 0);
		     it != m_entries.end() && it->first < address + size; ++it) {
			if (it->second.latest <= seq) {
				continue;
			}
			const auto begin = std::max(address, it->first);
			const auto end   = std::min(address + size, it->first + it->second.size);
			for (auto byte = begin; byte < end; byte++) {
				mask &= static_cast<uint8_t>(~(1u << (byte - address)));
			}
		}
		return mask;
	}

	struct Entry {
		uint64_t value   = 0;
		uint64_t latest  = 0;
		uint32_t size    = 0;
		uint32_t pending = 0;
	};

	template <typename Func>
	void ForEachPending(uint64_t address, uint64_t size, Func&& func) {
		// Labels are at most 8 bytes: one that starts up to 7 bytes before the range can overlap it.
		for (auto it = m_entries.lower_bound(address >= 7 ? address - 7 : 0);
		     it != m_entries.end() && it->first < address + size; ++it) {
			if (it->second.pending != 0 && it->first + it->second.size > address) {
				func(it->first, it->second);
			}
		}
	}

	std::mutex                    m_mutex;
	std::multimap<uint64_t, Entry> m_entries;
	std::atomic<uint32_t>         m_pending {0};
	uint64_t                      m_seq = 0;
};

PendingLabels         g_pending_labels;
std::atomic<uint64_t> g_eop_next_order {0}; // release order (GPU thread)
uint64_t              g_eop_delivered_order = 0; // delivery order (priority runner only)

void CheckOrder(uint64_t order) {
	if (order != g_eop_delivered_order) {
		g_eop_stats.order_errors.fetch_add(1, std::memory_order_relaxed);
	}
	g_eop_delivered_order = order + 1;
}

// Front read of a value that may be a pending label (WAIT_REG_MEM, COND_EXEC, branch, predication).
template <typename T>
T ReadFrontValue(const volatile T* address, bool* from_pending) {
	T value       = *address;
	*from_pending = false;
	if (EopAtGpuMode() == 0 || !g_pending_labels.AnyPending()) {
		return value;
	}
	uint8_t bytes[sizeof(T)];
	std::memcpy(bytes, &value, sizeof(T));
	if (g_pending_labels.Overlay(reinterpret_cast<uint64_t>(address), sizeof(T), bytes)) {
		T pending_value {};
		std::memcpy(&pending_value, bytes, sizeof(T));
		*from_pending = true;
		g_eop_stats.front_reads.fetch_add(1, std::memory_order_relaxed);
		if (EopAtGpuMode() == 2) {
			// The label is already in memory: the overlay must agree unless the guest rewrote it.
			if (pending_value != value) {
				g_eop_stats.overlay_diffs.fetch_add(1, std::memory_order_relaxed);
			}
			return value;
		}
		return pending_value;
	}
	return value;
}

} // namespace

namespace EopAtGpu {

void PendingRanges(uint64_t address, uint64_t size, std::vector<std::pair<uint64_t, uint32_t>>& out) noexcept {
	if (EopAtGpuMode() != 1) {
		return;
	}
	g_pending_labels.Ranges(address, size, out);
}

bool OverlayPending(uint64_t address, void* bytes, uint64_t size) noexcept {
	if (EopAtGpuMode() == 0 || !g_pending_labels.AnyPending()) {
		return false;
	}
	if (EopAtGpuMode() == 2) {
		if (size <= 64) {
			uint8_t copy[64];
			std::memcpy(copy, bytes, size);
			if (g_pending_labels.Overlay(address, size, copy)) {
				g_eop_stats.upload_overlays.fetch_add(1, std::memory_order_relaxed);
				if (std::memcmp(copy, bytes, size) != 0) {
					g_eop_stats.overlay_diffs.fetch_add(1, std::memory_order_relaxed);
				}
			}
		} else if (g_pending_labels.HasPending(address, size)) {
			g_eop_stats.upload_overlays.fetch_add(1, std::memory_order_relaxed);
		}
		return false;
	}
	if (g_pending_labels.Overlay(address, size, static_cast<uint8_t*>(bytes))) {
		g_eop_stats.upload_overlays.fetch_add(1, std::memory_order_relaxed);
		return true;
	}
	return false;
}

uint32_t ReadFront32(const volatile uint32_t* address) noexcept {
	bool from_pending = false;
	return ReadFrontValue<uint32_t>(address, &from_pending);
}

uint64_t ReadFront64(const volatile uint64_t* address) noexcept {
	bool from_pending = false;
	return ReadFrontValue<uint64_t>(address, &from_pending);
}

bool Enabled() noexcept {
	return EopAtGpuMode() != 0;
}

bool WithdrawTitleDefault() noexcept {
	if (std::getenv("KYTY_EOP_AT_GPU_FROM_TITLE") == nullptr) {
		return false;
	}
	g_eop_withdrawn.store(true, std::memory_order_relaxed);
	return true;
}

void Report(double seconds) {
	if (EopAtGpuMode() == 0 || seconds <= 0.0) {
		return;
	}
	auto&      st       = g_eop_stats;
	const auto take     = [](std::atomic<uint64_t>& a) { return a.exchange(0, std::memory_order_relaxed); };
	const auto deferred = take(st.deferred);
	const auto latency  = take(st.latency_ns);
	const auto checked  = take(st.checked);
	std::printf("PERF eop %.1fs mode=%d: deferred=%.0f/s gpu_owned=%.0f/s gds=%" PRIu64 " interrupts=%.0f/s"
	            " latency=%.3fms(max %.2fms) fixups=%" PRIu64 " fallback=%" PRIu64 " front=%" PRIu64
	            "(passes %" PRIu64 ") uploads=%" PRIu64 " check: checked=%" PRIu64 " order_err=%" PRIu64
	            " value_err=%" PRIu64 " overlay_diff=%" PRIu64 " overwritten=%" PRIu64 " clock: host=%.0f/s packet=%" PRIu64 "\n",
	            seconds, EopAtGpuMode(), static_cast<double>(deferred) / seconds,
	            static_cast<double>(take(st.gpu_owned)) / seconds, take(st.gds),
	            static_cast<double>(take(st.interrupts)) / seconds,
	            checked != 0 ? static_cast<double>(latency) / 1e6 / static_cast<double>(checked) : 0.0,
	            static_cast<double>(take(st.latency_max_ns)) / 1e6, take(st.fixups), take(st.fallback),
	            take(st.front_reads), take(st.front_passes), take(st.upload_overlays), checked,
	            take(st.order_errors), take(st.value_errors), take(st.overlay_diffs), take(st.overwritten),
	            static_cast<double>(take(st.host_clock)) / seconds, take(st.packet_clock));
}

} // namespace EopAtGpu

GuestGpu::GuestGpu(RenderContext& renderer): m_renderer(renderer) {
	EXIT_NOT_IMPLEMENTED(!Common::Thread::IsMainThread());
	m_gfx_cp = std::make_unique<CommandProcessor>(renderer, 0);
	if (Common::GuestMemory::base != 0) m_gfx_cp->Reset();
#if defined(KYTY_FEX_GUEST)
 m_processing=true; // WaitForIdle must include the bootstrap retired before the queue loop.
#endif
	// Translation recurses along the shader's structure: give it the same room on every host
	// (default thread stacks are 1 MiB on Windows, 512 KiB on macOS, 8 MiB on Linux).
	m_thread = std::jthread([this] { Common::RunWithStack(size_t {64} << 20u, ThreadRun, this); });
}

GuestGpu::~GuestGpu() {
	Shutdown();
}

void GuestGpu::Shutdown() {
	std::lock_guard shutdown_lock(m_shutdown_mutex);
	if (m_shutdown_complete) {
		return;
	}
	{
		Common::LockGuard lock(m_queue_mutex);
		m_accepting = false;
		m_stopping  = true;
		m_work_available.SignalAll();
	}
	if (m_thread.joinable()) {
		m_thread.join();
	}
	m_shutdown_complete = true;
}

bool GuestGpu::IsStopping() {
	Common::LockGuard lock(m_queue_mutex);
	return m_stopping;
}

bool GuestGpu::TrySendCommand(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin,uint64_t address,uint64_t size,bool fault_service,bool revalidates) {
	if (!command) return false;
	if (IsGpuThread()) { command(); return true; }
	Common::LockGuard lock(m_queue_mutex);
	if (!m_accepting) return false;
	m_commands.push_back({std::move(command),origin,address,size,fault_service,nullptr,revalidates});
	if (origin==LibKernel::Memory::CommandOriginGuest::SetFlipAgcDcb) LibKernel::Memory::g_set_flip_cp_phase.store("queued",std::memory_order_release);
	m_pending_commands.fetch_add(1,std::memory_order_release);
	m_work_available.Signal();
	return true;
}
bool GuestGpu::TrySendCommandSync(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin,uint64_t address,uint64_t size,bool fault_service,bool revalidates) {
	if (!command) return false;
	if (IsGpuThread()) { command(); return true; }
	std::binary_semaphore done{0};
	if (!TrySendCommand([operation=std::move(command),&done]() mutable { operation(); done.release(); },origin,address,size,fault_service,revalidates)) return false;
	done.acquire();
	return true;
}
bool GuestGpu::TrySendCommandSyncYieldingEpoch(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin,bool& withdrawn,bool revalidates) {
	withdrawn=false;
	if (!command) return false;
	if (IsGpuThread()) { command(); return true; }
	struct Request { std::atomic<bool> claimed{false}; std::binary_semaphore done{0}; };
	const auto request=std::make_shared<Request>();
	// Read before the send: a loop refused E from now on runs while this command is queued.
	const auto before=m_inplace_epoch_busy.load(std::memory_order_acquire);
	{
		Common::LockGuard lock(m_queue_mutex);
		if (!m_accepting) return false;
		// Whoever claims first wins: the GPU thread runs the operation, or the sender withdraws it and the GPU thread drops it.
		m_commands.push_back({[operation=std::move(command),request]() mutable { if (request->claimed.exchange(true,std::memory_order_acq_rel)) return; operation(); request->done.release(); },origin,0,0,false,std::shared_ptr<const std::atomic<bool>>(request,&request->claimed),revalidates});
		m_pending_commands.fetch_add(1,std::memory_order_release);
		m_work_available.Signal();
	}
	while (!request->done.try_acquire_for(std::chrono::milliseconds(1))) {
		if (m_inplace_epoch_busy.load(std::memory_order_acquire)!=before && !request->claimed.exchange(true,std::memory_order_acq_rel)) { withdrawn=true; return false; }
	}
	return true;
}
bool GuestGpu::TrySendCommandSyncUntil(Common::UniqueFunction<bool>&& command, std::chrono::steady_clock::time_point deadline) {
	if (!command || IsGpuThread()) return false;
	struct Request {
		std::binary_semaphore done {0};
		std::exception_ptr error;
		bool completed = false;
	};
	const auto request = std::make_shared<Request>();
	{
		while (!m_queue_mutex.TryLock()) {
			if (std::chrono::steady_clock::now() >= deadline) return false;
			std::this_thread::yield();
		}
		const auto unlock = [](Common::Mutex* held) { held->Unlock(); };
		const std::unique_ptr<Common::Mutex, decltype(unlock)> queue(&m_queue_mutex, unlock);
		if (std::chrono::steady_clock::now() >= deadline) return false;
		if (!TrySendCommand([operation=std::move(command),request,deadline]() mutable {
			if (std::chrono::steady_clock::now() < deadline) {
				try {
					request->completed = operation();
				} catch (...) {
					request->error = std::current_exception();
				}
			}
			request->done.release();
		})) return false;
	}
	while (!request->done.try_acquire_until(deadline)) {
		if (std::chrono::steady_clock::now() >= deadline) return false;
	}
	if (std::chrono::steady_clock::now() >= deadline) return false;
	if (request->error) std::rethrow_exception(request->error);
	return request->completed;
}

void GuestGpu::SendCommand(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin,uint64_t address,uint64_t size) {
	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	{
		Common::LockGuard lock(m_queue_mutex);
		EXIT_IF(!m_accepting);
		m_commands.push_back({std::move(command),origin,address,size});
		m_pending_commands.fetch_add(1, std::memory_order_release);
		m_work_available.Signal();
	}
	// A GPU thread waiting for a flip slot runs the command now. Outside m_queue_mutex: the flip
	// queue takes its own mutex first, then this one (Wake).
	if (m_renderer.HasVideoOut()) {
		m_renderer.GetVideoOut().NotifyGpuCommandQueued();
	}
}

void GuestGpu::Wake() {
	Common::LockGuard lock(m_queue_mutex);
	m_wake_pending = true;
	m_work_available.Signal();
}

bool GuestGpu::TryWake(uint64_t release_ticket) {
	if (!m_queue_mutex.TryLock()) return false;
	const bool wake = !release_ticket || release_ticket == m_cp_release_ticket;
	if (wake) {
		if (release_ticket) m_cp_release_signaled = true;
		else m_wake_pending = true;
		m_work_available.Signal();
	}
	m_queue_mutex.Unlock();
	return wake;
}

bool GuestGpu::PublishRetainedForTakeBack() {
	// The indirect group and the continuation probe of the current PM4 slice keep their own state: they publish at its end.
	// A resident pair publishes first at a command boundary (its bindings are reset): the retained writer then waits too.
	if (!g_gpu_state || (g_current_execution && (g_current_execution->m_indirect_compute_group || g_current_execution->m_compute_continuation_probe)) ||
	    g_gpu_state->m_renderer.GetRenderExecutor().HasResidentGuestComputePair()) return false;
	if (g_gpu_state->m_parked_guest_compute_submit) g_gpu_state->PublishParkedGuestCompute();
	else (void)g_gpu_state->m_renderer.PublishRetainedGuestImage();
	return true;
}

void GuestGpu::PublishParkedGuestCompute() {
	if (const auto submit = std::exchange(m_parked_guest_compute_submit, 0); submit != 0) {
		if (PerfStats::BindProfEnabled()) std::fprintf(stderr,"GUEST_COMPUTE_RETAINED_PARK_FALLBACK submit=%" PRIu64 "\n",submit);
		(void)m_renderer.PublishRetainedGuestImage();
	}
}

// A read recapture by consumer and by producer. Not reached: its callers run it only when CancelGpuCodePreparation returns
// true, which it never does.
static void NoteReadRecapture(PerfStats::Counter consumer,LibKernel::Memory::CommandOriginGuest origin,bool fault_service,uint64_t size) {
	using LibKernel::Memory::CommandOriginGuest;
	PerfStats::Add(consumer, 1);
	PerfStats::Add(origin == CommandOriginGuest::RetainedImageFault ? PerfStats::Counter::ResidentReadTargeted
	               : origin != CommandOriginGuest::ReadMemory   ? PerfStats::Counter::ResidentReadOther
	               : fault_service                            ? PerfStats::Counter::ResidentReadFault
	               : size == 0                                ? PerfStats::Counter::ResidentReadWake
	                                                          : PerfStats::Counter::ResidentReadBuffer, 1);
}

void GuestGpu::ProcessCommands(const void* packet_consumer) {
	EXIT_IF(!IsGpuThread());
	if (m_pending_commands.load(std::memory_order_acquire) == 0) return;
	if (g_current_execution && g_current_execution->m_indirect_compute_group)
		g_current_execution->m_indirect_compute_group->register_packet.reset();
	CpSplitProf::Drain(CpSplitProf::Cause::Command);
	while (m_pending_commands.load(std::memory_order_acquire) != 0) {
		CommandEntry command;
		{
			Common::LockGuard lock(m_queue_mutex);
			EXIT_IF(m_commands.empty());
			command = std::move(m_commands.front());
			m_commands.pop_front();
			EXIT_IF(m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
		}
		if (command.Withdrawn()) continue; // nothing to run, no preparation to cancel
		m_renderer.GetRenderExecutor().PublishResidentGuestComputePair();
		if (command.origin!=LibKernel::Memory::CommandOriginGuest::RetainedImageFault || !m_renderer.RetainedGuestImageRange().Empty()) {
			if (PerfStats::BindProfEnabled() && g_current_execution && g_current_execution->m_compute_continuation_probe &&
			    g_current_execution->m_compute_continuation_probe->code_for_projection && !m_renderer.RetainedGuestImageRange().Empty())
				std::fputs("GUEST_COMPUTE_CHAIN_FALLBACK phase=host_command\n",stderr);
			(void)m_renderer.PublishRetainedGuestImage();
			m_parked_guest_compute_submit = 0;
			if (g_current_execution) g_current_execution->m_compute_continuation_probe.reset();
		}
		// Per command: the operation may record and submit like the back.
		CpPipeline::Drain();
		FlushBatchedUploads();
		if (command.origin==LibKernel::Memory::CommandOriginGuest::SetFlipAgcDcb) LibKernel::Memory::g_set_flip_cp_phase.store("process_commands_cancel",std::memory_order_release);
		if (m_renderer.GetCommandScheduler().CancelGpuCodePreparation(LibKernel::Memory::GpuCodeCommandCancelReason(LibKernel::Memory::GpuCodePreparation::CancelReason::ProcessCommandsCommand,command.origin),packet_consumer))
			NoteReadRecapture(PerfStats::Counter::ResidentReadCommands, command.origin, command.fault_service, command.size);
		command.operation();
	}
	// The current indirect group can only reattach both writers before resuming PM4.
	const bool partial_retained_images = m_renderer.HasPartialRetainedGuestImages();
	if (partial_retained_images) (void)m_renderer.PublishRetainedGuestImage();
	if (g_current_execution && g_current_execution->m_indirect_compute_group && !m_renderer.HasRetainedGuestImages())
		g_current_execution->AbandonIndirectComputeGroup(partial_retained_images ? "partial_images" : "host_command");
}

void GuestGpu::SendCommandSync(Common::UniqueFunction<void>&& command,LibKernel::Memory::CommandOriginGuest origin,uint64_t address,uint64_t size) {
	EXIT_IF(!command);
	if (IsGpuThread()) {
		command();
		return;
	}
	std::binary_semaphore done {0};
	SendCommand([operation = std::move(command), &done]() mutable {
		operation();
		done.release();
	},origin,address,size);
	done.acquire();
}

std::chrono::steady_clock::time_point GuestGpu::RuntimeUnmapDeadline() noexcept {
	return g_runtime_unmap_deadline;
}

LibKernel::Memory::CommandOriginGuest GuestGpu::ProcessOneRuntimeUnmap(std::chrono::steady_clock::time_point deadline, RuntimeUnmapSelection selection) {
	EXIT_IF(!IsGpuThread());
	using namespace LibKernel::Memory;
	if (m_pending_commands.load(std::memory_order_acquire) == 0) return CommandOriginGuest::Unknown;
	{
		// A withdrawn head (TrySendCommandSyncYieldingEpoch) must not hide a command this loop serves. Only this thread pops.
		Common::LockGuard lock(m_queue_mutex);
		while (!m_commands.empty() && m_commands.front().Withdrawn()) {
			m_commands.pop_front();
			EXIT_IF(m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
		}
		if (m_commands.empty()) return CommandOriginGuest::Unknown;
	}
	CommandEntry command;
	{
		Common::LockGuard lock(m_queue_mutex);
		EXIT_IF(m_commands.empty());
		const auto runtime_unmap = [selection](const CommandEntry& entry) {
			return (entry.origin == CommandOriginGuest::FreshRuntimeUnmap && selection != RuntimeUnmapSelection::ReleaseOnly) || entry.origin == CommandOriginGuest::RuntimeReleaseUnmap;
		};
		// A revalidating effect (CommandEntry::revalidates: set-flip family, AvPlayer frame, guest munmap and fixed reserve) takes the
		// memory operation lock only by a try or under the CP authority when it runs, so it cannot complete before an unmap whose
		// sender holds that lock and has already chosen its range. It reads the mapping again under that lock and its sender retries
		// on a refusal: the runtime unmap may run first. An effect that maps memory itself keeps its rank (never marked).
		const auto revalidating_effect = [](const CommandEntry& entry) { return entry.revalidates; };
		const auto& head = m_commands.front();
		if (std::chrono::steady_clock::now() >= deadline) return CommandOriginGuest::Unknown;
		auto selected = m_commands.begin();
		if (!runtime_unmap(head)) {
			// The runtime unmap's sender holds the memory operation lock, which every HLE dispatch takes under E (its return cell):
			// left behind such an effect, it waits for this loop, this loop waits for E, and the E holders wait for that lock.
			if (!revalidating_effect(head)) return CommandOriginGuest::Unknown;
			selected = std::find_if_not(std::next(m_commands.begin()), m_commands.end(), [&](const CommandEntry& entry) { return entry.Withdrawn() || revalidating_effect(entry); });
			if (selected == m_commands.end()) return CommandOriginGuest::Unknown;
			if (!runtime_unmap(*selected)) return CommandOriginGuest::Unknown;
			static std::atomic_uint logged {0};
			if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
				std::fprintf(stderr, "GUEST_RUNTIME_UNMAP_OVERTAKE origin=%u head_origin=%u position=%zu\n", unsigned(selected->origin), unsigned(head.origin), size_t(selected - m_commands.begin()));
		}
		command = std::move(*selected);
		m_commands.erase(selected);
		EXIT_IF(m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
	}
	// A fault service reads GPU bytes: it runs as in ProcessCommands, after the pipeline drain and the batched uploads.
	if (command.origin == CommandOriginGuest::ReadMemory) {
		CpPipeline::Drain();
		FlushBatchedUploads();
	}
	// Only runtime unmaps are selected here. An eligible capture may be interrupted for recapture and retain its consumer. The
	// draw's leases remain live during the publication wait.
	if (m_renderer.GetCommandScheduler().CancelGpuCodePreparation(command.origin == CommandOriginGuest::ReadMemory ? GpuCodePreparation::CancelReason::ThreadRunReadMemory : GpuCodePreparation::CancelReason::ThreadRunUnmapMemory))
		NoteReadRecapture(PerfStats::Counter::ResidentReadRuntimeUnmap, command.origin, command.fault_service, command.size);
	const auto previous=std::exchange(g_runtime_unmap_deadline,deadline);
	const auto restore=[previous](void*) { g_runtime_unmap_deadline=previous; };
	std::unique_ptr<void,decltype(restore)> restore_deadline(this,restore);
	command.operation();
	return command.origin;
}

void GuestGpu::LogRetryWitness(const char* epoch_event, const char* queue_event, const LibKernel::Memory::GpuCodeRefusal& first, const LibKernel::Memory::GpuCodeRefusal& last) {
	const auto log_epoch = [epoch_event](const char* point, const auto& sample) {
		if (!sample.site || std::string_view(sample.site) != "authority.retry.epoch_try") return;
		const auto& d = sample.details;
		std::fprintf(stderr, "%s point=%s witness_ready=%llu writer=%llx writer_hle=%llu writer_gen=%llu cp=%llx shared_count=%llu oldest_shared=%llx oldest_shared_hle=%llu oldest_shared_age_us=%llu oldest_shared_fn=%s\n",
		             epoch_event, point, (unsigned long long)d[1], (unsigned long long)d[2], (unsigned long long)d[3], (unsigned long long)d[4], (unsigned long long)d[5], (unsigned long long)d[6], (unsigned long long)d[7], (unsigned long long)d[8],
		             (unsigned long long)d[9], sample.inventory_branch ? sample.inventory_branch : "-");
	};
	log_epoch("first_witness", first);
	log_epoch("last_witness", last);
	unsigned origin = 0;
	size_t count = 0;
	char origins[96] = "-";
	const bool ready = m_queue_mutex.TryLock();
	if (ready) {
		count = m_commands.size();
		if (count != 0) origin = unsigned(m_commands.front().origin);
		// Every pending origin in queue order (w: withdrawn by a yielding sender), first 16.
		size_t used = 0, listed = 0;
		for (const auto& command : m_commands) {
			if (listed++ == 16 || used >= sizeof(origins)) break;
			const int n = std::snprintf(origins + used, sizeof(origins) - used, "%s%u%s%s", listed == 1 ? "" : ",", unsigned(command.origin), command.Withdrawn() ? "w" : "", command.revalidates ? "r" : "");
			if (n < 0) break;
			used += size_t(n);
		}
		m_queue_mutex.Unlock();
	}
	std::fprintf(stderr, "%s witness_ready=%u pending=%zu head_origin=%u origins=%s\n", queue_event, unsigned(ready), count, origin, origins);
}

void GuestGpu::Submit(std::span<const uint32_t> commands, std::shared_ptr<const void> identity_pm4) {
	if (commands.empty()) {
		return;
	}
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 0;
	submission.commands = commands;
	submission.identity_pm4 = std::move(identity_pm4);
	NoteFirstWords(submission);
	Enqueue(std::move(submission));
}

void GuestGpu::SubmitCompute(uint32_t queue, std::span<const uint32_t> commands, std::shared_ptr<const void> identity_pm4) {
	EXIT_IF(commands.empty());

	EXIT_NOT_IMPLEMENTED(queue < ComputeQueueBase || queue >= ComputeQueueBase + ComputeQueueCount);

	const auto compute_queue = queue - ComputeQueueBase;
	Submission submission;
	submission.type     = SubmissionType::Commands;
	submission.queue_id = 1 + compute_queue;
	submission.commands = commands;
	submission.identity_pm4 = std::move(identity_pm4);
	NoteFirstWords(submission);
	Enqueue(std::move(submission));
}

void GuestGpu::NoteFirstWords(Submission& submission) const {
	const auto words = submission.commands.first(std::min(submission.commands.size(), submission.first_words.size()));
	// GPU-written commands are left out: reading them here would fault on the submitting thread.
	// The tracker accepts only guest addresses; the GPU cannot have written elsewhere.
	const GuestRange range {reinterpret_cast<uint64_t>(words.data()), words.size_bytes()};
	if (Common::GuestMemory::FexDomain() ||
	    (range.Valid() && m_renderer.GetBufferCache().IsRegionGpuModified(range.address, range.size))) {
		return;
	}
	std::copy(words.begin(), words.end(), submission.first_words.begin());
	submission.first_word_count = static_cast<uint32_t>(words.size());
	submission.submitted_at     = std::chrono::steady_clock::now();
}

void GuestGpu::CheckFirstWords(const Submission& submission) {
	for (uint32_t i = 0; i < submission.first_word_count; i++) {
		const auto now = submission.commands[i];
		if (now == submission.first_words[i]) {
			continue;
		}
		if (m_changed_submissions.fetch_add(1, std::memory_order_relaxed) < 16) {
			const std::chrono::duration<double, std::milli> age = std::chrono::steady_clock::now() - submission.submitted_at;
			// A REWIND's word, patched to let the queue go on, is a legitimate change.
			LOGF("CP: submission changed before its execution: queue=%" PRIu32 " address=0x%016" PRIx64 " dw=%zu word=%" PRIu32
			     " submitted=0x%08" PRIx32 " now=0x%08" PRIx32 " first=0x%08" PRIx32 " age=%.2f ms\n",
			     submission.queue_id == 0 ? 0 : ComputeQueueBase + submission.queue_id - 1,
			     reinterpret_cast<uint64_t>(submission.commands.data()), submission.commands.size(), i,
			     submission.first_words[i], now, submission.first_words[0], age.count());
		}
		return;
	}
}

void GuestGpu::SubmitGuestRootGraphics(std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> root) {
	EXIT_IF(!root || root->Commands().empty());
	Submission submission;
	submission.type=SubmissionType::Commands; submission.queue_id=0;
	submission.commands=root->Commands(); submission.execution.RetainGuestRoot(root); submission.root=std::move(root);
	Enqueue(std::move(submission));
}
void GuestGpu::SubmitComputeGuestRoot(uint32_t queue,std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> root) {
	EXIT_IF(!root || root->Commands().empty());
	EXIT_NOT_IMPLEMENTED(!AgcDriver::GuestAcbQueueSupported(queue));
	Submission submission;
	submission.type=SubmissionType::Commands; submission.queue_id=AgcDriver::GuestAcbQueueId(queue);
	submission.commands=root->Commands(); submission.execution.RetainGuestRoot(root); submission.root=std::move(root);
	Enqueue(std::move(submission));
}
void GuestGpu::SubmitFlipPreparation(uint64_t request_id) {
	Submission submission;
	submission.type            = SubmissionType::FlipPreparation;
	submission.queue_id        = 0;
	submission.flip_request_id = request_id;
	Enqueue(std::move(submission));
}

void GuestGpu::SuspendPoint() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	// Do not hold a queue lock while waiting: asynchronous work may be needed to
	// process the preceding graphics frame. The first point returns immediately.
	m_suspend_point_ready.acquire();
	Submission submission;
	submission.type = SubmissionType::SuspendPoint;
	Enqueue(std::move(submission));
	m_done_num++;
}

int GuestGpu::GetFrameNum() const {
	return m_done_num;
}

// KYTY_COMPUTE_PREEMPT: "1" = every compute queue, "0" = off, or a comma-separated list of
// compute queue interrupt ids (0x20 = first queue of the first pipe). Bit i = compute queue i.
// Default: every queue when fault readbacks are asynchronous. With synchronous readbacks the
// guest threads wait far longer on faults when compute runs earlier (in one title -30 % frames).
static uint64_t ComputePreemptMask() {
	static std::atomic<int64_t> mask_once {Common::OnceUnset};
	const auto mask = static_cast<uint64_t>(Common::Once(mask_once, [] {
		const char* value = std::getenv("KYTY_COMPUTE_PREEMPT");
		if (value == nullptr) {
			return BufferCache::AsyncFaultReadbacks() ? ~uint64_t {0} : uint64_t {0};
		}
		uint64_t result = 0;
		for (const char* p = value; *p != '\0';) {
			char*      end = nullptr;
			const auto id  = std::strtoul(p, &end, 0);
			if (end == p) {
				break;
			}
			if (id == 1) {
				result = ~uint64_t {0};
			} else if (id >= 0x20 && id < 0x20 + 64) {
				result |= uint64_t {1} << (id - 0x20);
			}
			p = (*end == ',') ? end + 1 : end;
		}
		return result;
	}));
	return mask;
}

static bool ComputePreemptionEnabled() {
	return ComputePreemptMask() != 0;
}

bool GuestGpu::ShouldYieldToCompute(uint64_t& seen) const {
	// Async compute runs beside graphics on the real GPU. Games may pace their simulation on
	// compute end-of-pipe interrupts (one tick per interrupt), so a compute submission must not
	// wait behind a whole graphics command buffer.
	if (!ComputePreemptionEnabled()) {
		return false;
	}
	const auto enqueued = m_compute_enqueued.load(std::memory_order_acquire);
	if (enqueued == seen) {
		return false;
	}
	seen = enqueued;
	return true;
}

CommandProcessor& GuestGpu::GetProcessor(uint32_t queue_id) {
	if (queue_id == 0) {
		return *m_gfx_cp;
	}
	auto& processor = m_compute_cp[queue_id - 1];
	if (processor == nullptr) {
		processor = std::make_unique<CommandProcessor>(m_renderer, ComputeQueueBase + queue_id - 1);
	}
	return *processor;
}

void CommandProcessor::Reset() {
	m_gpu_code_selection.reset();
	m_last_direct_compute_code.reset();
	m_sh_ctx.Reset();
	m_ucfg.Reset();
	m_guest_gds_oa = {};
	m_ctx.Reset();
	m_saved_ctx.reset();
	m_index_type_and_size              = 0;
	m_index_buffer_size                = 0;
	m_index_base_addr                  = 0;
	m_num_instances                    = 1;
	m_num_instances_addr               = 0;
	m_predicate_skip                   = false;
	m_draw_indirect_args_base_addr     = 0;
	m_dispatch_indirect_args_base_addr = 0;
}

namespace {
// shortcut: a context pushed by ContextStateOperation (m_saved_ctx) is not kept; submissions are not seen to cross one.
struct SavedCpState {
	HW::Context    ctx;
	HW::UserConfig ucfg;
	HW::Shader     sh;
	uint64_t       index_base_addr                  = 0;
	uint64_t       draw_indirect_args_base_addr     = 0;
	uint64_t       dispatch_indirect_args_base_addr = 0;
	uint64_t       num_instances_addr               = 0;
	uint32_t       index_type_and_size              = 0;
	uint32_t       index_buffer_size                = 0;
	uint32_t       num_instances                    = 1;
	bool           predicate_skip                   = false;
};
static_assert(std::is_trivially_copyable_v<SavedCpState>);
} // namespace

std::vector<uint8_t> CommandProcessor::SaveState() const {
	SavedCpState state;
	// The padding bytes are saved too: zeroed, two saves of one state are equal.
	std::memset(static_cast<void*>(&state), 0, sizeof(state));
	state.ctx                              = m_ctx;
	state.ucfg                             = m_ucfg;
	state.sh                               = m_sh_ctx;
	state.index_base_addr                  = m_index_base_addr;
	state.draw_indirect_args_base_addr     = m_draw_indirect_args_base_addr;
	state.dispatch_indirect_args_base_addr = m_dispatch_indirect_args_base_addr;
	state.num_instances_addr               = m_num_instances_addr;
	state.index_type_and_size              = m_index_type_and_size;
	state.index_buffer_size                = m_index_buffer_size;
	state.num_instances                    = m_num_instances;
	state.predicate_skip                   = m_predicate_skip;
	const auto* p = reinterpret_cast<const uint8_t*>(&state);
	return {p, p + sizeof(state)};
}

bool CommandProcessor::RestoreState(std::span<const uint8_t> bytes) {
	if (bytes.size() != sizeof(SavedCpState)) return false;
	SavedCpState state;
	std::memcpy(&state, bytes.data(), sizeof(state));
	m_ctx                              = state.ctx;
	m_ucfg                             = state.ucfg;
	m_ucfg.SetGeStereoControl(0); // Older native captures stored padding at this offset.
	m_sh_ctx                           = state.sh;
	m_saved_ctx.reset();
	m_index_base_addr                  = state.index_base_addr;
	m_draw_indirect_args_base_addr     = state.draw_indirect_args_base_addr;
	m_dispatch_indirect_args_base_addr = state.dispatch_indirect_args_base_addr;
	m_num_instances_addr               = state.num_instances_addr;
	m_index_type_and_size              = state.index_type_and_size;
	m_index_buffer_size                = state.index_buffer_size;
	m_num_instances                    = state.num_instances;
	m_predicate_skip                   = state.predicate_skip;
	return true;
}

bool GuestGpu::RestoreCpState(uint32_t queue, std::span<const uint8_t> bytes) {
	if (queue != 0 && (queue < ComputeQueueBase || queue >= ComputeQueueBase + ComputeQueueCount)) return false;
	bool restored = false;
	SendCommandSync([&] { restored = GetProcessor(queue == 0 ? 0 : queue - ComputeQueueBase + 1).RestoreState(bytes); });
	return restored;
}

// Pops a pushed context, then resets the register state the operation bits name.
void CommandProcessor::ResetQueue(uint32_t op) {
	if ((op & Pm4::ResetQueueOp::PopContext) != 0 && m_saved_ctx.has_value()) {
		ApplyContextStateOperation(ContextStateOperation::Pop);
	}
	if ((op & Pm4::ResetQueueOp::CxState) != 0) {
		m_ctx.Reset();
	}
	if ((op & Pm4::ResetQueueOp::ShState) != 0) {
		m_sh_ctx.Reset();
	}
	if ((op & Pm4::ResetQueueOp::UcState) != 0) {
		m_ucfg.Reset();
		m_guest_gds_oa = {};
	}
}

void CommandProcessor::ApplyContextStateOperation(ContextStateOperation operation) {
	switch (operation) {
		case ContextStateOperation::Clear: m_ctx.Reset(); break;
		case ContextStateOperation::Push:
			EXIT_IF(m_saved_ctx.has_value());
			m_saved_ctx.emplace(m_ctx);
			break;
		case ContextStateOperation::Pop:
			EXIT_IF(!m_saved_ctx.has_value());
			m_ctx = *m_saved_ctx;
			m_saved_ctx.reset();
			break;
		case ContextStateOperation::PushClear:
			EXIT_IF(m_saved_ctx.has_value());
			m_saved_ctx.emplace(m_ctx);
			m_ctx.Reset();
			break;
	}
}

#if defined(KYTY_FEX_TEST_HOOKS)
void GuestGpu::ObtainReadBufferForTest(uint64_t address, uint64_t size) {
	SendCommandSync([this, address, size] {
		// The fixture has no submitted PM4. Bind the real graphics CP state before recording the upload.
		m_gfx_cp->BufferInit();
		(void)m_renderer.GetBufferCache().ObtainBuffer(address, size, false);
		auto& scheduler = m_renderer.GetCommandScheduler();
		m_renderer.WaitGuestScopeTick(scheduler.CurrentTick(), "watched_store_fixture");
		scheduler.PopPendingOperations();
	});
}
void GuestGpu::FillGpuBufferForTest(uint64_t address, uint64_t size, uint32_t value) {
	SendCommandSync([this, address, size, value] {
		m_gfx_cp->BufferInit();
		// A GPU write: the range becomes GPU-modified and its guest backing keeps the old bytes until a readback.
		auto [buffer, offset] = m_renderer.GetBufferCache().ObtainBuffer(address, size, true);
		buffer->Fill(offset, size, value); // vkCmdFillBuffer
		auto& scheduler = m_renderer.GetCommandScheduler();
		m_renderer.WaitGuestScopeTick(scheduler.CurrentTick(), "gpu_dirty_load_fixture");
		scheduler.PopPendingOperations();
	});
}
#endif

void CommandProcessor::BufferInit() {
	m_draws = 0;
	GetScheduler().Begin(m_ctx, m_ucfg, m_sh_ctx);
}

void CommandProcessor::BufferFlush(std::source_location origin, bool reuse_retired_queue) {
	auto& scheduler = GetScheduler();
	if (scheduler.GpuCodePreparing()) return;
	if (reuse_retired_queue && scheduler.TryReuseRetiredSharedQueue()) {
		if (PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::CpSliceRetirementReuses, 1);
	} else {
		scheduler.Flush(origin);
		if (PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::CpBufferFlushSubmits, 1);
	}
	// The occlusion counters reach a guest that polls them without waiting for a later fence.
	m_renderer.GetOcclusionQueries().Publish();
}

void CommandProcessor::BufferWait() {
	BufferInit();
	GetScheduler().Finish();
}

void CommandProcessor::WaitForRewind(bool valid) {
	if (!valid) {
		SuspendPm4();
	}
}

bool TestWaitRegMemValue(uint64_t value, uint64_t ref, uint64_t mask, uint32_t func) {
	switch (func) {
		case 0: return true;
		case 1: return (value & mask) < ref;
		case 2: return (value & mask) <= ref;
		case 3: return (value & mask) == ref;
		case 4: return (value & mask) != ref;
		case 5: return (value & mask) >= ref;
		case 6: return (value & mask) > ref;
		default: EXIT("unknown wait compare function: %" PRIu32 "\n", func);
	}

	return false;
}

static std::atomic<uint64_t> g_own_label_passes {0};

uint64_t CommandProcessor::OwnLabelPasses() noexcept {
	return g_own_label_passes.load(std::memory_order_relaxed);
}

void CommandProcessor::RememberLabelWrite(uint64_t address, const void* value, uint64_t size) {
	m_label_write = {};
	if (size <= sizeof(m_label_write.value)) {
		m_label_write = {.address = address, .size = size};
		std::memcpy(&m_label_write.value, value, size);
	}
}

template <typename T>
void CommandProcessor::WaitRegMem(uint32_t func, const T* addr, T ref, T mask, uint32_t wait_op) {
    if (Common::GuestMemory::base) {
        T value{};
        LibKernel::Memory::DirectCpuStatus status;
        const auto& pair=m_renderer.GetRenderExecutor().m_resident_compute_pair;
        const bool pair_label=sizeof(T)==8 && g_current_processor==this && g_current_execution && g_current_execution->m_compute_continuation_probe &&
                              pair && pair->labels[0].GuestAddress()==reinterpret_cast<uint64_t>(addr) &&
                              !g_current_packet.empty() && g_current_packet.front()==0xc0079300u;
        // The direct scalar helper cannot serve this request in either frontend view.
        LibKernel::Memory::GpuCodeRefusal diagnostic{};
        uint32_t direct[sizeof(T)/4]{};
        const bool served=!pair_label && ReadGuestScalarDirect(m_renderer,reinterpret_cast<uint64_t>(addr),direct,sizeof(T));
        if (served) PerfStats::Add(PerfStats::Counter::DirectReadWaitServed,1);
        if (pair_label) {
            value=T(pair->labels[0].Load64());
            status=LibKernel::Memory::DirectCpuStatus::Ready;
        } else if (served) {
            std::memcpy(&value,direct,sizeof(T));
            status=LibKernel::Memory::DirectCpuStatus::Ready;
        } else {
            const LibKernel::Memory::GpuCodeRefusalScope scope(diagnostic);
            LibKernel::Memory::t_scalar_read_diagnose=true;
            // cp_retry (true): unused.
            if constexpr (sizeof(T)==4) status=LibKernel::Memory::ReadDirectCpu32(reinterpret_cast<uint64_t>(addr),value,true);
            else status=LibKernel::Memory::ReadDirectCpu64(reinterpret_cast<uint64_t>(addr),value,true);
            LibKernel::Memory::t_scalar_read_diagnose=false;
        }
        if (SuspendPm4(status)) return;
        // A refused read consumes no value: this yield point waits as for an unmet value (resumed when the CP unblocks this queue), 10 s at most in a row.
        if (status==LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable && g_current_execution) {
            auto& since=g_current_execution->m_scalar_read_refused_since;
            const auto now=std::chrono::steady_clock::now();
            if (since==std::chrono::steady_clock::time_point{}) since=now;
            if (now-since<std::chrono::seconds(10)) {
                if (static std::atomic<uint32_t> printed{0};printed.fetch_add(1,std::memory_order_relaxed)<16)
                    std::fprintf(stderr,"GUEST_WAIT_RETRY address=%llx size=%u site=%s raw_status=%u\n",static_cast<unsigned long long>(reinterpret_cast<uint64_t>(addr)),unsigned(sizeof(T)),diagnostic.site ? diagnostic.site : "absent",unsigned(diagnostic.status));
                // Counted with the CP mutation retries (PERF cp_wait).
                (void)SuspendPm4(LibKernel::Memory::DirectCpuStatus::RetryMutation);
                return;
            }
        }
        if (status!=LibKernel::Memory::DirectCpuStatus::Ready) { const auto& d=diagnostic.details; EXIT("GUEST_WAIT_REFUSED status=%u address=%llx size=%u site=%s raw_status=%u fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx\n",unsigned(status),static_cast<unsigned long long>(reinterpret_cast<uint64_t>(addr)),unsigned(sizeof(T)),diagnostic.site ? diagnostic.site : "absent",unsigned(diagnostic.status),diagnostic.fields ? diagnostic.fields : diagnostic.literal ? diagnostic.literal : "none",(unsigned long long)d[0],(unsigned long long)d[1],(unsigned long long)d[2],(unsigned long long)d[3],(unsigned long long)d[4],(unsigned long long)d[5],(unsigned long long)d[6],(unsigned long long)d[7],(unsigned long long)d[8],(unsigned long long)d[9]); }
        if (g_current_execution) g_current_execution->m_scalar_read_refused_since={};
        const bool met=TestWaitRegMemValue(value,ref,mask,func);
        if (!met) SuspendPm4();
        return;
    }
	EXIT_IF(addr == nullptr);
	if ((wait_op & ~1u) != 0) {
		EXIT("unsupported wait_reg_mem operation: 0x%08" PRIx32 "\n", wait_op);
	}

	const auto own_offset = reinterpret_cast<uint64_t>(addr) - m_label_write.address;
	const bool own_passes = own_offset < m_label_write.size && sizeof(T) <= m_label_write.size - own_offset &&
	                        TestWaitRegMemValue(static_cast<T>(m_label_write.value >> (own_offset * 8u)), ref, mask, func);
	if (!own_passes) {
		m_label_write = {}; // this wait is met by another agent
	}
	bool       from_pending = false;
	const auto value        = ReadFrontValue<T>(addr, &from_pending);
	if (!TestWaitRegMemValue(value, ref, mask, func)) {
		if (own_passes) {
			g_own_label_passes.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		SuspendPm4();
	} else if (from_pending && EopAtGpuMode() == 1 && !TestWaitRegMemValue(*addr, ref, mask, func)) {
		g_eop_stats.front_passes.fetch_add(1, std::memory_order_relaxed);
	}
}

template void CommandProcessor::WaitRegMem<uint32_t>(uint32_t, const uint32_t*, uint32_t, uint32_t,
                                                     uint32_t);
template void CommandProcessor::WaitRegMem<uint64_t>(uint32_t, const uint64_t*, uint64_t, uint64_t,
                                                     uint32_t);

void CommandProcessor::MemSemaphore(uint64_t* counter, bool signal, bool write) {
	GpuCapture::Touch(reinterpret_cast<uint64_t>(counter), sizeof(uint64_t));
	if (signal || *counter != 0) {
		RecorderHostCopy::NoteCpWrite(reinterpret_cast<uint64_t>(counter), sizeof(uint64_t));
	}
	if (signal) {
		*counter = write ? 1u : *counter + 1u;
	} else if (*counter == 0) {
		SuspendPm4();
	} else {
		(*counter)--;
	}
}

static bool GuestMemoryDmaCopy(std::span<const uint32_t> packet,bool graphics) {
 using namespace LibKernel::Memory;
 if(packet.size()!=7) return false;
 const uint64_t src=uint64_t(packet[2])|(uint64_t(packet[3])<<32);
 const uint64_t dst=uint64_t(packet[4])|(uint64_t(packet[5])<<32);
 const auto size=packet[6]&0x03ffffffu;
 return DirectPm4MemoryDmaSupported(packet,src,dst,size,graphics) &&
        Common::GuestMemory::Valid(src,size) && Common::GuestMemory::Valid(dst,size);
}

static bool GuestMemoryDmaToGds(std::span<const uint32_t> packet) {
 if(packet.size()!=7 || packet[0]!=0xc0055000u || packet[1]!=0xe6104000u || packet[5] || packet[6]!=0x40000004u) return false;
 const uint64_t source=uint64_t(packet[2])|(uint64_t(packet[3])<<32);
 return source && !(source&3u) && Common::GuestMemory::Valid(source,sizeof(uint32_t)) && !(packet[4]&3u) && packet[4]<=0x10000u-sizeof(uint32_t);
}

static uint32_t GuestWriteDataSize(std::span<const uint32_t> packet,bool graphics) {
 const auto size=LibKernel::Memory::DirectPm4WriteDataSize(packet);
 // One dword keeps its historically admitted control.
 if(!size || (!graphics && (packet[1]&0x00010000u)) || (packet.size()==5 && packet[1]!=0x00100200u)) return 0;
 const uint64_t destination=uint64_t(packet[2])|(uint64_t(packet[3])<<32);
 return destination && !(destination&3u) && Common::GuestMemory::Valid(destination,size) ? size : 0;
}

static bool GuestOcclusionEvent(std::span<const uint32_t> packet) {
 if(packet.size()!=4 || packet[0]!=0xc0024600u || packet[1]!=0x139u) return false;
 const uint64_t destination=uint64_t(packet[2])|(uint64_t(packet[3])<<32);
 return destination && !(destination&7u) && Common::GuestMemory::Valid(destination,LibKernel::Memory::DirectPm4OcclusionSpan);
}

static bool GuestBlockingImmediateDma(std::span<const uint32_t> packet) {
    if (packet.size()!=7 || packet[0]!=0xc0055000u || packet[3]!=0 || packet[6]!=0x40000004u) return false;
    // The observed engine 0/cache 3 form uses the same retired scalar publication.
    return (packet[1]&~0x04000000u)==0xc0306001u || packet[1]==0xc6306000u;
}

void CommandProcessor::WriteData(uint64_t dst, const uint32_t* src, uint32_t dw_num,
                                 uint32_t write_control) {
    if (Common::GuestMemory::base) {
        const auto words=g_current_packet;
        const auto write_size=GuestWriteDataSize(words,m_interrupt_event_id==0);
        // The path a WRITE_DATA took (set on each exit; DMA_DATA, sharing this path, is left out), and its time
        // (WriteData* counters, printed by no report).
        struct PathTimer {
            PerfStats::Counter count=PerfStats::Counter::Count,ns=PerfStats::Counter::Count;
            const std::chrono::steady_clock::time_point start=PerfStats::Enabled() ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            void Set(PerfStats::Counter c,PerfStats::Counter t) noexcept { count=c;ns=t; }
            ~PathTimer() {
                if (count==PerfStats::Counter::Count || start==std::chrono::steady_clock::time_point{}) return;
                PerfStats::Add(count,1);
                PerfStats::Add(ns,uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-start).count()));
            }
        } path;
        if (write_size) {
            if(dw_num!=words.size()-4 || src!=words.data()+4 || write_control!=words[1] ||
               dst!=(uint64_t(words[2])|(uint64_t(words[3])<<32))) EXIT("GUEST_WRITE_DATA_REFUSED phase=identity\n");
            if(dw_num>1 || (g_current_execution && g_current_execution->m_direct_write_pending)) {
                if (dw_num>1) path.Set(PerfStats::Counter::WriteDataBlock,PerfStats::Counter::WriteDataBlockNs);
                else path.Set(PerfStats::Counter::WriteDataPacket,PerfStats::Counter::WriteDataPacketNs);
                WriteGuestDirectPacket(0,dst,write_size);
                return;
            }
        }
        const bool dma=words.size()==7 && words[0]==0xc0055000u;
        if (dw_num!=1 || (!write_size && (!dma || write_control!=0x00100200u)) || !src) EXIT("GUEST_WRITE_DATA_REFUSED shape\n");
        LibKernel::Memory::DirectCpuLease lease;
        LibKernel::Memory::GpuCodeRefusal diagnostic{};
        LibKernel::Memory::DirectCpuStatus status;
        const char* phase="acquire";
        bool prefix=false;
        std::optional<uint64_t> shared_write_data;
        auto* const previous_diagnostic=LibKernel::Memory::g_gpu_code_refusal;
        // DMA_DATA's dword copy from GDS (source 1): the value is read after retirement, not taken from src.
        const bool gds_source=dma && ((words[1]>>29)&3u)==1;
        const auto* const gds=gds_source ? m_renderer.GetBufferCache().GetGdsBuffer() : nullptr;
        {
            LibKernel::Memory::GpuCodeRefusalScope scope(diagnostic);
            LibKernel::Memory::GpuCodeRefusalInvocation invocation;
            // DMA_DATA's immediate dword fill (7 dwords) shares this path: destination at 4, value at 2.
            const size_t at=dma ? 4 : 2;
            if(!g_current_execution || dst!=(uint64_t(words[at])|(uint64_t(words[at+1])<<32)) || (!gds_source && src[0]!=words[dma ? 2 : 4])) EXIT("GUEST_WRITE_DATA_REFUSED identity\n");
            {
                // The direct scalar helper cannot serve this request in either frontend view.
                const bool direct=write_size!=0 && Common::GuestMemory::DirectGuestPrefix();
                const auto value=[&] { return uint64_t(words[4]); };
                bool served=false;
                const Pm4Execution::PrefixDirect prefix_direct=[&](const LibKernel::Memory::DirectCpuLease& destination,bool live_words,bool consumed_words) {
                    return served=StoreGuestScalarDirect(m_renderer,DirectWriteCounters,dst,sizeof(uint32_t),destination.Aliases(),live_words,consumed_words,value);
                };
                status=g_current_execution->WritePm4Prefix(m_submit_id,g_current_packet,nullptr,gds,write_size ? &shared_write_data : nullptr,direct ? &prefix_direct : nullptr);
                prefix=status!=LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
                if (direct && !prefix) {
                    LibKernel::Memory::GpuCodeRefusal      own {};
                    LibKernel::Memory::GpuCodeRefusalScope own_scope(own);
                    LibKernel::Memory::DirectCpuLease         direct_lease;
                    if (LibKernel::Memory::AcquireDirectCpu(dst,LibKernel::Memory::DirectCpuAccess::Write32,direct_lease)!=LibKernel::Memory::DirectCpuStatus::Ready) PerfStats::Add(PerfStats::Counter::DirectWriteView,1);
                    else served=StoreGuestScalarDirect(m_renderer,DirectWriteCounters,dst,sizeof(uint32_t),direct_lease.Aliases(),false,false,value);
                }
                if (served) { path.Set(PerfStats::Counter::WriteDataDirect,PerfStats::Counter::WriteDataDirectNs);return; }
                if (write_size) {
                    if (shared_write_data) path.Set(PerfStats::Counter::WriteDataPacket,PerfStats::Counter::WriteDataPacketNs);
                    else if (prefix) path.Set(PerfStats::Counter::WriteDataPrefix,PerfStats::Counter::WriteDataPrefixNs);
                    else path.Set(PerfStats::Counter::WriteDataPlain,PerfStats::Counter::WriteDataPlainNs);
                }
                if(prefix) phase="prefix";
                else {
                    LibKernel::Memory::GpuCodeRefusal clean{};clean.claimed=diagnostic.claimed;diagnostic=clean;
                    status=LibKernel::Memory::AcquireDirectCpu(dst,LibKernel::Memory::DirectCpuAccess::Write32,lease,&g_current_execution->m_root_owner);
                    if(status==LibKernel::Memory::DirectCpuStatus::Ready) { phase="prepare";status=LibKernel::Memory::PrepareDirectCpu(lease); }
                }
            }
        }
        if(shared_write_data) {
            WriteGuestDirectPacket(0,dst,write_size,0,shared_write_data);
            return;
        }
        if (SuspendPm4(status)) {
            g_current_execution->RecordGpuCodeSuspension("write_data",status,diagnostic.site);
            return;
        }
        if (status==LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable) {
            char line[4096];
            // Exact sites below return through Qualify's second-prefix check or Wait/Commit/authority terminal conversion.
            static constexpr std::pair<const char*,LibKernel::Memory::DirectCpuStatus> terminal_sources[]={
                {"pm4_prefix.allowed.no_overlap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"pm4_prefix.allowed.backing_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.tail.unsupported",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"pm4_prefix.tail.closed",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.envelope",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.virtual_pending_return",LibKernel::Memory::DirectCpuStatus::RetryMutation},
                {"pm4_prefix.tail.physical_pending_return",LibKernel::Memory::DirectCpuStatus::RetryMutation},
                {"pm4_prefix.tail.alias_pending_return",LibKernel::Memory::DirectCpuStatus::RetryMutation},
                {"pm4_prefix.tail.managers",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.owns_return",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.owns_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.tail.logical_return",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.storage_return",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.logical_right",LibKernel::Memory::DirectCpuStatus::AccessDenied},
                {"pm4_prefix.tail.physical_overflow",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.backing_return",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.backing_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.tail.allocation_return",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.alias_range",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.alias_owns_return",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.alias_owns_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.tail.alias_backing_return",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.alias_backing_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.tail.alias_views_return",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.coverage_overflow",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.coverage",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.tail.canonical",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.qualify.compile_domain",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"pm4_prefix.commit.compile_domain",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"pm4_prefix.commit.cpu_try",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.commit.vm_try",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.commit.physical_try",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.commit.destination_authority_return",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"pm4_prefix.commit.packet_authority_return",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"pm4_prefix.completion.shape",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.renderer.try_lock",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.renderer.view_range",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.renderer.texture_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.renderer.buffer_return",LibKernel::Memory::DirectCpuStatus::InvalidRange},
                {"pm4_prefix.renderer.buffer_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.renderer.scope_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.write.authority_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"pm4_prefix.write.authority_compile_domain",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.retry.deadline_entry",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.deadline_exit",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.registry_try",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.memory_try",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.epoch_retained_entry",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.epoch_holders_try",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.epoch_try",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.epoch_retained_after_lock",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.rendezvous_registry_try",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.prior_request",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.prior_departure",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.ack_timeout",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.apr_mutex",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.apr_table_cap",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.apr_owner_capacity",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.apr_range_capacity",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.rendezvous_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.retry.apr_return",LibKernel::Memory::DirectCpuStatus::RetryAuthority},
                {"authority.already_held",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.rendezvous",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.children_cap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.outputs_cap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.cells_cap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.principal_absent",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.principal_tls_cap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.fibers_cap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.child_tls_cap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.pending_tls_cap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.inventory",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.add_address",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.add_size",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.add_bounds",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.add_capacity",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.inventory_resource",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.code_ranges_cap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"authority.code_principal_absent",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"allows.authority_not_held",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"allows.alias_address",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"allows.alias_size",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"allows.alias_bounds",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
                {"allows.overlap",LibKernel::Memory::DirectCpuStatus::UnsupportedDomain},
            };
            const bool converted=prefix && status==LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable && diagnostic.site && diagnostic.status!=status && std::any_of(std::begin(terminal_sources),std::end(terminal_sources),[&](const auto& source) { return diagnostic.status==source.second && std::string_view(diagnostic.site)==source.first; });
            const bool raw_refusal=diagnostic.status>=LibKernel::Memory::DirectCpuStatus::RetryMutation && diagnostic.status<=LibKernel::Memory::DirectCpuStatus::RetryAuthority;
            const bool valid=diagnostic.site && diagnostic.fields && raw_refusal && (diagnostic.status==status || converted) && !diagnostic.claimed && LibKernel::Memory::g_gpu_code_refusal==previous_diagnostic;
            const int length=std::snprintf(line,sizeof(line),"WRITE_DATA_REFUSAL phase=%s site=%s fields=%s literal=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx status=%u captured_status_present=%u captured_status=%u normalization=%s record_valid=%u\n",phase,diagnostic.site ? diagnostic.site : "absent",diagnostic.fields ? diagnostic.fields : "absent",diagnostic.literal ? diagnostic.literal : "absent",(unsigned long long)diagnostic.details[0],(unsigned long long)diagnostic.details[1],(unsigned long long)diagnostic.details[2],(unsigned long long)diagnostic.details[3],(unsigned long long)diagnostic.details[4],(unsigned long long)diagnostic.details[5],(unsigned long long)diagnostic.details[6],(unsigned long long)diagnostic.details[7],(unsigned long long)diagnostic.details[8],(unsigned long long)diagnostic.details[9],unsigned(status),unsigned(diagnostic.site!=nullptr),unsigned(diagnostic.status),converted ? "prefix_terminal_to5" : "none",unsigned(valid));
            if (length<0 || size_t(length)>=sizeof(line)) std::fputs("WRITE_DATA_REFUSAL phase=absent site=absent fields=absent literal=absent values=absent status=5 normalization=none record_valid=0 format_error=1\n",stderr);
            else std::fwrite(line,1,size_t(length),stderr);
        }
        if (status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_WRITE_DATA_REFUSED status=%u offset=%x bytes=%zu\n",unsigned(status),g_current_execution->m_buffer_stack.back().offset_dw,sizeof(uint32_t));
        if(prefix) return;
        const auto deadline=GuestBlockingImmediateDma(g_current_packet)
                                ? std::chrono::steady_clock::now()+std::chrono::seconds(10)
                                : std::chrono::steady_clock::time_point::max();
        status=LibKernel::Memory::WaitDirectCpuWriteCompletion(lease,nullptr,deadline);
        if (status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_WRITE_DATA_REFUSED retirement=%u\n",unsigned(status));
        uint32_t value=src[0];
        if(gds) Sync::ReadGds(*gds,&value,g_current_packet[2]/4u,1);
        lease.Store32(value); return;
    }
	const uint32_t dst_sel = ((write_control >> 30u) & 0x1u) | ((write_control >> 7u) & 0x1eu);
	const bool     write_one_address = ((write_control >> 16u) & 0x1u) != 0;

	switch (dst_sel) {
		case 0:
		case 2:
		case 4:
		case 5:
		case 6: break;
		// Memory (DST_SEL 5) written by ME or PFP; the CE (ENGINE_SEL 2) is not emulated.
		case 10:
		case 11:
			if ((write_control >> 31u) != 0) {
				EXIT("unsupported writeData engine %" PRIu32 "\n", write_control >> 30u);
			}
			break;
		default: EXIT("unsupported writeData destination selector 0x%02" PRIx32 "\n", dst_sel);
	}

	// A GDS destination is a 16-bit DWORD offset.
	if (dst_sel == 6) {
		for (uint32_t i = 0; i < dw_num; i++, dst += !write_one_address) {
			m_renderer.GetBufferCache().FillBuffer((dst & 0xffffu) * 4u, 4u, src[i], true);
		}
		return;
	}

	const auto address = dst;
	const auto bytes =
	    write_one_address ? uint64_t {sizeof(uint32_t)} : uint64_t {dw_num} * sizeof(uint32_t);
	RememberLabelWrite(address, write_one_address ? &src[dw_num - 1] : src, bytes);
	// KYTY_LATE_READ_PROF: a command-processor write, not a guest one (logged before and after).
	LateRead::NoteBackingWrite(address, bytes, true);
	// Destinations whose bytes the GPU owns: write through the command stream.
	GpuCapture::Touch(address, bytes);
	if (m_renderer.GetBufferCache().WriteGpuOwned(address, write_one_address ? &src[dw_num - 1] : src,
	                                              bytes)) {
		m_renderer.GetTextureCache().InvalidateMemory(address, bytes, RefreshProf::Label);
		LateRead::NoteBackingWrite(address, bytes, true);
		return;
	}

	m_renderer.GetBufferCache().BeforeCpuWrite(address, bytes);
	// Completion labels can be reused immediately; memcpy may write a destination twice.
	auto* output = reinterpret_cast<volatile uint32_t*>(dst);
	for (uint32_t i = 0; i < dw_num; i++) {
		*output = src[i];
		output += !write_one_address;
	}
	LateRead::NoteBackingWrite(address, bytes, true);
}

void CommandProcessor::WriteReferenceClock(uint64_t dst_address, uint32_t num_bytes) {
	if (dst_address == 0 || (num_bytes != sizeof(uint32_t) && num_bytes != sizeof(uint64_t)) ||
	    (dst_address & (num_bytes - 1u)) != 0) {
		EXIT("invalid reference-clock copy, dst=0x%016" PRIx64 " size=%u\n", dst_address,
		     num_bytes);
	}
	GpuCapture::Touch(dst_address, num_bytes);
	if (EopAtGpuMode() == 1 && m_renderer.GetHostGpuClock().Enabled()) {
		ReleaseMemAtGpu(3, false, reinterpret_cast<void*>(dst_address), 0, 0, num_bytes);
		return;
	}
	const auto value = Sync::ReadReferenceClock();
	m_renderer.GetBufferCache().BeforeCpuWrite(dst_address, num_bytes);
	LateRead::NoteBackingWrite(dst_address, num_bytes, true);
	std::memcpy(reinterpret_cast<void*>(dst_address), &value, num_bytes);
	LateRead::NoteBackingWrite(dst_address, num_bytes, true);
	static std::atomic<uint32_t> clock_log_count {0};
	if (clock_log_count.fetch_add(1) < 64) {
		LOGF("\t copy_data reference clock: dst=0x%016" PRIx64 " value=0x%016" PRIx64
		     " size=%u\n",
		     dst_address, value, num_bytes);
	}
}

void CommandProcessor::WriteGuestDirectPacket(uint64_t src,uint64_t dst,uint32_t size,uint64_t occlusion_value,std::optional<uint64_t> physical) {
 using namespace LibKernel::Memory;
 auto* execution=g_current_execution;
 const bool graphics=m_interrupt_event_id==0;
 const bool occlusion=GuestOcclusionEvent(g_current_packet);
 const bool to_gds=GuestMemoryDmaToGds(g_current_packet);
 const bool write_data=!src && size && GuestWriteDataSize(g_current_packet,graphics)==size;
 const bool supported=src ? (graphics && to_gds) || GuestMemoryDmaCopy(g_current_packet,graphics) :
     (graphics && occlusion) || write_data;
 if(!execution || !execution->HasGuestRoot() || execution->m_buffer_stack.size()!=1 || !supported)
  EXIT("GUEST_DIRECT_WRITE_REFUSED phase=unowned_packet\n");
 const char* operation=to_gds ? "DMA_TO_GDS" : src ? "DMA_COPY" : occlusion ? "OCCLUSION" : g_current_packet.size()==5 ? "WRITE_DATA" : "BLOCK_WRITE";
 auto& pending=execution->m_direct_write_pending;
 const auto offset=execution->m_buffer_stack.back().offset_dw;
 if(!pending) {
  pending=Pm4Execution::DirectWritePending{m_submit_id,execution->GuestRootAddress(),Common::GuestMemory::base,offset,size,{},
      std::chrono::steady_clock::now()+LibKernel::Memory::GuestStallLimit,physical};
  pending->packet.assign(g_current_packet.begin(),g_current_packet.end());
 }
 if(!execution->DirectWriteIdentity(m_submit_id,g_current_packet,true)) EXIT("GUEST_%s_REFUSED phase=identity offset=%x bytes=%u\n",operation,offset,size);
 GpuCodeRefusal diagnostic{};
 GpuCodeRefusalScope diagnostic_scope(diagnostic);
 GpuCodeRefusalInvocation invocation;
 uint32_t gds_word=0;
 const auto copy=[&]() -> DirectCpuStatus {
  const auto refuse=[](const char* site,uint64_t address,uint64_t extent) {
   return GpuCodeRefuse(site,"address,size",{address,extent},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);
  };
  CpPipeline::Drain();
  DirectCpuLease packet;
  const auto packet_address=pending->root+uint64_t(offset)*sizeof(uint32_t);
  if(const auto status=AcquireDirectCpuPm4ReadSpan(packet_address,pending->packet.size()*sizeof(uint32_t),packet,true);status!=DirectCpuStatus::Ready) return status;
  auto owner=std::make_shared<DirectGpuResourceBatch>();
  const auto end=[](RenderContext* scope) { scope->EndGuestComputeResources(); };
  std::unique_ptr<RenderContext,decltype(end)> scope(nullptr,end);
  {
   RenderContextLock render_lock(m_renderer.GetMutex());
   std::array<DirectGpuResourceRequest,2> ranges{{{src,size,DirectGpuResourceAccess::Read},
                                                 {dst,size,DirectGpuResourceAccess::Write}}};
   auto requests=to_gds ? std::span(ranges).first(1) : std::span(ranges).subspan(src ? 0 : 1);
   for(auto& request:requests) {
    const auto range=m_renderer.GetBufferCache().PlanGuestComputeFootprint(request.address,request.size);
    if(!range.Valid() || range.size>DirectGpuDrawSpanLimit) return refuse("dma.copy.cache_footprint",request.address,request.size);
    request.address=range.address;
    request.size=range.size;
   }
   const bool exact_write=write_data;
   if(exact_write) requests.front().pm4_write={dst,size};
   if(const auto status=AcquireDirectGpuResourceBatch(requests,*owner,{},{},{},exact_write ? &packet : nullptr);status!=DirectCpuStatus::Ready) return status;
   if(requests.size()==2 && owner->StorageOverlaps(0,1)) return refuse("dma.copy.storage_overlap",dst,size);
   if(exact_write) {
    const auto bound=owner->PhysicalAddress(dst,size);
    if(!bound || (pending->physical && *pending->physical!=*bound)) return refuse(occlusion ? "occlusion.destination_remapped" : "write_data.destination_remapped",dst,size);
    pending->physical=bound;
   }
   // As descriptors.cpp: an exact read is skipped, and owner->Requests() carries it in place of the widened footprint.
   for(const auto& request:owner->Requests()) if(!request.pm4_exact_read && !owner->CanonicalAddress(request.address,request.size))
    return refuse("dma.copy.alias_union",request.address,request.size);
   // The scope records no GPU work of its own: the CP stores the bytes (CommitPm4DirectWrite).
   if(const auto status=m_renderer.BeginGuestComputeResources(owner,true,pending->deadline,{},false,0,/*cpu_only=*/true);status!=DirectCpuStatus::Ready) {
    return status;
   }
   scope.reset(&m_renderer);
   if(const auto status=owner->WaitGpuRetired(pending->deadline);status!=DirectCpuStatus::Ready) return status;
   if(const auto status=PrepareDirectCpu(packet);status!=DirectCpuStatus::Ready) return status;
  }
  const auto status=owner->CommitPm4DirectWrite(src,dst,size,occlusion_value,packet,pending->packet,pending->deadline,to_gds ? &gds_word : nullptr);
  if(status==DirectCpuStatus::Ready && PerfStats::GuestComputeFlowEnabled()) {
   if(src) owner->TraceComputeFlow('P',src,size,unsigned(DirectGpuResourceAccess::Read));
   if(!to_gds) owner->TraceComputeFlow('P',dst,size,unsigned(DirectGpuResourceAccess::Write));
  }
  return status;
 };
 const auto status=copy();
 if(std::chrono::steady_clock::now()<pending->deadline && execution->SuspendForRetry(status)) {
  pending->last_retry=diagnostic;
  execution->RecordGpuCodeSuspension("direct_write",status,diagnostic.site);
  return;
 }
 if(status!=DirectCpuStatus::Ready) {
  const auto& v=diagnostic.details;
  EXIT("GUEST_%s_REFUSED phase=publish status=%u site=%s holder_fn=%s fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx src=%llx dst=%llx offset=%x bytes=%u\n",
      operation,unsigned(status),diagnostic.site ? diagnostic.site : "absent",diagnostic.inventory_branch ? diagnostic.inventory_branch : "-",diagnostic.fields ? diagnostic.fields : "none",
      (unsigned long long)v[0],(unsigned long long)v[1],(unsigned long long)v[2],(unsigned long long)v[3],(unsigned long long)v[4],
      (unsigned long long)v[5],(unsigned long long)v[6],(unsigned long long)v[7],(unsigned long long)v[8],(unsigned long long)v[9],
      (unsigned long long)src,(unsigned long long)dst,offset,size);
 }
 if(to_gds) {
  FillGuestGds(dst,size,gds_word,true,pending->deadline);
  static std::atomic_flag witnessed=ATOMIC_FLAG_INIT;
  if(!witnessed.test_and_set()) std::fprintf(stderr,"GUEST_DMA_TO_GDS_COMMITTED submit=%llx root=%llx offset=%x src=%llx gds=%llx\n",
      (unsigned long long)pending->submit,(unsigned long long)pending->root,offset,(unsigned long long)src,(unsigned long long)dst);
 } else if(src) {
  static_assert(DirectPm4DmaCopyLimit/DirectPm4DmaCopyAlignment<=32);
  static std::atomic<uint32_t> witnessed{0};
  static std::atomic<uint32_t> witnessed_compute{0};
  const bool first=[&] {
   if(!graphics) {
    const uint32_t bit=dst%0x400u ? 2u : 1u;
    return !(witnessed_compute.fetch_or(bit,std::memory_order_relaxed)&bit);
   }
   const uint32_t bit=1u<<(size/DirectPm4DmaCopyAlignment-1);
   return !(witnessed.fetch_or(bit,std::memory_order_relaxed)&bit);
  }();
  if(first)
   std::fprintf(stderr,"GUEST_DMA_COPY_COMMITTED submit=%llx root=%llx offset=%x src=%llx dst=%llx bytes=%llx\n",
       (unsigned long long)pending->submit,(unsigned long long)pending->root,offset,
       (unsigned long long)src,(unsigned long long)dst,(unsigned long long)size);
 } else if(occlusion) {
  static std::atomic_flag witnessed=ATOMIC_FLAG_INIT;
  if(!witnessed.test_and_set()) std::fprintf(stderr,"GUEST_OCCLUSION_COMMITTED submit=%llx root=%llx offset=%x dst=%llx value=%llx\n",
      (unsigned long long)pending->submit,(unsigned long long)pending->root,offset,(unsigned long long)dst,(unsigned long long)occlusion_value);
 } else {
  static std::atomic_flag block_witnessed=ATOMIC_FLAG_INIT,scalar_witnessed=ATOMIC_FLAG_INIT;
  auto& witnessed=g_current_packet.size()==5 ? scalar_witnessed : block_witnessed;
  if(!witnessed.test_and_set()) std::fprintf(stderr,"GUEST_%s_COMMITTED submit=%llx root=%llx offset=%x dst=%llx bytes=%u\n",operation,
      (unsigned long long)pending->submit,(unsigned long long)pending->root,offset,(unsigned long long)dst,size);
 }
 pending.reset();
}

void CommandProcessor::FillGuestGds(uint64_t offset,uint32_t size,uint32_t value,bool blocking,std::chrono::steady_clock::time_point deadline) {
 const auto* gds=m_renderer.GetBufferCache().GetGdsBuffer();
 if((offset&3u) || !size || (size&3u) || offset>gds->Size() || size>gds->Size()-offset)
  EXIT("GUEST_DMA_DATA_REFUSED gds_range offset=%llx bytes=%u\n",(unsigned long long)offset,size);
 CpPipeline::Drain();
 RenderContextLock lock(m_renderer.GetMutex());
 if(std::chrono::steady_clock::now()>=deadline) EXIT("GUEST_DMA_DATA_REFUSED gds_before_fill_deadline\n");
 m_renderer.GetBufferCache().FillBuffer(offset,size,value,true);
 // Later GDS reads on the host require visibility after the transfer and its retirement.
 vk::BufferMemoryBarrier barrier{};
 barrier.srcAccessMask=vk::AccessFlagBits::eTransferWrite;
 barrier.dstAccessMask=vk::AccessFlagBits::eHostRead;
 barrier.srcQueueFamilyIndex=barrier.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
 barrier.buffer=gds->Handle();
 barrier.offset=offset;
 barrier.size=size;
 m_renderer.GetCommandScheduler().Current().Handle().pipelineBarrier(vk::PipelineStageFlagBits::eTransfer,vk::PipelineStageFlagBits::eHost,{},0,nullptr,1,&barrier,0,nullptr);
 if(blocking) {
  const auto finish_by=std::min(deadline,std::chrono::steady_clock::now()+std::chrono::seconds(10));
  if(!GetScheduler().FinishUntil(finish_by)) EXIT("GUEST_DMA_DATA_REFUSED gds_block_timeout\n");
 }
}

void CommandProcessor::GetLodStats(volatile uint32_t* dst, uint32_t size, bool reset) {
	auto& counters = m_renderer.GetRenderExecutor().m_mip_stats;
	// Each of up to 256 2-dword slots after the 16-dword header holds the clamped sample count
	// (dword 0 bits 0-23), the slot id (bits 24-31), the unclamped sample count (dword 1 bits 0-23)
	// and the finest mip sampled (bits 24-27, 15 for none). A non-zero header dword 0 then marks
	// the report complete.
	if (dst != nullptr && size >= 64) {
		RecorderHostCopy::NoteCpWrite(reinterpret_cast<uint64_t>(dst), size);
		const auto slots = std::min((size - 64) / 8, 256u);
		for (uint32_t slot = 0; slot < slots; slot++) {
			const auto& counter = counters[slot];
			dst[16 + slot * 2]  = (slot << 24u) | uint32_t {counter.clamped};
			dst[16 + slot * 2 + 1] =
			    (uint32_t {counter.finest_level} << 24u) | uint32_t {counter.unclamped};
		}
		dst[0] = 1;
	}
	if (reset) {
		counters = {};
	}
}

void CommandProcessor::DmaData(uint8_t dst_sel, uint64_t dst_address_or_offset, uint8_t src_sel,
                               uint64_t src_address_or_offset_or_immediate, uint32_t num_bytes) {
	if (Common::GuestMemory::base != 0) {
		EXIT_IF(g_current_packet.size() != 7 || g_current_packet.front() != 0xc0055000u);
		const auto engine = g_current_packet[1] & 1u;
		const bool block_engine = (g_current_packet[1] >> 31u) != 0;
		if (src_sel==3 && dst_sel==3 && GuestMemoryDmaCopy(g_current_packet,m_interrupt_event_id==0)) {
			WriteGuestDirectPacket(src_address_or_offset_or_immediate,dst_address_or_offset,num_bytes);
			return;
		}
		if (src_sel==3 && dst_sel==1 && GuestMemoryDmaToGds(g_current_packet)) {
			WriteGuestDirectPacket(src_address_or_offset_or_immediate,dst_address_or_offset,num_bytes);
			return;
		}
		if (src_sel==2 && dst_sel==1) {
			FillGuestGds(dst_address_or_offset,num_bytes,static_cast<uint32_t>(src_address_or_offset_or_immediate),block_engine);
			return;
		}
		// shortcut: one immediate dword only, the scalar WRITE_DATA width; wider fills need a GPU fill lease.
		if ((src_sel != 2 && src_sel != 1) || (dst_sel != 0 && dst_sel != 3) || num_bytes != 4 ||
		    (block_engine && src_sel != 1 && (IsAsyncComputeQueue() || !GuestBlockingImmediateDma(g_current_packet)))) EXIT("GUEST_DMA_DATA_REFUSED shape engine=%u src_sel=%u dst_sel=%u bytes=%u block=%u\n", engine, src_sel, dst_sel, num_bytes, block_engine);
		if (src_sel == 1 && ((src_address_or_offset_or_immediate & 3u) || src_address_or_offset_or_immediate > m_renderer.GetBufferCache().GetGdsBuffer()->Size() - 4)) EXIT("GUEST_DMA_DATA_REFUSED gds_source offset=%llx\n", (unsigned long long)src_address_or_offset_or_immediate);
		// ReadGds has no invalidation: a GDS mapping that is not host-coherent could return stale bytes.
		if (src_sel == 1 && !m_renderer.GetBufferCache().GetGdsBuffer()->IsCoherent()) EXIT("GUEST_DMA_DATA_REFUSED gds_noncoherent\n");
		// WriteData retires GPU work before publishing the immediate value or the word read from GDS.
		const auto value = src_sel == 2 ? static_cast<uint32_t>(src_address_or_offset_or_immediate) : 0u;
		WriteData(dst_address_or_offset, &value, 1, 0x00100200u);
		return;
	}
	// GL2 prefetch: dst_sel bit 2 makes 0x0003022c a register offset, not a guest address.
	constexpr uint64_t GL2PrefetchRegisterOffset    = 0x0003022c;
	constexpr uint8_t  NonMemoryDestinationSelector = 0x4;
	if (num_bytes == 0 || (dst_address_or_offset == GL2PrefetchRegisterOffset &&
	                       (dst_sel & NonMemoryDestinationSelector) != 0)) {
		return;
	}
	auto decode_gds = [](uint8_t selector, bool& is_gds) {
		switch (selector) {
			case 0:
			case 3: is_gds = false; return true;
			case 1: is_gds = true; return true;
			default: return false;
		}
	};
	if (dst_sel == 2) {
		// kNowhere discards the GL2 prefetch destination without a guest-visible write.
		if (src_sel != 3) {
			EXIT("unsupported dmaData nowhere source selector 0x%02" PRIx8 "\n", src_sel);
		}
		return;
	}
	bool dst_gds = false;
	if (!decode_gds(dst_sel, dst_gds)) {
		EXIT("unsupported dmaData destination selector 0x%02" PRIx8 "\n", dst_sel);
	}
	auto& buffer_cache = m_renderer.GetBufferCache();
	if (src_sel == 2) {
		if (!dst_gds) GpuCapture::Touch(dst_address_or_offset, num_bytes, GpuCapture::Out::Dma);
		buffer_cache.FillBuffer(
		    dst_address_or_offset, num_bytes,
		    static_cast<uint32_t>(src_address_or_offset_or_immediate & 0xffffffffu), dst_gds);
		return;
	}
	bool src_gds = false;
	if (!decode_gds(src_sel, src_gds)) {
		EXIT("unsupported dmaData source selector 0x%02" PRIx8 "\n", src_sel);
	}
	if (src_gds && dst_gds) {
		EXIT("unsupported dmaData GDS-to-GDS copy\n");
	}
	if (!src_gds) GpuCapture::Touch(src_address_or_offset_or_immediate, num_bytes);
	if (!dst_gds) GpuCapture::Touch(dst_address_or_offset, num_bytes, GpuCapture::Out::Dma);
	buffer_cache.CopyBuffer(dst_address_or_offset, src_address_or_offset_or_immediate, num_bytes,
	                        dst_gds, src_gds);
}

void GuestGpu::Enqueue(Submission submission) {
	// Biased submissions always carry the lease of their complete command root.
	EXIT_IF(submission.queue_id >= QueueCount || (Common::GuestMemory::base != 0 && submission.type == SubmissionType::Commands && !submission.root));
	if (submission.type == SubmissionType::Commands && submission.queue_id != 0 &&
	    submission.queue_id - 1 < 64 &&
	    ((ComputePreemptMask() >> (submission.queue_id - 1)) & 1u) != 0) {
		m_compute_enqueued.fetch_add(1, std::memory_order_release);
	}
	Common::LockGuard lock(m_queue_mutex);
	EXIT_IF(!m_accepting);
	m_queues[submission.queue_id].push_back(std::move(submission));
	m_submission_count++;
	m_work_available.Signal();
}

void GuestGpu::WaitForIdle() {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	Common::LockGuard lock(m_queue_mutex);
	while (m_processing || !m_commands.empty() || m_submission_count != 0) {
		m_idle.Wait(&m_queue_mutex);
	}
}

bool GuestGpu::WaitForIdle(uint32_t timeout_ms, std::span<const uint32_t* const> may_stay) {
	EXIT_IF(IsGpuThread() || CommandScheduler::InDeferredOperation());
	Common::LockGuard lock(m_queue_mutex);
	uint64_t          stalled_since_us = 0; // this waiter's clock: the GPU thread keeps only a flag
	while (m_processing || !m_commands.empty() || m_submission_count != 0) {
		// A submission queued after the stall started is not blocked yet: the stall flag is stale.
		const bool stalled = m_stalled && !m_processing && m_commands.empty() &&
		                     std::ranges::all_of(m_queues, [](const auto& queue) { return queue.empty() || queue.front().blocked; });
		if (!m_stalled) {
			stalled_since_us = 0;
		} else if (stalled) {
			const auto now = PerfStats::SteadyUs();
			if (stalled_since_us == 0) stalled_since_us = now;
			if (now - stalled_since_us >= uint64_t {timeout_ms} * 1000u) return false;
			const bool expected = std::ranges::all_of(m_queues, [&](const auto& queue) {
				return std::ranges::all_of(queue, [&](const Submission& s) {
					return std::ranges::find(may_stay, s.commands.data()) != may_stay.end();
				});
			});
			if (expected) return true;
		}
		m_idle.WaitFor(&m_queue_mutex, 10000);
	}
	return true;
}

std::string GuestGpu::DescribeQueued() {
	Common::LockGuard lock(m_queue_mutex);
	std::string       out;
	for (uint32_t id = 0; id < QueueCount; id++) {
		for (const auto& s: m_queues[id]) {
			const auto rest = s.execution.RemainingBuffers();
			const auto next = rest.empty() ? std::span<const uint32_t> {} : rest.front();
			out += fmt::format("queue={} commands=0x{:x} dw={} started={} depth={} next=0x{:x}", id,
			                   reinterpret_cast<uint64_t>(s.commands.data()), s.commands.size(), s.started,
			                   rest.size(), reinterpret_cast<uint64_t>(next.data()));
			if (!s.root) {
				for (const auto dw: next.first(std::min<size_t>(next.size(), 8))) out += fmt::format(" {:08x}", dw);
			}
			out += '\n';
		}
	}
	return out;
}

uint32_t GuestGpu::DropQueued() {
	EXIT_IF(IsGpuThread());
	Common::LockGuard lock(m_queue_mutex);
	while (m_processing) m_idle.WaitFor(&m_queue_mutex, 10000);
	const auto dropped = m_submission_count;
	for (auto& queue: m_queues) queue.clear();
	m_submission_count = 0;
	m_idle.SignalAll();
	return dropped;
}

void GuestGpu::ThreadRun(void* data) {
	auto* gpu = static_cast<GuestGpu*>(data);
	EXIT_IF(gpu == nullptr);
	KYTY_PROFILER_THREAD("Thread_Gpu");
	g_gpu_thread = true;
	g_gpu_state  = gpu;
	PerfStats::MarkGpuThread();
#if defined(KYTY_FEX_GUEST)
	Loader::FexGuest::EnableHardwareTsoHostThread("cp");
#endif
	const bool profile_waits = PerfStats::Enabled();
	bool retried_memory_wake = false;
	constexpr unsigned max_release_retries = 2;
	unsigned release_retries = 0;
	bool fallback_episode = false;  // PERF cp_wake_release: a fallback wait since the last progress or idle
	bool g_sleep_episode = false; // PERF g_handoff: a CP sleep on G since the last progress
	static constexpr std::array release_motives {
	    std::pair{"pm4_prefix.transaction.operation_try", PerfStats::Counter::CpWakeReleasePrefixArms},
	    std::pair{"generation.shared_try", PerfStats::Counter::CpWakeReleaseGenerationArms},
	    std::pair{"pm4_read.operation_try", PerfStats::Counter::CpWakeReleaseReadArms},
	    // The prefix refused as a reader; counted and classed as the prefix.
	    std::pair{"pm4_prefix.transaction.shared_try", PerfStats::Counter::CpWakeReleasePrefixArms},
	};
	constexpr unsigned shared_release = 1u << 1 | 1u << 3; // generation.shared_try, pm4_prefix.transaction.shared_try
#if defined(KYTY_FEX_GUEST)
 // Retire constructor fills before the first queued operation, without binding guest registers.
 if (!gpu->m_renderer.GetCommandScheduler().RetireBootstrap()) EXIT("BOOTSTRAP_RETIREMENT_REFUSED\n");
#endif

	for (;;) {
		Submission                   submission;
		CommandEntry                command;
		bool                         should_stop = false;
		{
			std::optional<Common::LockGuard> lock(std::in_place, gpu->m_queue_mutex);
			while (gpu->m_commands.empty() && gpu->m_submission_count == 0 && !gpu->m_stopping) {
				release_retries = 0;
				fallback_episode = false;
				gpu->m_processing = false;
				gpu->m_idle.Signal();
				PerfStats::ScopedTimer wait(PerfStats::Counter::CpEmptyWaitNs, PerfStats::Counter::CpEmptyWaitCount);
				gpu->m_work_available.Wait(&gpu->m_queue_mutex);
			}
			if (gpu->m_stopping && gpu->m_commands.empty() && gpu->m_submission_count == 0) {
				gpu->m_processing = false;
				gpu->m_idle.SignalAll();
				should_stop = true;
			} else if (!gpu->m_commands.empty()) {
				command = std::move(gpu->m_commands.front());
				gpu->m_commands.pop_front();
				EXIT_IF(gpu->m_pending_commands.fetch_sub(1, std::memory_order_acq_rel) == 0);
				gpu->m_processing = true;
			} else {
				int selected_queue = -1;
				for (uint32_t offset = 0; offset < QueueCount; offset++) {
					const auto id = (gpu->m_next_queue + offset) % QueueCount;
					if (!gpu->m_queues[id].empty() && !gpu->m_queues[id].front().blocked) {
						selected_queue = static_cast<int>(id);
						break;
					}
				}
				if (selected_queue < 0) {
					gpu->m_processing = false;
					gpu->m_stalled = true;
					// A wake that came before this wait must not be lost.
					if (!std::exchange(gpu->m_wake_pending, false)) {
						unsigned release_mask = 0;
						int uniform_motive = -1; // index of the one release motive every non-empty head waits on, else -1
						if (Common::GuestMemory::cp_wake_release) {
							bool all_listed = true;
							for (const auto& queue: gpu->m_queues) {
								if (queue.empty()) continue;
								const auto site = queue.front().execution.m_wait_reason.site;
								bool listed = false;
								for (size_t i = 0; i < release_motives.size(); ++i)
									if (site == release_motives[i].first) {
										release_mask |= 1u << i;
										listed = true;
									}
								all_listed = all_listed && listed;
							}
							if (all_listed) uniform_motive = release_mask == 1u ? 0 : release_mask == 2u ? 1 : release_mask == 4u ? 2 : release_mask == 8u ? 3 : -1;
						}
						// A release can leave a conflicting guard or another reader in place.
						const bool use_release_wake = release_mask && release_retries < max_release_retries;
						uint64_t release_ticket = 0;
						if (use_release_wake) {
							release_ticket = LibKernel::Memory::ArmPm4ReleaseWake((release_mask & ~shared_release) != 0, (release_mask & shared_release) != 0, release_retries == 0);
							gpu->m_cp_release_ticket = release_ticket;
							gpu->m_cp_release_signaled = false;
							if (profile_waits && release_ticket) {
								for (size_t i = 0; i < release_motives.size(); ++i)
									if (release_mask & (1u << i)) PerfStats::Add(release_motives[i].second, 1);
							}
						} else if (release_mask && profile_waits) {
							PerfStats::Add(PerfStats::Counter::CpWakeReleaseFallbackWaits, 1);
						}
						bool release_retry = use_release_wake && !release_ticket;
						const bool memory_retry = !release_mask && !retried_memory_wake &&
							std::ranges::any_of(gpu->m_queues, [](const auto& queue) {
								return !queue.empty() && (queue.front().execution.m_waiting_for_memory_operation || queue.front().execution.m_memory_wake);
							});
						// Arm before probing G so an unlock between this probe and sleeping can wake the CP.
						retried_memory_wake = memory_retry && !LibKernel::Memory::ArmPm4MemoryWake();
						if (retried_memory_wake) {
							if (profile_waits) PerfStats::Add(PerfStats::Counter::CpMemoryWakeReady, 1);
						} else if (!release_retry && profile_waits) {
							std::optional<PerfStats::CpWaitReason> reason;
							for (const auto& queue: gpu->m_queues) {
								if (queue.empty()) continue;
								const auto& front = queue.front().execution.m_wait_reason;
								if (reason && *reason != front) {
									reason = PerfStats::CpWaitReason{.stage = "mixed"};
									break;
								}
								reason = front;
							}
							const auto start = std::chrono::steady_clock::now();
							const bool waited = !release_ticket || !LibKernel::Memory::Pm4ReleasePending();
							const bool signaled = waited && gpu->m_work_available.WaitFor(&gpu->m_queue_mutex, 100);
							const auto end = std::chrono::steady_clock::now();
							if (release_ticket) {
								const auto release = LibKernel::Memory::DisarmPm4ReleaseWake();
								gpu->m_cp_release_ticket = 0;
								release_retry = !waited || (signaled && gpu->m_cp_release_signaled);
								PerfStats::Add(PerfStats::Counter::CpWakeReleaseWakes, release_retry);
								if (waited) {
									PerfStats::Add(PerfStats::Counter::CpWakeReleaseDeadlines, !signaled);
									if (release != std::chrono::steady_clock::time_point{} && release <= end) {
										const auto after = std::chrono::duration_cast<std::chrono::nanoseconds>(end - std::max(start, release)).count();
										PerfStats::Add(PerfStats::Counter::CpWakeReleaseAfterSamples, 1);
										PerfStats::Add(PerfStats::Counter::CpWakeReleaseAfterNs, uint64_t(after));
									}
								}
							}
							const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start).count();
							if (release_mask && !use_release_wake) {
								// Fallback after the early retries: waits, ns, then the first one of the episode, by class.
								// Class 3 is "other": the shared prefix motive (3) goes to the prefix class (0).
								const auto base = static_cast<size_t>(PerfStats::Counter::CpWakeReleaseFallbackPrefixWaits) + 4 * static_cast<size_t>(uniform_motive < 0 ? 3 : uniform_motive == 3 ? 0 : uniform_motive);
								PerfStats::Add(static_cast<PerfStats::Counter>(base), 1);
								PerfStats::Add(static_cast<PerfStats::Counter>(base + 1), uint64_t(ns));
								if (!std::exchange(fallback_episode, true)) {
									PerfStats::Add(static_cast<PerfStats::Counter>(base + 2), 1);
									PerfStats::Add(static_cast<PerfStats::Counter>(base + 3), uint64_t(ns));
								}
							}
							if (memory_retry) {
								PerfStats::Add(PerfStats::Counter::CpMemoryWakeSleeps, 1);
								PerfStats::Add(PerfStats::Counter::CpMemoryWakeSleepNs, uint64_t(ns));
								PerfStats::Add(PerfStats::Counter::CpMemoryWakeTimeouts, !signaled);
								if (reason && reason->site == "scalar_read.operation_try") {
									PerfStats::Add(PerfStats::Counter::CpMemoryWakeScalarSleeps, 1);
									PerfStats::Add(PerfStats::Counter::CpMemoryWakeScalarNs, uint64_t(ns));
								}
							}
							if (waited) {
								PerfStats::NoteCpBlockedWait(reason.value_or(PerfStats::CpWaitReason{.stage = "unattributed"}), ns, !signaled);
								if (const auto site = LibKernel::Memory::t_cp_g_site; site != LibKernel::Memory::CpGSite::None)
									LibKernel::Memory::NoteCpGSleep(site, uint64_t(ns), !std::exchange(g_sleep_episode, true));
							}
						} else if (!release_retry) {
							const bool waited = !release_ticket || !LibKernel::Memory::Pm4ReleasePending();
							const bool signaled = waited && gpu->m_work_available.WaitFor(&gpu->m_queue_mutex, 100);
							if (release_ticket) {
								(void)LibKernel::Memory::DisarmPm4ReleaseWake();
								gpu->m_cp_release_ticket = 0;
								release_retry = !waited || (signaled && gpu->m_cp_release_signaled);
							}
						}
						if (release_retry) {
							EXIT_IF(release_retries >= max_release_retries);
							++release_retries;
						}
						if (memory_retry) LibKernel::Memory::DisarmPm4MemoryWake();
					}
					for (auto& queue: gpu->m_queues) {
						if (!queue.empty()) {
							queue.front().blocked = false;
						}
					}
					continue;
				}
				auto& queue = gpu->m_queues[static_cast<uint32_t>(selected_queue)];
				submission  = std::move(queue.front());
				queue.pop_front();
				gpu->m_submission_count--;
				gpu->m_next_queue = (static_cast<uint32_t>(selected_queue) + 1) % QueueCount;
				gpu->m_processing = true;
			}
		}
		if (should_stop) {
			(void)gpu->m_renderer.PublishRetainedGuestImage();
            gpu->m_renderer.GetCommandScheduler().CancelGpuCodePreparation(LibKernel::Memory::GpuCodePreparation::CancelReason::ThreadRunStop);
            gpu->m_gfx_cp->Reset();
            for (auto& cp:gpu->m_compute_cp) if (cp) cp->Reset();
			gpu->m_gfx_cp->BufferWait();
			g_gpu_state  = nullptr;
			g_gpu_thread = false;
			return;
		}

		if (command.operation) {
			retried_memory_wake = false;
			EXIT_IF(g_current_processor != nullptr);
			if (!command.Withdrawn()) { // nothing to run, no preparation to cancel
				PerfStats::ScopedTimer busy(PerfStats::Counter::GpuBusyNs);
				Common::DebugCounters::ScopedTimer overlay_busy(
				    Common::DebugCounters::Counter::GpuThreadBusyNs);
				CpSplitProf::BusyBegin();
				gpu->m_renderer.GetRenderExecutor().PublishResidentGuestComputePair();
				if (command.origin!=LibKernel::Memory::CommandOriginGuest::RetainedImageFault || gpu->m_parked_guest_compute_submit) {
					gpu->PublishParkedGuestCompute();
					if (gpu->m_renderer.HasPartialRetainedGuestImages()) (void)gpu->m_renderer.PublishRetainedGuestImage();
				}
				const bool set_flip=command.origin==LibKernel::Memory::CommandOriginGuest::SetFlipAgcDcb;
				if (set_flip) LibKernel::Memory::g_set_flip_cp_phase.store("thread_run_drain",std::memory_order_release);
				CpPipeline::Drain();
				if (set_flip) LibKernel::Memory::g_set_flip_cp_phase.store("thread_run_host_copy",std::memory_order_release);
				RecorderHostCopy::DrainPending();
				if (set_flip) LibKernel::Memory::g_set_flip_cp_phase.store("thread_run_cancel",std::memory_order_release);
				if (gpu->m_renderer.GetCommandScheduler().CancelGpuCodePreparation(LibKernel::Memory::GpuCodeCommandCancelReason(LibKernel::Memory::GpuCodePreparation::CancelReason::ThreadRunCommand,command.origin)))
					NoteReadRecapture(PerfStats::Counter::ResidentReadThreadRun, command.origin, command.fault_service, command.size);
				{
					command.operation();
				}
				CpSplitProf::BusyEnd();
			}
			PerfStats::MaybeReport();

			Common::LockGuard lock(gpu->m_queue_mutex);
			gpu->m_processing        = false;
			gpu->m_stalled           = false;
			if (gpu->m_commands.empty() && gpu->m_submission_count == 0) {
				gpu->m_idle.SignalAll();
			}
			continue;
		}

		bool complete = false;
		{
			PerfStats::ScopedTimer busy(PerfStats::Counter::GpuBusyNs);
			Common::DebugCounters::ScopedTimer overlay_busy(
			    Common::DebugCounters::Counter::GpuThreadBusyNs);
			CpSplitProf::BusyBegin();
			LibKernel::Memory::t_cp_g_site = LibKernel::Memory::CpGSite::None;
			complete = gpu->Process(submission);
			CpSplitProf::BusyEnd();
		}
		PerfStats::MaybeReport();

		Common::LockGuard lock(gpu->m_queue_mutex);
		if (complete || submission.execution.MadeProgress()) {
			gpu->m_stalled = false;
			retried_memory_wake = false;
			release_retries = 0;
			fallback_episode = false;
			g_sleep_episode = false;
		}
		if (!complete) {
			// A yielded submission can resume as soon as the compute queues were served.
			submission.blocked = !submission.yielded;
			submission.yielded = false;
			gpu->m_queues[submission.queue_id].push_front(std::move(submission));
			gpu->m_submission_count++;
		} else {
			for (auto& queue: gpu->m_queues) {
				if (!queue.empty()) {
					queue.front().blocked = false;
				}
			}
		}
		gpu->m_processing = false;
		if (gpu->m_commands.empty() && gpu->m_submission_count == 0) {
			gpu->m_idle.SignalAll();
		}
	}
}

bool GuestGpu::Process(Submission& submission) {
	auto& scheduler = m_renderer.GetCommandScheduler();
	if (m_renderer.HasPartialRetainedGuestImages()) (void)m_renderer.PublishRetainedGuestImage();
	if (submission.type != SubmissionType::Commands) PublishParkedGuestCompute();
	const bool first_slice = !submission.started;
	auto&      cp          = GetProcessor(submission.queue_id);

	if (!cp.GpuCodeSliceAllowed()) {
		// A refused slice must not replenish the release retry budget with stale progress.
		if (Common::GuestMemory::cp_wake_release) submission.execution.m_made_progress = false;
		submission.execution.m_wait_reason = {};
		submission.execution.m_waiting_for_memory_operation = false;
		submission.execution.m_memory_wake = false;
		submission.execution.RecordGpuCodeSuspension("submission_slice");
		if (auto& pending = submission.execution.m_gpu_code_pending) ++pending->slice_refusals;
		return false;
	}

	// KYTY_CP_PIPELINE: the scheduler and caches change hands at submission boundaries.
	CpPipeline::Drain();
	NoteStreamPacket(); // the guest wrote what this submission reads before submitting it
	// After the drain: the previous slice's guest reads are attributed to its own submission.
	if (Common::GuestMemory::base == 0 && GpuCapture::Recording() && submission.type == SubmissionType::Commands) {
		const uint32_t queue = submission.queue_id == 0 ? 0 : ComputeQueueBase + submission.queue_id - 1;
		std::vector<uint32_t> pending;
		if (submission.started && submission.capture_submit != UINT32_MAX) pending.push_back(submission.capture_submit);
		{
			Common::LockGuard lock(m_queue_mutex);
			for (const auto& queue: m_queues) {
				for (const auto& queued: queue) {
					if (queued.capture_submit != UINT32_MAX) pending.push_back(queued.capture_submit);
				}
			}
		}
		if (GpuCapture::AtScopeBoundary(!submission.started || submission.capture_submit == UINT32_MAX, pending)) {
			CaptureBoundary(false);
		}
		if (!GpuCapture::Recording()) {
			// The scope ended before this submission.
		} else if (!submission.started) {
			submission.capture_submit = GpuCapture::RecordSubmit(submission.commands, queue);
		} else {
			if (submission.capture_submit == UINT32_MAX) {
				// Started before the recording (a wait across the frame boundary): one Submit per
				// remaining buffer, innermost first, replayed in that order on the same queue.
				// shortcut: CP registers the submission set before the frame are not recorded.
				for (const auto rest: submission.execution.RemainingBuffers()) {
					if (rest.empty()) continue;
					const auto index = GpuCapture::RecordSubmit(rest, queue);
					if (submission.capture_submit == UINT32_MAX) submission.capture_submit = index;
				}
			}
			if (submission.capture_submit != UINT32_MAX) GpuCapture::ResumeSubmit(submission.capture_submit);
		}
	}
	if (first_slice && submission.type == SubmissionType::Commands) cp.SetSubmitId(++m_submit_id);
	submission.started = true;
	FlushBatchedUploads();
	cp.BufferInit();
	bool complete = true;
	bool retained_on_submit = false;

	switch (submission.type) {
		case SubmissionType::Commands: {
			if (first_slice) CheckFirstWords(submission);
			// Identity view: the root cursor takes the submit's registration; it ends when the CP leaves the root (end or chain).
			if (submission.identity_pm4 && submission.execution.m_buffer_stack.empty())
				submission.execution.m_buffer_stack.push_back({submission.commands, 0, std::move(submission.identity_pm4)});
			complete =
			    cp.Process(submission.execution, submission.commands) == Pm4ProcessResult::Complete;
			// Only graphics yields (before a sync packet) to queued compute work.
			submission.yielded = submission.execution.Yielded();
			if (submission.execution.MadeProgress()) {
				constexpr bool retire_on_submit = Common::GuestMemory::FexBuild; // frozen at its validated value
				// Biased uploads read from their resource lease and never leave batched copies
				// for after the flush. Pin a completed root to the tick that consumed it.
				retained_on_submit = retire_on_submit && complete && submission.root &&
				                     Common::GuestMemory::base != 0 && !BufferCache::ReprotectBatchEnabled();
				if (retained_on_submit) {
					scheduler.RetainGuestRootGuest(submission.root);
				}
				// A suspended submission keeps its guest root until it resumes.
				cp.BufferFlush(std::source_location::current(), !complete && Common::GuestMemory::base != 0);
			}
			break;
		}
		case SubmissionType::FlipPreparation:
			cp.PrepareCpuFlip(submission.flip_request_id);
			break;
		case SubmissionType::SuspendPoint:
			PerfStats::Add(PerfStats::Counter::Frames, 1);
			if (Common::GuestMemory::base && PerfStats::GuestComputeFlowEnabled()) PerfStats::GuestComputeFlow('F', 0, 0, 0);
			// Age caches at the frame boundary, not once per command list.
			m_renderer.RunGarbageCollector();
			m_flip_gc.SuspendPoint();
			cp.BufferFlush();
			cp.Reset();
			if (Common::GuestMemory::base == 0 && GpuCapture::Enabled()) CaptureBoundary(true);
			// Like completion labels, the point has executed once the CP has submitted every
			// packet before it, without waiting for the host GPU.
			m_suspend_point_ready.release();
			break;
	}

	if (complete && submission.root) {
		if (retained_on_submit) {
			submission.root.reset();
		} else {
			m_renderer.GetCommandScheduler().RetainGuestRootGuest(std::move(submission.root));
		}
		submission.execution.ReleaseGuestRoot();
	}
	// KYTY_REPROTECT_BATCH: nothing batched outlives a slice (the guest may resume at its end).
	FlushBatchedUploads();
	// A flip without a suspend point since the previous one: age the caches once its list is done.
	if (complete && submission.type != SubmissionType::SuspendPoint && m_flip_gc.Take() &&
	    FlipGcEnabled()) {
		m_renderer.RunGarbageCollector();
	}
	return complete;
}

void GuestGpu::CaptureBoundary(bool frame_end) {
	std::vector<uint32_t> in_flight;
	uint32_t              started_before = 0;
	{
		Common::LockGuard lock(m_queue_mutex);
		for (const auto& queue: m_queues) {
			for (const auto& queued: queue) {
				if (queued.capture_submit != UINT32_MAX) in_flight.push_back(queued.capture_submit);
				started_before += queued.started ? 1 : 0;
			}
		}
	}
	const auto publish = [this](std::vector<GpuCapture::Unpublished>& skipped, std::vector<GpuCapture::Published>& written) {
		m_renderer.GetTextureCache().DownloadGpuModified(&skipped, &written);
		m_renderer.GetBufferCache().ReadGpuModified();
	};
	const auto cp_states = [this] {
		std::vector<GpuCapture::CpState> states {{0, m_gfx_cp->SaveState()}};
		for (uint32_t i = 0; i < ComputeQueueCount; i++) {
			if (m_compute_cp[i] != nullptr) states.push_back({ComputeQueueBase + i, m_compute_cp[i]->SaveState()});
		}
		return states;
	};
	if (frame_end) {
		GpuCapture::FrameBoundary(publish, cp_states, in_flight, started_before);
	} else {
		GpuCapture::ScopeBoundary(publish, cp_states, in_flight);
	}
}

Pm4ProcessResult CommandProcessor::Process(Pm4Execution&             execution,
                                           std::span<const uint32_t> commands) {
	KYTY_PROFILER_BLOCK("CommandProcessor::Process");
	EXIT_IF(g_current_execution != nullptr);
	EXIT_IF(commands.size() > UINT32_MAX);
	if (execution.m_buffer_stack.empty() && !commands.empty()) {
		execution.m_buffer_stack.push_back({commands});
	}
	bool resuming_retained = false;
	if (g_gpu_state != nullptr) {
		auto& parked_submit = g_gpu_state->m_parked_guest_compute_submit;
		resuming_retained = parked_submit && parked_submit == m_submit_id;
		if (resuming_retained) {
			parked_submit = 0;
			if (PerfStats::BindProfEnabled()) std::fprintf(stderr,"GUEST_COMPUTE_RETAINED_PARK_RESUME submit=%" PRIu64 "\n",m_submit_id);
		} else if (execution.m_yielded || execution.m_waiting_for_memory_operation) {
			// A command from another queue may have published while this execution was parked.
			execution.m_compute_continuation_probe.reset();
		}
		if (!execution.HasGuestRoot()) g_gpu_state->PublishParkedGuestCompute();
	}
	// Yielding to compute is this emulator's choice: only then does a slice go on with the remembered label.
	if (!execution.m_yielded) {
		m_label_write = {};
	}
	execution.m_suspended     = false;
	execution.m_wait_reason   = {};
	execution.m_waiting_for_memory_operation = false;
	execution.m_memory_wake = false;
	execution.m_made_progress = false;
	execution.m_yielded       = false;

	struct ExecutionScope {
		ExecutionScope(CommandProcessor& processor, Pm4Execution& execution) {
			g_current_processor = &processor;
			g_current_execution = &execution;
		}
		~ExecutionScope() {
			g_current_execution = nullptr;
			g_current_processor = nullptr;
		}
	} execution_scope(*this, execution);

	ProcessPm4(execution);
	m_renderer.GetRenderExecutor().PublishResidentGuestComputePair();
	execution.AbandonIndirectComputeGroup(execution.m_yielded ? "queue_yield" : execution.m_suspended ? "suspended" : "slice_end");
	const auto& probe = execution.m_compute_continuation_probe;
	if (g_gpu_state != nullptr && !g_gpu_state->m_parked_guest_compute_submit && !resuming_retained &&
	    execution.HasGuestRoot() && m_submit_id && (execution.m_yielded || execution.m_waiting_for_memory_operation) &&
	    probe && probe->packets.GlobalWriteback() && execution.m_buffer_stack.size() == 1 &&
	    execution.m_buffer_stack.back().offset_dw == probe->next_offset &&
	    !m_renderer.RetainedGuestImageRange().Empty() && !m_renderer.GuestComputeOwner() &&
	    !m_renderer.GetOcclusionQueries().HasPendingDumps() && !BufferCache::ReprotectBatchEnabled() &&
	    !GetScheduler().GpuCodePreparing() && GetScheduler().NoPrivateCallbacksGuest()) {
		// The detached writer is already retired and its watch stays armed while another queue runs.
		g_gpu_state->m_parked_guest_compute_submit = m_submit_id;
		if (PerfStats::BindProfEnabled()) std::fprintf(stderr,"GUEST_COMPUTE_RETAINED_PARK submit=%" PRIu64 " root=%" PRIx64 " offset=%u reason=%s\n",m_submit_id,execution.GuestRootAddress(),probe->next_offset,execution.m_yielded ? "yield" : "packet_copy");
		return Pm4ProcessResult::Blocked;
	}
	if (g_gpu_state == nullptr || !g_gpu_state->m_parked_guest_compute_submit) {
		(void)m_renderer.PublishRetainedGuestImage();
	}
	execution.m_compute_continuation_probe.reset();
	return execution.m_buffer_stack.empty() ? Pm4ProcessResult::Complete
	                                        : Pm4ProcessResult::Blocked;
}

void CommandProcessor::ProcessIndirectBuffer(std::span<const uint32_t> commands, bool chain) {
	EXIT_IF(g_current_execution == nullptr);
	EXIT_IF(!g_current_execution->m_next_buffer.empty());
	// Identity view: the buffer (IB, CALL, chain or branch) is registered before any read, from its decoding until the CP leaves
	// it, so no queued VM command runs in between. A pending mutation over it suspends the packet, which runs again.
	std::shared_ptr<const void> identity;
	if (!commands.empty()) {
		auto status = LibKernel::Memory::DirectCpuStatus::Ready;
		identity = LibKernel::Memory::RetainIdentityPm4(reinterpret_cast<uint64_t>(commands.data()), commands.size_bytes(), &status);
		if (status == LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable)
			EXIT("IDENTITY_PM4_REFUSED reason=pending_poisoned address=%llx dwords=%zx chain=%d\n", static_cast<unsigned long long>(reinterpret_cast<uint64_t>(commands.data())), commands.size(), int(chain));
		if (status == LibKernel::Memory::DirectCpuStatus::AccessDenied)
			EXIT("IDENTITY_PM4_REFUSED reason=unreadable address=%llx dwords=%zx chain=%d\n", static_cast<unsigned long long>(reinterpret_cast<uint64_t>(commands.data())), commands.size(), int(chain));
		if (status == LibKernel::Memory::DirectCpuStatus::RetryMutation) g_current_execution->m_memory_wake = true; // woken when G is released
		if (SuspendPm4(status)) return;
	}
	GpuCapture::Touch(reinterpret_cast<uint64_t>(commands.data()), commands.size_bytes());
	if (chain && commands.empty()) {
		// An empty chain still terminates the calling stream after this packet.
		auto& caller = g_current_execution->m_buffer_stack.back();
		EXIT_IF(caller.offset_dw >= caller.commands.size());
		const auto packet_words = KYTY_PM4_LEN(caller.commands[caller.offset_dw]);
		EXIT_IF(packet_words > caller.commands.size() - caller.offset_dw);
		caller.commands = caller.commands.first(caller.offset_dw + packet_words);
	}
	g_current_execution->m_next_buffer = commands;
	g_current_execution->m_next_identity_pm4 = std::move(identity);
	g_current_execution->m_chain       = chain;
}

void CommandProcessor::SuspendPm4() {
	EXIT_IF(g_current_execution == nullptr);
	g_current_execution->m_suspended = true;
}

bool CommandProcessor::SuspendPm4(LibKernel::Memory::DirectCpuStatus status) {
 EXIT_IF(g_current_execution == nullptr);
 return g_current_execution->SuspendForRetry(status);
}

#if defined(KYTY_FEX_TEST_HOOKS)
bool CommandProcessor::SuspendPm4ForTest(Pm4Execution& execution,LibKernel::Memory::DirectCpuStatus status) {
 struct ExecutionScope {
  Pm4Execution* previous=g_current_execution;
  explicit ExecutionScope(Pm4Execution& current) { g_current_execution=&current; }
  ~ExecutionScope() { g_current_execution=previous; }
 } scope(execution);
 return SuspendPm4(status);
}
#endif

static bool IsYieldPoint(uint32_t opcode) {
	switch (opcode) {
		case Pm4::IT_WAIT_REG_MEM:
		case Pm4::IT_WAIT_REG_MEM_64:
		case Pm4::IT_MEM_SEMAPHORE:
		case Pm4::IT_EVENT_WRITE:
		case Pm4::IT_RELEASE_MEM:
		case Pm4::IT_ACQUIRE_MEM: return true;
		default: return false;
	}
}

// KYTY_CP_PIPELINE: packets the front runs while draws are queued (register writes, fetcher,
// direct draws). Every other packet drains the queue first.
static bool IsPipelinedPacket(uint32_t opcode, uint32_t custom) {
	switch (opcode) {
		case Pm4::IT_NOP: return custom == Pm4::R_ZERO || custom == Pm4::R_CONTEXT_STATE;
		case Pm4::IT_SET_BASE:
		case Pm4::IT_CLEAR_STATE:
		case Pm4::IT_INDEX_BASE:
		case Pm4::IT_INDEX_BUFFER_SIZE:
		case Pm4::IT_INDEX_TYPE:
		case Pm4::IT_NUM_INSTANCES:
		case Pm4::IT_DRAW_INDEX_2:
		case Pm4::IT_DRAW_INDEX_OFFSET_2:
		case Pm4::IT_DRAW_INDEX_MULTI_INST:
		case Pm4::IT_DRAW_INDEX_AUTO:
		case Pm4::IT_INDIRECT_BUFFER:
		case Pm4::IT_SET_CONTEXT_REG:
		case Pm4::IT_SET_SH_REG:
		case Pm4::IT_SET_UCONFIG_REG:
		case Pm4::IT_SET_UCONFIG_REG_INDEX:
		case Pm4::IT_SET_CONTEXT_REG_INDIRECT:
		case Pm4::IT_SET_SH_REG_INDIRECT:
		case Pm4::IT_SET_UCONFIG_REG_INDIRECT: return true;
		default: return false;
	}
}

// Packets that keep the label the queue wrote last for a later wait: they write no guest memory and
// order the queue with no other agent. A wait decides itself.
static bool KeepsLabelWrite(uint32_t opcode, uint32_t custom) {
	switch (opcode) {
		case Pm4::IT_NOP: return custom == Pm4::R_ZERO || custom == Pm4::R_PUSH_MARKER || custom == Pm4::R_POP_MARKER;
		case Pm4::IT_SET_CONTEXT_REG:
		case Pm4::IT_SET_SH_REG:
		case Pm4::IT_SET_UCONFIG_REG:
		case Pm4::IT_SET_UCONFIG_REG_INDEX:
		case Pm4::IT_WAIT_REG_MEM:
		case Pm4::IT_WAIT_REG_MEM_64: return true;
		default: return false;
	}
}

// KYTY_REPROTECT_BATCH: non-pipelined packets that are guest sync points, i.e. after which the guest
// may observe command-processor progress or the command processor waits for the guest (labels,
// memory writes, flips and other custom packets, memory waits). Dispatches, indirect draws and cache
// or state packets are not: batched re-protections stay pending across them.
static bool IsSyncPointPacket(uint32_t opcode) {
	switch (opcode) {
		case Pm4::IT_DISPATCH_DIRECT:
		case Pm4::IT_DISPATCH_INDIRECT:
		case Pm4::IT_DRAW_INDIRECT:
		case Pm4::IT_DRAW_INDEX_INDIRECT:
		case Pm4::IT_DRAW_INDIRECT_MULTI:
		case Pm4::IT_DRAW_INDEX_INDIRECT_MULTI:
		case Pm4::IT_DISPATCH_DRAW:
		case Pm4::IT_CONTEXT_CONTROL:
		case Pm4::IT_PFP_SYNC_ME:
		case Pm4::IT_ACQUIRE_MEM:
		case Pm4::IT_SURFACE_SYNC:
		case Pm4::IT_SET_PREDICATION:
		case Pm4::IT_SET_CONFIG_REG:
		case Pm4::IT_SET_QUEUE_REG: return false;
		default: return true;
	}
}

static constexpr uint32_t GuestLodStatsReportSize=0x840;

#include "graphics/guest_gpu/command_processor/guestPm4Packets.inc.h"

static void ReportGuestLodStats(GuestGpu& gpu, uint64_t address) {
 using namespace LibKernel::Memory;
 using Status=DirectCpuStatus;
 GpuCodeRefusal refusal{};
 const GpuCodeRefusalScope scope(refusal);
 const auto require=[&](const char* phase,Status status) {
  if(status!=Status::Ready) EXIT("GUEST_LOD_STATS_REFUSED phase=%s address=%" PRIx64 " status=%u site=%s\n",
                                phase,address,unsigned(status),refusal.site ? refusal.site : "absent");
 };
 enum class UnmapRetry { None, BeforeLease, Retired };
 using Selection=GuestGpu::RuntimeUnmapSelection;
 DirectCpuLease target;
 const auto retry=[&](const char* phase,auto effect,UnmapRetry unmap_retry=UnmapRetry::None) {
  const auto deadline=std::chrono::steady_clock::now()+LibKernel::Memory::GuestStallLimit;
  auto status=Status::RetryAuthority;
  unsigned attempts=0;
  GpuCodeRefusal first_epoch_busy{},last_epoch_busy{};
  do {
   refusal={};
   status=effect();
   if(refusal.site && std::string_view(refusal.site)=="authority.retry.epoch_try" && refusal.details[1]) {
    if(!first_epoch_busy.site) first_epoch_busy=refusal;
    last_epoch_busy=refusal;
   }
   ++attempts;
   if(status!=Status::RetryAuthority && status!=Status::RetryMutation) break;
   const bool before_lease=unmap_retry==UnmapRetry::BeforeLease && status==Status::RetryMutation;
   if((before_lease || unmap_retry==UnmapRetry::Retired) && std::chrono::steady_clock::now()<deadline) {
    GpuCodeRefusal unmap_refusal{};
    const GpuCodeRefusalScope unmap_scope(unmap_refusal);
    // A release holding E or the VM lock can queue behind a fault service (ReadMemory).
    const bool either=before_lease || status==Status::RetryAuthority;
    const auto selection=!either ? Selection::ReleaseOnly : Selection::Either;
    const auto origin=gpu.ProcessOneRuntimeUnmap(deadline,selection);
    if(origin!=CommandOriginGuest::Unknown) {
     static std::atomic_uint logged=0;
     if(logged.fetch_add(1,std::memory_order_relaxed)<8) std::fprintf(stderr,"GUEST_LOD_STATS_RUNTIME_UNMAP phase=%s origin=%u acknowledged=1\n",phase,unsigned(origin));
    }
   }
   std::this_thread::sleep_for(std::chrono::milliseconds(1));
  } while(std::chrono::steady_clock::now()<deadline);
  if(status!=Status::Ready) {
   gpu.LogRetryWitness("GUEST_LOD_STATS_EPOCH","GUEST_LOD_STATS_QUEUE",first_epoch_busy,last_epoch_busy);
   EXIT("GUEST_LOD_STATS_REFUSED phase=%s%s address=%" PRIx64 " status=%u site=%s attempts=%u\n",
        phase,status==Status::RetryAuthority || status==Status::RetryMutation ? "_timeout" : "",address,unsigned(status),refusal.site ? refusal.site : "absent",attempts);
  }
 };

 // A Runtime allocation or release can own the VM operation lock while waiting for this GPU thread.
 // No report lease or bytes are retained until acquisition succeeds.
 retry("acquire",[&] { return AcquireDirectGpuDrawWriteSpan(address,GuestLodStatsReportSize,target); },UnmapRetry::BeforeLease);
 retry("prepare",[&] { return PrepareDirectCpu(target); });
 refusal={};
 require("retire",WaitDirectCpuWriteCompletion(target,nullptr,std::chrono::steady_clock::now()+std::chrono::seconds(10)));

 std::array<uint8_t,GuestLodStatsReportSize> before;
 DirectGpuDrawAttachment attachment{&target,before,{}};
 // After retirement, service a qualified Runtime unmap that may be holding E or the VM lock.
 retry("capture",[&] { return CaptureDirectGpuDrawAttachments(std::span(&attachment,1)); },UnmapRetry::Retired);
 // The report packet follows a DMA clearing the completion word.
 uint32_t completion;
 std::memcpy(&completion,before.data(),sizeof(completion));
 if(completion!=0) EXIT("GUEST_LOD_STATS_REFUSED phase=completion_not_clear address=%" PRIx64 " value=%u\n",address,completion);

 alignas(64) std::array<uint8_t,GuestLodStatsReportSize> report;
 MipStats::Report(report.data(),GuestLodStatsReportSize,true);
 attachment.after=report;
 attachment.completion_word_last=true;
 // Retry the staged bytes only. Report has already reset the counters.
 retry("publish",[&] { return CommitDirectGpuDrawAttachments(std::span(&attachment,1)); },UnmapRetry::Retired);
}

bool Pm4Execution::SuspendForRetry(LibKernel::Memory::DirectCpuStatus status) noexcept {
 using S=LibKernel::Memory::DirectCpuStatus;
 if (status!=S::RetryMutation && status!=S::RetryAuthority) return false;
 if (PerfStats::Enabled()) {
  PerfStats::Add(status == S::RetryMutation ? PerfStats::Counter::CpRetryMutation : PerfStats::Counter::CpRetryAuthority, 1);
  if (m_wait_reason.status < 0) m_wait_reason.status = int(status);
 }
 m_suspended=true;
 return true;
}

void Pm4Execution::AbandonIndirectComputeGroup(const char* phase,LibKernel::Memory::DirectCpuStatus status,const char* site) noexcept {
 if(!m_indirect_compute_group) return;
 if(PerfStats::BindProfEnabled()) {
  const auto cursor=m_buffer_stack.empty() ? UINT32_MAX : m_buffer_stack.back().offset_dw;
  const auto now=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch());
  std::fprintf(stderr,"GUEST_INDIRECT_COMPUTE_HANDOFF_ABANDONED phase=%s status=%u site=%s root=%" PRIx64 " producer=%u cursor=%u steady_us=%" PRId64 "\n",
               phase,unsigned(status),site ? site : "none",GuestRootAddress(),m_indirect_compute_group->offset,cursor,int64_t(now.count()));
 }
 m_indirect_compute_group.reset();
}

bool Pm4Execution::SuspendIndirectComputeGroupForRetry(LibKernel::Memory::DirectCpuStatus status,const char* site,std::chrono::steady_clock::time_point now) noexcept {
 if(status!=LibKernel::Memory::DirectCpuStatus::RetryMutation || !m_gpu_code_pending ||
    m_gpu_code_pending->indirect_group_retried || now>=m_gpu_code_pending->deadline) return false;
 m_gpu_code_pending->indirect_group_retried=true;
 RecordGpuCodeSuspension("indirect_compute_group",status,site,now);
 return SuspendForRetry(status);
}

Pm4Execution& Pm4Execution::operator=(Pm4Execution&& other) noexcept {
 if(this==&other) return *this;
 m_compute_continuation_probe=std::exchange(other.m_compute_continuation_probe,std::nullopt);
 m_indirect_compute_group=std::exchange(other.m_indirect_compute_group,std::nullopt);
 m_gpu_code_pending=std::exchange(other.m_gpu_code_pending,std::nullopt);m_scalar_pending=std::exchange(other.m_scalar_pending,std::nullopt);
 m_wait_reason=std::exchange(other.m_wait_reason,{});
 m_waiting_for_memory_operation=std::exchange(other.m_waiting_for_memory_operation,false);
 m_memory_wake=std::exchange(other.m_memory_wake,false);
 m_scalar_read_refused_since=std::exchange(other.m_scalar_read_refused_since,{});
 m_indirect_draw_pending=std::exchange(other.m_indirect_draw_pending,std::nullopt);
 m_direct_write_pending=std::exchange(other.m_direct_write_pending,std::nullopt);
 m_root_owner=std::move(other.m_root_owner);m_buffer_stack=std::move(other.m_buffer_stack);m_next_buffer=std::exchange(other.m_next_buffer,{});m_next_identity_pm4=std::move(other.m_next_identity_pm4);
 m_chain=std::exchange(other.m_chain,false);m_suspended=std::exchange(other.m_suspended,false);m_made_progress=std::exchange(other.m_made_progress,false);m_yielded=std::exchange(other.m_yielded,false);
 return *this;
}
bool Pm4Execution::DirectWriteIdentity(uint64_t submit,std::span<const uint32_t> packet,bool copied) const {
 if(!m_direct_write_pending) return true;
 const auto& pending=*m_direct_write_pending;
 return HasGuestRoot() && pending.root==GuestRootAddress() && pending.submit==submit && pending.domain==Common::GuestMemory::base &&
        m_buffer_stack.size()==1 && m_buffer_stack.back().offset_dw==pending.offset &&
        m_buffer_stack.back().commands.data()==GuestRootCommands().data() &&
        m_buffer_stack.back().commands.size()==GuestRootCommands().size() &&
        std::chrono::steady_clock::now()<pending.deadline && (!copied || std::ranges::equal(packet,pending.packet));
}
bool Pm4Execution::ScalarIdentity(uint64_t submit,std::span<const uint32_t> packet) const {
 using namespace LibKernel::Memory;
 if(!m_scalar_pending) return true;
 const auto& pending=*m_scalar_pending;const auto root=GuestRootCommands();
 const auto refuse=[&](const char* site) { GpuCodeRefuse(site,"selected_submit,submit,selected_domain,domain,selected_root,selected_root_words,selected_offset,selected_count,packet_count,depth",{pending.submit,submit,pending.domain,Common::GuestMemory::base,pending.root,pending.root_words,pending.offset,pending.count,packet.size(),m_buffer_stack.size()},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);return false; };
 if(std::chrono::steady_clock::now()>=pending.deadline) return refuse("pm4_prefix.identity.expired");
 if(!m_root_owner) return refuse("pm4_prefix.identity.owner_absent");
 if(pending.domain!=Common::GuestMemory::base) return refuse("pm4_prefix.identity.domain");
 if(pending.submit!=submit) return refuse("pm4_prefix.identity.submit");
 if(pending.owner!=m_root_owner.get()) return refuse("pm4_prefix.identity.owner");
 if(pending.root!=GuestRootAddress()) return refuse("pm4_prefix.identity.root");
 if(pending.canonical!=root.data()) return refuse("pm4_prefix.identity.canonical");
 if(pending.root_words!=root.size()) return refuse("pm4_prefix.identity.root_words");
 if(m_buffer_stack.size()!=1) return refuse("pm4_prefix.identity.depth");
 const auto& cursor=m_buffer_stack.back();
 if(cursor.commands.data()!=root.data()) return refuse("pm4_prefix.identity.cursor_canonical");
 if(cursor.commands.size()!=root.size()) return refuse("pm4_prefix.identity.cursor_words");
 if(cursor.offset_dw!=pending.offset) return refuse("pm4_prefix.identity.cursor_offset");
 if(packet.empty()) return true;
 if(packet.size()!=pending.count) return refuse("pm4_prefix.identity.packet_count");
 if(!std::equal(packet.begin(),packet.end(),pending.packet.begin())) return refuse("pm4_prefix.identity.packet_changed");
 return true;
}
LibKernel::Memory::DirectCpuStatus Pm4Execution::AcquirePm4Prefix(uint64_t submit,std::span<const uint32_t> packet,LibKernel::Memory::DirectPm4Write& transaction,bool block) {
 using namespace LibKernel::Memory;
 const auto refuse=[&](const char* site) { GpuCodeRefuse(site,"submit,domain,owner_present,depth,packet_count,pending_present,none,none,none,none",{submit,Common::GuestMemory::base,uint64_t(bool(m_root_owner)),m_buffer_stack.size(),packet.size(),uint64_t(m_scalar_pending.has_value())},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable);m_scalar_pending.reset();return DirectCpuStatus::CoherenceUnavailable; };
 const std::shared_ptr<const DirectPm4ReadLease> empty;
 if(!submit) return refuse("pm4_prefix.acquire.submit_absent");
 if(!Common::GuestMemory::base) return refuse("pm4_prefix.acquire.domain_absent");
 if(!m_root_owner) return refuse("pm4_prefix.acquire.owner_absent");
 if(!m_root_owner.owner_before(empty) && !empty.owner_before(m_root_owner)) return refuse("pm4_prefix.acquire.owner_control_block");
 if(m_buffer_stack.size()!=1) return refuse("pm4_prefix.acquire.depth");
 if(!GuestPacketSupported(packet,true)) return refuse("pm4_prefix.acquire.packet_unsupported");
 if(!ScalarIdentity(submit,packet)) return refuse("pm4_prefix.acquire.identity_return");
 const auto root=GuestRootCommands();const auto& cursor=m_buffer_stack.back();
 if(root.size()>UINT32_MAX) return refuse("pm4_prefix.acquire.root_word_limit");
 if(cursor.commands.data()!=root.data()) return refuse("pm4_prefix.acquire.cursor_canonical");
 if(cursor.commands.size()!=root.size()) return refuse("pm4_prefix.acquire.cursor_words");
 if(cursor.offset_dw>root.size()) return refuse("pm4_prefix.acquire.cursor_bounds");
 if(packet.size()>root.size()-cursor.offset_dw) return refuse("pm4_prefix.acquire.packet_bounds");
 uint64_t address=0;uint32_t width=0;
 if(packet.size()==5 && packet[0]==0xc0033700u) { address=uint64_t(packet[2])|(uint64_t(packet[3])<<32);width=4; }
 else if(packet.size()==7 && packet[0]==0xc0055000u) { address=uint64_t(packet[4])|(uint64_t(packet[5])<<32);width=4; }
 else if(packet.size()==8 && (packet[0]==0xc0061060u || packet[0]==0xc0064900u)) {
  const auto data_sel=(packet[2]>>29)&7;
  if(!data_sel || data_sel>3) return refuse("pm4_prefix.acquire.data_sel");
#if !defined(__aarch64__) || !defined(KYTY_FEX_GUEST)
  if(data_sel==3) return refuse("pm4_prefix.acquire.clock_domain"); // x86 reference-clock calibration may block under the final authorities.
#endif
  address=uint64_t(packet[3])|(uint64_t(packet[4])<<32);width=data_sel==1 ? 4 : 8;
 } else if(block && packet.size()>5 && DirectPm4WriteDataSize(packet)==(packet.size()-4)*sizeof(uint32_t)) {
  // A WRITE_DATA of several consecutive dwords, one Write32 record over them. No caller passes `block`.
  address=uint64_t(packet[2])|(uint64_t(packet[3])<<32);width=uint32_t((packet.size()-4)*sizeof(uint32_t));
 } else return refuse("pm4_prefix.acquire.opcode");
 if(!m_scalar_pending) {
  ScalarPending pending;pending.domain=Common::GuestMemory::base;pending.submit=submit;pending.owner=m_root_owner.get();pending.root=GuestRootAddress();pending.canonical=root.data();pending.root_words=uint32_t(root.size());pending.offset=cursor.offset_dw;pending.count=uint32_t(packet.size());pending.address=address;pending.width=width;pending.deadline=std::chrono::steady_clock::now()+std::chrono::seconds(10); // same 10 s as the renderer scope deadline (renderContext.cpp), which a scalar write may wait behind
  std::copy(packet.begin(),packet.end(),pending.packet.begin());m_scalar_pending=pending;
 }
 auto& pending=*m_scalar_pending;
 if(pending.address!=address || pending.width!=width) return refuse("pm4_prefix.acquire.destination_identity");
 const auto access=width==4 || block ? DirectCpuAccess::Write32 : DirectCpuAccess::Write64;
 const auto status=transaction.Acquire(m_root_owner,submit,cursor.offset_dw,packet,address,access,pending.generation,pending.generation_bound);
 if(status!=DirectCpuStatus::Ready) GpuCodeRefuse("pm4_prefix.acquire.transaction_return","raw_status,address,width,offset,packet_count,selected_generation,generation_bound,none,none,none",{uint64_t(status),address,width,cursor.offset_dw,packet.size(),pending.generation,uint64_t(pending.generation_bound)},nullptr,nullptr,status);
 if(status!=DirectCpuStatus::Ready && status!=DirectCpuStatus::RetryMutation && status!=DirectCpuStatus::RetryAuthority) m_scalar_pending.reset();
 return status;
}

struct RefClockWrite {
    using Clock=std::chrono::steady_clock;
    bool profile;
    Clock::time_point sampled{};

    uint64_t Value() {
        const auto value=Sync::ReadReferenceClock();
        if (profile) sampled=Clock::now();
        return value;
    }

    void Published(PerfStats::RefClockPath path, Clock::time_point publication={}) const {
        if (!profile) return;
        if (publication==Clock::time_point{}) publication=Clock::now();
        EXIT_IF(sampled==Clock::time_point{} || publication<sampled);
        PerfStats::NoteRefClock(path,std::chrono::duration_cast<std::chrono::nanoseconds>(publication-sampled).count());
    }
};

LibKernel::Memory::DirectCpuStatus Pm4Execution::WritePm4Prefix(uint64_t submit,std::span<const uint32_t> packet,bool* acquired,const Buffer* gds,std::optional<uint64_t>* shared_write_data,const PrefixDirect* direct,RefClockWrite* clock) {
 using namespace LibKernel::Memory;
 if(acquired) *acquired=false;
 const bool dma=packet.size()==7 && packet[0]==0xc0055000u;
 // A DMA_DATA copy from GDS commits the GDS dword, never its offset word.
 if(dma && ((packet[1]>>29)&3u)==1 && !gds) { m_scalar_pending.reset();return GpuCodeRefuse("pm4_prefix.write.gds_absent","none,none,none,none,none,none,none,none,none,none",{},nullptr,nullptr,DirectCpuStatus::CoherenceUnavailable); }
 DirectPm4Write transaction;
 transaction.m_select_shared_write_data=shared_write_data!=nullptr;
 auto status=AcquirePm4Prefix(submit,packet,transaction);
 if(acquired) *acquired=status==DirectCpuStatus::Ready;
 if(status!=DirectCpuStatus::Ready) return status;
 if(!ScalarIdentity(submit,packet)) { m_scalar_pending.reset();return DirectCpuStatus::CoherenceUnavailable; }
 // DirectGuestBits bit 128: a foreign root's words were refused by Acquire (pm4_prefix.allowed.foreign_page); this
 // root's are compared by guest address, which is exact while the bytes have one CPU view (the caller refuses more).
 // Live words start at the current packet (m_offset, the cursor Acquire proved; it only advances): Acquire already refused
 // them (pm4_prefix.allowed.unconsumed). Consumed words are written as Commit writes them, the stream never reads them again.
 // A GDS source keeps the retirement: its value is read after the earlier GPU work.
 if(direct && *direct && !(dma && gds)) {
  const auto& destination=transaction.m_destination;
  const uint64_t root=transaction.m_root->GuestAddress(),bytes=transaction.m_root->Commands().size_bytes(),consumed=uint64_t(transaction.m_offset)*4;
  const uint64_t begin=destination.GuestAddress(),end=begin+destination.Width();
  const bool live_words=begin<root+bytes && root+consumed<end;
  const bool consumed_words=begin<root+consumed && root<end;
  if((*direct)(destination,live_words,consumed_words)) { m_scalar_pending.reset();return DirectCpuStatus::Ready; }
 }
 if(shared_write_data && transaction.m_disjoint_write_data) {
  // This was only a geometry decision. Release the scalar lease before the common scope acquires its own.
  *shared_write_data=transaction.m_destination_physical;
  m_scalar_pending.reset();
  return DirectCpuStatus::Ready;
 }
 bool waited=false;
 status=transaction.Wait(m_scalar_pending->deadline,waited);
 if(status!=DirectCpuStatus::Ready) GpuCodeRefuse("pm4_prefix.write.wait_return","raw_status,started,none,none,none,none,none,none,none,none",{uint64_t(status),uint64_t(waited)},nullptr,nullptr,status);
 if(!waited && (status==DirectCpuStatus::RetryMutation || status==DirectCpuStatus::RetryAuthority)) {
  m_scalar_pending->generation_bound=false;
  return status;
 }
 if(status==DirectCpuStatus::Ready) {
#if defined(KYTY_FEX_GUEST)
  // Construct after the transaction: its decision owners/backings are destroyed after E/R/G.
  Loader::FexGuest::GpuCodeAuthority authority;
  // One attempt: spinning here starves the CP a holder may need. A busy authority suspends the
  // packet; the retained pending keeps identity and deadline, and the retry repeats Acquire and Wait.
  status=authority.TryAcquire(m_scalar_pending->deadline);
  if(status!=DirectCpuStatus::Ready) GpuCodeRefuse("pm4_prefix.write.authority_return","raw_status,none,none,none,none,none,none,none,none,none",{uint64_t(status)},nullptr,nullptr,status);
  RefClockWrite::Clock::time_point publication{};
  if(status==DirectCpuStatus::Ready && ScalarIdentity(submit,packet)) {
   status=transaction.Commit(authority,m_scalar_pending->deadline,[&] {
    if(packet.size()==5) return uint64_t(packet[4]);
    // Wait retired the earlier GPU work (FinishUntil to the current tick), as the native Finish before ReadGds.
    if(dma && gds) { uint32_t value=0;Sync::ReadGds(*gds,&value,packet[2]/4u,1);return uint64_t(value); }
    if(dma) return uint64_t(packet[2]);
    if(clock) {
     const auto value=clock->Value();
     // Commit reads the value immediately before its store-release.
     if(clock->profile) publication=RefClockWrite::Clock::now();
     return value;
    }
    return ((packet[2]>>29)&7)==3 ? Sync::ReadReferenceClock() : uint64_t(packet[5])|(uint64_t(packet[6])<<32);
   });
   if(status!=DirectCpuStatus::Ready) GpuCodeRefuse("pm4_prefix.write.commit_return","raw_status,none,none,none,none,none,none,none,none,none",{uint64_t(status)},nullptr,nullptr,status);
  } else if(status==DirectCpuStatus::Ready) status=DirectCpuStatus::CoherenceUnavailable;
  authority.Release();
  if(status==DirectCpuStatus::Ready && clock) clock->Published(PerfStats::RefClockPath::Prefix,publication);
#else
  status=GpuCodeRefuse("pm4_prefix.write.authority_compile_domain","none,none,none,none,none,none,none,none,none,none",{},nullptr,nullptr,DirectCpuStatus::UnsupportedDomain);
#endif
 }
 // No store escaped: the next attempt takes a fresh lease and repeats retirement under the original deadline.
 if((status==DirectCpuStatus::RetryMutation || status==DirectCpuStatus::RetryAuthority) && std::chrono::steady_clock::now()<m_scalar_pending->deadline) {
  m_scalar_pending->generation_bound=false;
  return status;
 }
 m_scalar_pending.reset();
 return status==DirectCpuStatus::Ready ? status : DirectCpuStatus::CoherenceUnavailable;
}
bool Pm4Execution::ConsumeGuestZeroNop(std::span<const uint32_t> packet) {
 const auto root=GuestRootCommands();
 if(!m_root_owner || m_buffer_stack.size()!=1 || packet.empty() || (packet[0]&0xc000ffffu)!=0xc0001000u || !GuestPacketSupported(packet,true)) return false;
 auto& cursor=m_buffer_stack.back();
 if(cursor.commands.data()!=root.data() || cursor.commands.size()!=root.size() || cursor.offset_dw>root.size() || packet.size()>root.size()-cursor.offset_dw) return false;
 cursor.offset_dw+=uint32_t(packet.size());m_made_progress=true;return true;
}
#if defined(KYTY_FEX_TEST_HOOKS)
LibKernel::Memory::DirectCpuStatus Pm4Execution::ConsumePrefixNopForTest() {
 if(!m_buffer_stack.empty()) return LibKernel::Memory::DirectCpuStatus::InvalidRange;
 m_buffer_stack={{GuestRootCommands(),0}};
 std::vector<uint32_t> packet;
 const auto status=SnapshotGuestPacket(0,packet);
 if(status!=LibKernel::Memory::DirectCpuStatus::Ready) return status;
 return ConsumeGuestZeroNop(packet) ? status : LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable;
}
LibKernel::Memory::DirectCpuStatus Pm4Execution::ProbePm4PrefixForTest(uint64_t submit,bool retire,bool& acquired) {
 using namespace LibKernel::Memory;
 GpuCodeRefusalInvocation invocation;
 acquired=false;
 if(m_buffer_stack.size()!=1) return DirectCpuStatus::CoherenceUnavailable;
 std::vector<uint32_t> packet;
 auto status=SnapshotGuestPacket(m_buffer_stack.back().offset_dw,packet);
 if(status!=DirectCpuStatus::Ready) return status;
 if(retire) return WritePm4Prefix(submit,packet,&acquired);
 DirectPm4Write transaction;
 status=AcquirePm4Prefix(submit,packet,transaction);acquired=status==DirectCpuStatus::Ready;
 return status;
}
#endif

bool GpuCodeRequest::Pm4PacketSupported() const noexcept {
 const auto size=PacketDwords();
 return std::all_of(packet.begin()+size,packet.end(),[](auto word){return !word;}) && Pm4Execution::GuestPacketSupported(std::span(packet).first(size),true);
}
GpuCodeRequest MakeGpuCodeRequest(uint64_t submit,const Pm4Execution& execution,size_t depth,std::span<const uint32_t> cursor,uint32_t offset,std::span<const uint32_t> packet) {
 const auto root=execution.GuestRootCommands();
 if(!execution.HasGuestRoot() || depth!=1 || cursor.data()!=root.data() || cursor.size()!=root.size() || root.size()>UINT32_MAX) return {};
 GpuCodeRequest request{submit,execution.GuestRootAddress(),uint32_t(root.size()),offset};
 if(!packet.empty() && packet.size()<=request.packet.size() && Pm4Execution::GuestPacketSupported(packet,GpuCodeRequest::DrawHeader(packet[0]))) std::copy(packet.begin(),packet.end(),request.packet.begin());
 if(!request.PositionValid()) return {};
 return request;
}
#if defined(KYTY_FEX_TEST_HOOKS)
bool SetGpuThreadForTest(bool value) noexcept { const bool prior=g_gpu_thread;g_gpu_thread=value;return prior; }
Pm4Execution* ExchangeGpuCodeExecutionForTest(Pm4Execution* execution) noexcept { return std::exchange(g_current_execution,execution); }
#endif

LibKernel::Memory::DirectCpuStatus Pm4Execution::CheckGpuCodeRequest(uint64_t submit,std::span<const uint32_t> packet,std::chrono::steady_clock::time_point now) {
 using namespace LibKernel::Memory;
 if(!m_gpu_code_pending) return DirectCpuStatus::Ready;
 const auto& pending=*m_gpu_code_pending;
 const auto refuse=[&](const char* reason) {
  const auto status=GpuCodeRefuse("code.request","submit,expected_submit,root,offset,now,deadline",
      {submit,pending.request.submit,pending.request.root,pending.request.offset,uint64_t(now.time_since_epoch().count()),uint64_t(pending.deadline.time_since_epoch().count())},reason,nullptr,DirectCpuStatus::CoherenceUnavailable);
  FinishGpuCodeRequest();
  return status;
 };
 if(now>=pending.deadline) return refuse("deadline");
 if(pending.domain!=Common::GuestMemory::base || pending.owner!=m_root_owner.get() || pending.canonical!=GuestRootCommands().data()) return refuse("root_owner");
 if(m_buffer_stack.empty()) return refuse("cursor");
 const auto& cursor=m_buffer_stack.back();
 const auto request=MakeGpuCodeRequest(submit,*this,m_buffer_stack.size(),cursor.commands,cursor.offset_dw,packet);
 if(!request.PositionValid() || !pending.request.SamePosition(request)) return refuse("position");
 if(!packet.empty() && request!=pending.request) return refuse("packet");
 return DirectCpuStatus::Ready;
}
LibKernel::Memory::DirectCpuStatus Pm4Execution::PrepareGpuCodeRequest(uint64_t submit,std::span<const uint32_t> packet,std::chrono::steady_clock::time_point now,GpuCodeRequest& request,std::chrono::steady_clock::time_point& deadline,bool draw) {
 using namespace LibKernel::Memory;
 const auto status=CheckGpuCodeRequest(submit,packet,now);
 if(status!=DirectCpuStatus::Ready) return status;
 GpuCodeRequest current;
 if(!m_buffer_stack.empty()) { const auto& cursor=m_buffer_stack.back();current=MakeGpuCodeRequest(submit,*this,m_buffer_stack.size(),cursor.commands,cursor.offset_dw,packet); }
 if(!Common::GuestMemory::base || !current.Valid() || current.IsDraw()!=draw) { FinishGpuCodeRequest();return DirectCpuStatus::CoherenceUnavailable; }
 // Keep the packet identity and current phase deadline while refreshing code and SRT observations.
 if(!m_gpu_code_pending) m_gpu_code_pending=GpuCodePending{Common::GuestMemory::base,m_root_owner.get(),GuestRootCommands().data(),current,now+LibKernel::Memory::GuestStallLimit};
 if(m_gpu_code_pending->deadline==std::chrono::steady_clock::time_point::max()) m_gpu_code_pending->deadline=now+LibKernel::Memory::GuestStallLimit;
 request=m_gpu_code_pending->request;deadline=m_gpu_code_pending->deadline;
 return DirectCpuStatus::Ready;
}
void Pm4Execution::FinishDrawCodeCapture(uint64_t submit) noexcept {
 if(!m_gpu_code_pending || !m_gpu_code_pending->request.IsDraw() || m_gpu_code_pending->request.submit!=submit) return;
 ++m_gpu_code_pending->successful_captures;
 // Keep the packet identity while the draw prepares resources. Only a new capture starts a new budget.
 if(!m_gpu_code_pending->preparing) m_gpu_code_pending->deadline=std::chrono::steady_clock::time_point::max();
}
std::chrono::steady_clock::time_point Pm4Execution::BeginGpuCodePreparation(uint64_t submit,std::chrono::steady_clock::time_point now,bool draw) noexcept {
 if(!m_gpu_code_pending || m_gpu_code_pending->request.IsDraw()!=draw || m_gpu_code_pending->request.submit!=submit) return {};
 if(!draw) ++m_gpu_code_pending->successful_captures;
 // A recapture during preparation consumes the time left in the same preparation window.
 if(!m_gpu_code_pending->preparing) {
  m_gpu_code_pending->preparing=true;
  m_gpu_code_pending->deadline=now+LibKernel::Memory::GuestStallLimit;
 }
 return m_gpu_code_pending->deadline;
}
LibKernel::Memory::DirectCpuStatus PrepareGuestDrawCodeRequest(uint64_t submit,GpuCodeRequest& request,std::chrono::steady_clock::time_point& deadline) {
 if(!g_current_execution || g_current_packet.empty() || !GpuCodeRequest::DrawHeader(g_current_packet.front())) return LibKernel::Memory::DirectCpuStatus::Ready;
 return g_current_execution->PrepareGpuCodeRequest(submit,g_current_packet,std::chrono::steady_clock::now(),request,deadline,true);
}
std::shared_ptr<const LibKernel::Memory::DirectPm4ReadLease> GuestDrawPm4Root() {
 if(!g_current_execution || g_current_packet.empty() || !GpuCodeRequest::DrawHeader(g_current_packet.front())) return {};
 return g_current_execution->GuestRootOwner();
}
void FinishGuestDrawCodeCapture(uint64_t submit) noexcept {
 if(g_current_execution) g_current_execution->FinishDrawCodeCapture(submit);
}
bool GuestCodeRequestPending() noexcept {
 return g_current_execution && g_current_execution->GpuCodeRequestPending();
}
std::chrono::steady_clock::time_point BeginGuestDrawPreparation(uint64_t submit) noexcept {
 return g_current_execution ? g_current_execution->BeginGpuCodePreparation(submit,std::chrono::steady_clock::now(),true) : std::chrono::steady_clock::time_point{};
}

void Pm4Execution::RecordGpuCodeSuspension(const char* stage,std::optional<LibKernel::Memory::DirectCpuStatus> status,const char* site,std::chrono::steady_clock::time_point now) noexcept {
 const bool profile = PerfStats::Enabled();
 if (profile || Common::GuestMemory::cp_wake_release) m_wait_reason.site = site ? site : "";
 if (profile) {
  m_wait_reason.stage = stage;
  if (status) m_wait_reason.status = int(*status);
 }
 // The last record wins, as for m_wait_reason. The named refusals on G and on the VirtualRanges code mutex of the generation
 // read (directCpuAccess.inc.h); not preparation.operation_try, the scheduler's mutex, which no G unlock signals.
 auto& pending=m_gpu_code_pending;
 if(!pending || (!pending->request.IsDraw() && !status && pending->last_suspension.status)) return;
 if(site && PerfStats::BindProfEnabled()) {
  const std::string_view name(site);
  if(name=="prepare.native_yield_deferred") ++pending->yield_deferred;
  else if(name=="prepare.native_yield.locked") ++pending->yield_locked;
 }
 pending->last_suspension={stage,status,site,{}};
 if(pending->deadline!=std::chrono::steady_clock::time_point::max()) pending->last_suspension.remaining_us=std::chrono::duration_cast<std::chrono::microseconds>(pending->deadline-now).count();
}
void RecordGuestDrawSuspension(const char* stage,std::optional<LibKernel::Memory::DirectCpuStatus> status,const char* site) noexcept {
 if(g_current_execution) g_current_execution->RecordGpuCodeSuspension(stage,status,site);
}
void RecordGuestComputeSuspension(const char* stage,LibKernel::Memory::DirectCpuStatus status,const char* site) noexcept {
 if(g_current_execution) g_current_execution->RecordGpuCodeSuspension(stage,status,site);
}
bool NoteGpuCodeRecaptureGuest(uint8_t state,bool stale) noexcept {
 if(!g_current_execution) return true;
 const bool admitted=g_current_execution->NoteGpuCodeRecapture(GpuCodeRecaptureLimit);
 if(PerfStats::BindProfEnabled()) g_current_execution->TraceGpuCodeRecapture(state,stale,!admitted);
 return admitted;
}
void NoteGpuCodeDeferredYieldGuest(uint64_t address,uint64_t size,bool published,const char* cause) noexcept {
 if(g_current_execution) g_current_execution->NoteGpuCodeDeferredYield(address,size,published,cause);
}
void Pm4Execution::NoteGpuCodeDeferredYield(uint64_t address,uint64_t size,bool published,const char* cause) noexcept {
 if(!m_gpu_code_pending) return;
 auto& pending=*m_gpu_code_pending;
 ++(published ? pending.deferred_published : pending.deferred_refused);
 pending.deferred_address=address;pending.deferred_size=size;
 if(!published) pending.deferred_cause=cause;
}
void Pm4Execution::TraceGpuCodeRecapture(uint8_t state,bool stale,bool refused) noexcept {
 if(!m_gpu_code_pending) return;
 auto& pending=*m_gpu_code_pending;
 const auto now=std::chrono::steady_clock::now();
 if(pending.recaptures==1) pending.first_recapture=now;
 if(stale) ++pending.recapture_stale;
 else if(pending.recapture_states[state&0x7f]!=UINT16_MAX) ++pending.recapture_states[state&0x7f];
 // Powers of two from 4: below 64 only the first 48 lines; 64, 128, 256 and the refusal always (at most four per request).
 const unsigned count=pending.recaptures;
 static std::atomic_uint printed=0;
 const bool power=count>=4 && (count&(count-1))==0;
 if(!refused && !(power && (count>=64 || printed.fetch_add(1,std::memory_order_relaxed)<48))) return;
 char states[256]="-";
 size_t used=0;
 for(size_t i=0;i<pending.recapture_states.size() && used<sizeof(states);++i) {
  if(!pending.recapture_states[i]) continue;
  const int n=std::snprintf(states+used,sizeof(states)-used,"%s%zx:%u",used ? "," : "",i,unsigned(pending.recapture_states[i]));
  if(n<0) break;
  used+=size_t(n);
 }
 const auto& last=pending.last_suspension;
 std::fprintf(stderr,"GPU_CODE_RECAPTURE count=%u refused=%d draw=%d submit=%llx root=%llx offset=%x elapsed_ms=%lld states=%s stale=%u yield_deferred=%u yield_locked=%u "
                     "deferred_published=%u deferred_refused=%u last_deferred=%llx+%llx deferred_cause=%s srt_yields=%u resident_suspensions=%u captures=%u last=%s/%s\n",
              count,int(refused),int(pending.request.IsDraw()),(unsigned long long)pending.request.submit,(unsigned long long)pending.request.root,pending.request.offset,
              (long long)std::chrono::duration_cast<std::chrono::milliseconds>(now-pending.first_recapture).count(),states,pending.recapture_stale,pending.yield_deferred,
              pending.yield_locked,pending.deferred_published,pending.deferred_refused,(unsigned long long)pending.deferred_address,(unsigned long long)pending.deferred_size,
              pending.deferred_cause ? pending.deferred_cause : "-",pending.srt_yields,pending.resident_suspensions,pending.successful_captures,last.stage ? last.stage : "-",
              last.site ? last.site : "-");
}
bool NoteResidentSuspensionGuest() noexcept {
 return !g_current_execution || g_current_execution->NoteResidentSuspension(GpuCodeResidentSuspensionLimit,GpuCodeResidentSuspensionWindow,std::chrono::steady_clock::now());
}
void Pm4Execution::RecordDrawSrtRetry(const LibKernel::Memory::GpuCodeRefusal& refusal,LibKernel::Memory::DirectCpuStatus status,uint64_t hash,std::chrono::steady_clock::time_point now) noexcept {
 auto& pending=m_gpu_code_pending;
 if(!pending || !pending->preparing || !pending->request.IsDraw()) return;
 RecordGpuCodeSuspension("srt_replay",status,refusal.site,now);
 ++pending->srt_yields;
 pending->last_srt_yield=now;pending->last_srt_hash=hash;pending->last_srt_status=status;pending->last_srt_site=refusal.site;
 if(refusal.site && std::string_view(refusal.site)=="authority.retry.epoch_try" && refusal.details[1]) {
  if(!pending->first_srt_epoch.site) pending->first_srt_epoch=refusal;
  pending->last_srt_epoch=refusal;
 }
}
void RecordGuestDrawSrtRetry(const LibKernel::Memory::GpuCodeRefusal& refusal,LibKernel::Memory::DirectCpuStatus status,uint64_t hash,std::chrono::steady_clock::time_point now) noexcept {
 if(g_current_execution) g_current_execution->RecordDrawSrtRetry(refusal,status,hash,now);
}

static bool GuestIndirectRegisterOpcode(uint32_t opcode) {
 return opcode==Pm4::IT_SET_CONTEXT_REG_INDIRECT || opcode==Pm4::IT_SET_SH_REG_INDIRECT || opcode==Pm4::IT_SET_UCONFIG_REG_INDIRECT;
}

static bool GuestDirectRegisterCandidate(uint32_t header,uint32_t opcode,bool graphics) {
 return graphics && (header&0xffu)==0 && (opcode==Pm4::IT_SET_CONTEXT_REG || opcode==Pm4::IT_SET_UCONFIG_REG || opcode==Pm4::IT_SET_UCONFIG_REG_INDEX);
}

void Pm4Execution::LogGuestRefusalInventory(std::span<const uint32_t> refused,bool graphics,bool pushed) const noexcept {
 struct Form {
  size_t dwords;
  std::array<uint32_t,8> words;
  size_t occurrences;
 };
 std::array<Form,64> forms;
 size_t used=0;
 const auto note=[&](std::span<const uint32_t> packet) {
  Form form{packet.size(),{},1};
  std::copy_n(packet.begin(),std::min(packet.size(),form.words.size()),form.words.begin());
  auto recorded=std::span(forms).first(used);
  const auto match=std::ranges::find_if(recorded,[&](const Form& a) { return a.dwords==form.dwords && a.words==form.words; });
  if(match!=recorded.end()) ++match->occurrences;
  else if(used<forms.size()) forms[used++]=form;
 };
 note(refused);
 const auto root=GuestRootCommands();
 const auto base=reinterpret_cast<uintptr_t>(root.data());
 std::array<uint32_t,KYTY_PM4_LEN(0xffffffffu)> scratch;
 for(auto it=m_buffer_stack.rbegin();it!=m_buffer_stack.rend();++it) {
  // Only the retained canonical backing is readable here. No leases, publication or indirect fetch.
  const auto address=reinterpret_cast<uintptr_t>(it->commands.data());
  if(address<base || address-base>root.size_bytes() || it->commands.size_bytes()>root.size_bytes()-(address-base)) continue;
  const size_t offset=it->offset_dw+(it==m_buffer_stack.rbegin() ? refused.size() : 0);
  if(offset>it->commands.size()) continue;
  for(auto remaining=it->commands.subspan(offset);!remaining.empty();) {
   const auto header=remaining.front();
   if(header!=0x80000000u && (header>>30u)!=3u) break;
   const auto count=header==0x80000000u ? 1u : Pm4::PacketSizeDw(header);
   if(count>remaining.size()) break;
   auto packet=std::span(scratch).first(count);
   std::copy_n(remaining.begin(),count,packet.begin());
   if(packet.front()!=header) break;
   remaining=remaining.subspan(count);
   const auto opcode=(header>>8u)&0xffu;
   if(count>1 && !GuestIndirectRegisterOpcode(opcode) && !GuestDirectRegisterCandidate(header,opcode,graphics) && !GuestPacketSupported(packet,graphics,pushed)) note(packet);
  }
 }
 for(const auto& [dwords,words,occurrences]:std::span(forms).first(used))
  std::fprintf(stderr,"PM4_REFUSAL_INVENTORY op=0x%02x dw=%zu words=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x occurrences=%zu\n",
      (words[0]>>8u)&0xffu,dwords,words[0],words[1],words[2],words[3],words[4],words[5],words[6],words[7],occurrences);
}

void CommandProcessor::ProcessPm4Loop(Pm4Execution& execution) {
 LibKernel::Memory::GpuCodeRefusal neutral{};neutral.claimed=true;
 LibKernel::Memory::GpuCodeRefusalScope neutral_scope(neutral);
 LibKernel::Memory::GpuCodeRefusalInvocation neutral_invocation;
 const auto guard=[&](std::span<const uint32_t> packet,bool copied) {
  if(!execution.DirectWriteIdentity(m_submit_id,packet,copied)) {
   const auto& pending=*execution.m_direct_write_pending;
   const auto& last=pending.last_retry;
   const auto remaining_us=std::chrono::duration_cast<std::chrono::microseconds>(pending.deadline-std::chrono::steady_clock::now()).count();
   m_renderer.GetGpu().LogRetryWitness("GUEST_DIRECT_WRITE_EPOCH","GUEST_DIRECT_WRITE_QUEUE",{},last);
   EXIT("GUEST_%s_REFUSED phase=retry_identity_or_deadline submit=%llx root=%llx offset=%x last_site=%s remaining_us=%lld copied=%u control=%08x bytes=%u\n",
        pending.packet[0]==0xc0055000u ? (pending.packet[1]==0xe6104000u ? "DMA_TO_GDS" : "DMA_COPY") : pending.packet[0]==0xc0024600u ? "OCCLUSION" : pending.packet.size()==5 ? "WRITE_DATA" : "BLOCK_WRITE",
        (unsigned long long)pending.submit,(unsigned long long)pending.root,pending.offset,last.site ? last.site : "absent",
        (long long)remaining_us,unsigned(copied),pending.packet[1],pending.size);
  }
  if (const auto& pending=execution.m_indirect_draw_pending; pending &&
      (pending->submit!=m_submit_id || execution.m_buffer_stack.size()!=1 ||
       pending->offset!=execution.m_buffer_stack.back().offset_dw ||
       std::chrono::steady_clock::now()>=pending->deadline ||
       (copied && !packet.empty() && !std::ranges::equal(packet,pending->packet)))) {
   m_renderer.GetGpu().LogRetryWitness("GUEST_DRAW_INDEX_INDIRECT_EPOCH","GUEST_DRAW_INDEX_INDIRECT_QUEUE",pending->first_epoch_busy,pending->last_epoch_busy);
   EXIT("GUEST_DRAW_INDEX_INDIRECT_REFUSED phase=retry_identity_or_deadline offset=%u attempts=%u\n",pending->offset,pending->read_attempts);
  }
  const char* code_phase=execution.m_gpu_code_pending && execution.m_gpu_code_pending->request.IsDraw() ? "draw_code_request" : "compute_request";
  if(const auto& pending=execution.m_gpu_code_pending) {
   const auto now=std::chrono::steady_clock::now();
   if(now>=pending->deadline && pending->srt_yields) {
    m_renderer.GetGpu().LogRetryWitness("GUEST_DRAW_SRT_EPOCH","GUEST_DRAW_SRT_QUEUE",pending->first_srt_epoch,pending->last_srt_epoch);
    const auto remaining=std::chrono::duration_cast<std::chrono::microseconds>(pending->deadline-pending->last_srt_yield).count();
    std::fprintf(stderr,"GUEST_DRAW_SRT_DEADLINE submit=%llx root=%llx offset=%x yields=%u last_site=%s last_status=%u last_hash=%llx remaining_us_at_last_yield=%lld\n",
                 (unsigned long long)pending->request.submit,(unsigned long long)pending->request.root,pending->request.offset,pending->srt_yields,
                 pending->last_srt_site ? pending->last_srt_site : "absent",unsigned(pending->last_srt_status),(unsigned long long)pending->last_srt_hash,(long long)remaining);
   }
   const auto words=pending->request.packet;
   const auto last=pending->last_suspension;
   const auto captures=pending->successful_captures;
   const bool preparing=pending->preparing;
   const auto slice_refusals=pending->slice_refusals;
   const auto packet_copy_holder=pending->packet_copy_holder;
   LibKernel::Memory::GpuCodeRefusal code_refusal{};
   LibKernel::Memory::DirectCpuStatus code_status;
   {
    LibKernel::Memory::GpuCodeRefusalScope scope(code_refusal);
    LibKernel::Memory::GpuCodeRefusalInvocation invocation;
    code_status=execution.CheckGpuCodeRequest(m_submit_id,packet,now);
   }
   if(code_status!=LibKernel::Memory::DirectCpuStatus::Ready) {
    const auto* selection=GpuCodeSelectionPreparation(m_gpu_code_selection.get());
    const int selection_phase=selection ? int(selection->phase) : -1;
    const auto selection_tick=selection ? selection->tick : 0;
    const int selection_cancel_state=selection ? int(selection->CancellationState()) : -1;
    // Holder of the shared code slot that parks other queues in pm4_slice (GpuCodeSliceAllowed): 1 this queue, 0 another, -1 none.
    const auto* consumer=GetScheduler().GpuCodeConsumer();
    const int consumer_self=!consumer ? -1 : int(consumer==m_gpu_code_selection.get());
    const long long selection_remaining_us=selection ? std::chrono::duration_cast<std::chrono::microseconds>(selection->deadline-now).count() : 0;
    m_gpu_code_selection.reset();
    const auto& v=code_refusal.details;
    EXIT("GUEST_PM4_REFUSED phase=%s status=%u reason=%s submit=%llx expected_submit=%llx root=%llx offset=%llx now=%llx deadline=%llx preparing=%u captures=%u last_suspend=%s last_status=%d last_site=%s suspend_deadline_armed=%u remaining_us_at_suspend=%lld words=%08x,%08x,%08x,%08x,%08x,%08x selection_phase=%d selection_tick=%llu selection_cancel_state=%d consumer_self=%d selection_remaining_us=%lld slice_refusals=%u packet_copy_holder=%d\n",
          code_phase,unsigned(code_status),code_refusal.literal ? code_refusal.literal : "absent",
          (unsigned long long)v[0],(unsigned long long)v[1],(unsigned long long)v[2],(unsigned long long)v[3],(unsigned long long)v[4],(unsigned long long)v[5],
          unsigned(preparing),captures,last.stage ? last.stage : "absent",last.status ? int(*last.status) : -1,last.site ? last.site : "absent",
          unsigned(last.remaining_us.has_value()),(long long)last.remaining_us.value_or(0),words[0],words[1],words[2],words[3],words[4],words[5],
          selection_phase,(unsigned long long)selection_tick,selection_cancel_state,consumer_self,selection_remaining_us,slice_refusals,packet_copy_holder);
   }
  }
  if(!m_gpu_code_selection) return;
  GpuCodeRequest request;
  if(!execution.m_buffer_stack.empty()) {
   const auto& cursor=execution.m_buffer_stack.back();
   request=MakeGpuCodeRequest(m_submit_id,execution,execution.m_buffer_stack.size(),cursor.commands,cursor.offset_dw,packet);
  }
  LibKernel::Memory::GpuCodeRefusal refusal{};
  LibKernel::Memory::DirectCpuStatus status;
  {
   LibKernel::Memory::GpuCodeRefusalScope scope(refusal);
   status=GuardGpuCodeRequest(m_gpu_code_selection,request,std::chrono::steady_clock::now(),copied);
  }
  if(status!=LibKernel::Memory::DirectCpuStatus::Ready) {
   execution.FinishGpuCodeRequest();
   const auto& v=refusal.details;
   EXIT("GUEST_PM4_REFUSED phase=%s status=%u site=%s reason=%s fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx copied=%u submit=%llx root=%llx root_dwords=%x offset=%x header=%08x\n",
        code_phase,unsigned(status),refusal.site ? refusal.site : "absent",refusal.literal ? refusal.literal : "absent",refusal.fields ? refusal.fields : "absent",
        static_cast<unsigned long long>(v[0]),static_cast<unsigned long long>(v[1]),static_cast<unsigned long long>(v[2]),static_cast<unsigned long long>(v[3]),static_cast<unsigned long long>(v[4]),static_cast<unsigned long long>(v[5]),static_cast<unsigned long long>(v[6]),static_cast<unsigned long long>(v[7]),static_cast<unsigned long long>(v[8]),static_cast<unsigned long long>(v[9]),
        unsigned(copied),static_cast<unsigned long long>(request.submit),static_cast<unsigned long long>(request.root),request.root_dwords,request.offset,request.packet[0]);
  }
 };
 {
  // Own refusal record so a terminal identity refusal names its site and how far past the packet deadline it is.
  LibKernel::Memory::GpuCodeRefusal diagnostic{};LibKernel::Memory::GpuCodeRefusalScope diagnostic_scope(diagnostic);LibKernel::Memory::GpuCodeRefusalInvocation diagnostic_invocation;
  if(!execution.ScalarIdentity(m_submit_id)) {
   if(execution.m_direct_write_pending) guard({},false);
   const long long late_ms=execution.m_scalar_pending ? std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-execution.m_scalar_pending->deadline).count() : 0;
   execution.m_scalar_pending.reset();
   EXIT("GUEST_PM4_REFUSED phase=scalar_identity site=%s late_ms=%lld fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx\n",diagnostic.site ? diagnostic.site : "absent",late_ms,diagnostic.fields ? diagnostic.fields : "absent",(unsigned long long)diagnostic.details[0],(unsigned long long)diagnostic.details[1],(unsigned long long)diagnostic.details[2],(unsigned long long)diagnostic.details[3],(unsigned long long)diagnostic.details[4],(unsigned long long)diagnostic.details[5],(unsigned long long)diagnostic.details[6],(unsigned long long)diagnostic.details[7],(unsigned long long)diagnostic.details[8],(unsigned long long)diagnostic.details[9]);
  }
 }
 guard({},false);
	if (!GpuCodeSliceAllowed()) { execution.RecordGpuCodeSuspension("pm4_slice");if (auto& pending=execution.m_gpu_code_pending) ++pending->slice_refusals;execution.m_suspended=true;return; }
	static const bool idle_submit     = CommandScheduler::IdleSubmitEnabled();
	static const bool reprotect_batch = BufferCache::ReprotectBatchEnabled();
	const bool        debug_dump      = graphics_debug_dump_enabled();
	const bool record_guest_pm4 = execution.HasGuestRoot() && PerfStats::GuestComputeFlowEnabled();
	const bool profile_waits = PerfStats::Enabled();
	std::optional<uint32_t> clock_irq_offset;
	// Identity view: a finished buffer is left (its registration released) before the queued VM commands run.
	const bool identity_pm4 = LibKernel::Memory::IdentityPm4Guard() && !execution.HasGuestRoot();
	while (!execution.m_buffer_stack.empty()) {
		if (identity_pm4 && execution.m_buffer_stack.back().offset_dw == execution.m_buffer_stack.back().commands.size()) {
			execution.m_buffer_stack.pop_back();
			continue;
		}
		if (g_gpu_state != nullptr) {
			const auto selection=execution.m_gpu_code_pending ? m_gpu_code_selection : nullptr;
			g_gpu_state->ProcessCommands(selection.get());
		}
		// The packet is not read yet.
		guard({},false);
		// KYTY_IDLE_SUBMIT: an idle host GPU gets the work recorded so far (earlier submission only).
		CpPipeline::Poll();
		if (idle_submit && CpPipeline::BackIdle() && GetScheduler().Active() &&
		    GetScheduler().IdleSubmitDue()) {
			PerfStats::Add(PerfStats::Counter::IdleSubmits, 1);
			BufferFlush();
		}
		if (Common::GuestMemory::base == 0 && GetScheduler().Active()) {
			m_renderer.GetTextureCache().ReleaseRetiredImages();
		}
		auto& cursor = execution.m_buffer_stack.back();
		if (cursor.offset_dw == cursor.commands.size()) {
			execution.m_buffer_stack.pop_back();
			continue;
		}

		if (profile_waits || Common::GuestMemory::cp_wake_release) execution.m_wait_reason = {};
		execution.m_memory_wake = false; // a later packet may suspend on something other than G
		std::vector<uint32_t> owned_packet;
        if (execution.HasGuestRoot()) {
            LibKernel::Memory::GpuCodeRefusal diagnostic{};
            const auto snapshot=[&] {
                LibKernel::Memory::GpuCodeRefusalScope scope(diagnostic);
                if(execution.ReadRetainedIndirectComputeRegisterPacket(cursor.offset_dw,owned_packet))
                    return LibKernel::Memory::DirectCpuStatus::Ready;
                // A direct packet read skips Prepare's global barrier: while a guest publication is queued, take the current path.
                if(Common::GuestMemory::DirectGuestPm4() && GetScheduler().HasPendingPriorityOperations()) {
                    return execution.SnapshotGuestPacketCurrent(cursor.offset_dw,owned_packet);
                }
                return execution.SnapshotGuestPacket(cursor.offset_dw,owned_packet);
            };
            auto status=snapshot();
            if(execution.m_indirect_compute_group && status!=LibKernel::Memory::DirectCpuStatus::Ready) {
                (void)m_renderer.PublishRetainedGuestImage();
                execution.AbandonIndirectComputeGroup("packet_copy",status,diagnostic.site);
                diagnostic={};
                status=snapshot();
            }
            if (g_gpu_state != nullptr && g_gpu_state->m_parked_guest_compute_submit) {
                const bool marker=status==LibKernel::Memory::DirectCpuStatus::Ready && !owned_packet.empty() &&
                    (owned_packet.front()&0xc000ffffu)==0xc000102cu &&
                    Pm4Execution::GuestPacketSupported(owned_packet,m_interrupt_event_id==0,m_saved_ctx.has_value());
                if (!marker) {
                    g_gpu_state->PublishParkedGuestCompute();
                    if (status!=LibKernel::Memory::DirectCpuStatus::Ready) {
                        diagnostic={};
                        status=snapshot();
                    }
                } else if (PerfStats::BindProfEnabled()) {
                    std::fprintf(stderr,"GUEST_COMPUTE_RETAINED_PARK_MARKER submit=%" PRIu64 " owner=%" PRIu64 "\n",m_submit_id,g_gpu_state->m_parked_guest_compute_submit);
                }
            }
            guard({},false);
            if (execution.SuspendForRetry(status)) {
                const auto* site = diagnostic.status==status ? diagnostic.site : nullptr;
                execution.m_waiting_for_memory_operation = site && std::string_view(site)=="pm4_read.operation_try";
                execution.RecordGpuCodeSuspension("packet_copy",status,site);
                if (auto& pending=execution.m_gpu_code_pending) {
                    const auto* consumer=GetScheduler().GpuCodeConsumer();
                    pending->slice_refusals=0;
                    pending->packet_copy_holder=!consumer ? -1 : int(consumer==m_gpu_code_selection.get());
                }
                return;
            }
            if (status!=LibKernel::Memory::DirectCpuStatus::Ready) { execution.m_scalar_pending.reset();guard({},true);EXIT("GUEST_PM4_REFUSED phase=packet_copy status=%u\n",unsigned(status)); }
        }
        if(!execution.ScalarIdentity(m_submit_id,owned_packet)) {
            if(execution.m_direct_write_pending) guard(owned_packet,true);
            execution.m_scalar_pending.reset();EXIT("GUEST_PM4_REFUSED phase=scalar_packet_identity\n");
        }
        guard(owned_packet,true);
        if(auto& group=execution.m_indirect_compute_group;group && !group->MatchesPacket(cursor.offset_dw,owned_packet)) {
            (void)m_renderer.PublishRetainedGuestImage();
            execution.AbandonIndirectComputeGroup("packet_identity");
        }
        if (auto& probe=execution.m_compute_continuation_probe; probe &&
            (cursor.offset_dw!=probe->next_offset || !probe->packets.MatchesPacket(cursor.offset_dw-probe->producer_offset,owned_packet))) {
            if (probe->code_for_projection && PerfStats::BindProfEnabled() && !m_renderer.RetainedGuestImageRange().Empty())
                std::fputs("GUEST_COMPUTE_CHAIN_FALLBACK phase=packet\n",stderr);
            m_renderer.GetRenderExecutor().PublishResidentGuestComputePair();
            (void)m_renderer.PublishRetainedGuestImage();
            probe.reset();
        }
        const auto* const packet=execution.HasGuestRoot() ? owned_packet.data() : cursor.commands.data()+cursor.offset_dw;
		const auto        total_dw      = static_cast<uint32_t>(cursor.commands.size());
		const auto        remaining_dw  = total_dw - cursor.offset_dw;
		const auto        packet_header = packet[0];
		const auto        opcode        = (packet_header >> 8u) & 0xffu;
		if (profile_waits) execution.m_wait_reason.opcode = int(opcode);
		const auto advance = [&](uint32_t words, char effect = 'X') {
			if (record_guest_pm4) {
				const auto cs = opcode == Pm4::IT_DISPATCH_DIRECT || opcode == Pm4::IT_DISPATCH_INDIRECT
				                    ? m_sh_ctx.GetCs().cs_regs.data_addr : 0;
				PerfStats::GuestComputeFlow(effect, execution.GuestRootAddress(), m_submit_id, cursor.offset_dw, cs, owned_packet);
			}
			cursor.offset_dw += words;
			execution.m_made_progress = true;
		};

		// Graphics yields to queued compute work only before synchronization packets, where
		// the guest itself expects other queues to make progress.
		if (m_interrupt_event_id == 0 && execution.m_made_progress && g_gpu_state != nullptr &&
		    IsYieldPoint(opcode) &&
		    g_gpu_state->ShouldYieldToCompute(m_compute_seen)) {
			execution.m_yielded = true;
			return;
		}
		if (auto& probe=execution.m_compute_continuation_probe; probe) {
			probe->next_offset+=uint32_t(owned_packet.size());
		}

		if (packet_header == 0x80000000u || Pm4::PacketSizeDw(packet_header) == 1u) {
			cursor.offset_dw++;
			execution.m_made_progress = true;
			continue;
		}

		if (remaining_dw < 2) {
			// A single dword is too short for any packet: a type-0/type-3 header with no body,
			// or a type-2 NOP carrying a count, which is filler and not a length. Games really do
			// leave one word behind the last real packet: consume it and the buffer is done.
			static std::atomic<uint32_t> tail_log_count {0};
			if (tail_log_count.fetch_add(1, std::memory_order_relaxed) < 16) {
				LOGF("CP: trailing dword 0x%08" PRIx32 " at offset=0x%05" PRIx32 "\n", packet[0],
				     total_dw - remaining_dw);
			}
			cursor.offset_dw++;
			execution.m_made_progress = true;
			continue;
		}

		if ((packet_header >> 30u) == 0u) {
			const auto packet_dw = ((packet_header >> 16u) & 0x3fffu) + 2u;
			EXIT_NOT_IMPLEMENTED(packet_dw > remaining_dw);
			cursor.offset_dw += packet_dw;
			execution.m_made_progress = true;
			continue;
		}

		if (debug_dump) {
			LOGF("CP packet: offset=0x%05" PRIx32 " cmd_id=0x%08" PRIx32 " op=0x%02" PRIx32
			     " len=%" PRIu32 "\n",
			     cursor.offset_dw, packet_header, opcode, KYTY_PM4_LEN(packet_header));
		}

        const bool graphics=m_interrupt_event_id==0, pushed=m_saved_ctx.has_value();
        const bool register_packet=GuestIndirectRegisterOpcode(opcode);
        const bool admitted=!execution.HasGuestRoot() || register_packet || Pm4Execution::GuestPacketSupported(owned_packet,graphics,pushed);
        // Direct CX/UC writes rejected by the filter use register admission below.
        const bool direct_register=!admitted && GuestDirectRegisterCandidate(packet_header,opcode,graphics);
        if (!admitted && !direct_register) {
            std::array<uint32_t,8> words{};
            const auto captured_dw=std::min(owned_packet.size(),words.size());
            std::copy_n(owned_packet.begin(),captured_dw,words.begin());
            if(opcode==Pm4::IT_WRITE_DATA)
                std::fprintf(stderr,"GUEST_WRITE_DATA_REFUSED phase=packet_admission offset=%x bytes=%zu\n",cursor.offset_dw,owned_packet.size()>4 ? (owned_packet.size()-4)*sizeof(uint32_t) : 0);
            execution.LogGuestRefusalInventory(owned_packet,graphics,pushed);
            EXIT("GUEST_PM4_REFUSED phase=packet_admission op=%u packet_dw=%zu captured_dw=%zu graphics=%u pushed=%u offset_dw=%u words=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",opcode,owned_packet.size(),captured_dw,unsigned(graphics),unsigned(pushed),cursor.offset_dw,words[0],words[1],words[2],words[3],words[4],words[5],words[6],words[7]);
        }
		if ((packet_header & 1u) != 0 && ShouldSkipPredicatedPackets()) {
			auto packet_dw = KYTY_PM4_LEN(packet_header);
			EXIT_NOT_IMPLEMENTED(packet_dw > remaining_dw);
			cursor.offset_dw += packet_dw;
			execution.m_made_progress = true;
			continue;
		}

        if (execution.HasGuestRoot() && register_packet) {
            if (m_interrupt_event_id!=0 || owned_packet.size()!=5 || packet[3]!=0x80000000u || !packet[4] || packet[4]>0x3fff) EXIT("GUEST_PM4_REFUSED phase=register_shape\n");
            const uint64_t table=uint64_t(packet[1])|(uint64_t(packet[2])<<32);
            if (!table || (table&3) || !Common::GuestMemory::Valid(table,uint64_t(packet[4])*8)) EXIT("GUEST_PM4_REFUSED phase=register_bounds\n");
#if defined(KYTY_FEX_GUEST)
            std::vector<uint32_t> pairs;
            const char* stage=nullptr;
            using LibKernel::Memory::DirectCpuStatus;
            auto copied=Loader::FexGuest::SnapshotGuestCxTable(table,packet[4],pairs,stage,true);
            if(copied!=DirectCpuStatus::Ready && execution.m_indirect_compute_group) {
                (void)m_renderer.PublishRetainedGuestImage();
                execution.AbandonIndirectComputeGroup("register_copy",copied,stage);
                copied=Loader::FexGuest::SnapshotGuestCxTable(table,packet[4],pairs,stage,true);
            }
            if (execution.SuspendForRetry(copied)) {
                execution.RecordGpuCodeSuspension("register_copy",copied,stage);
                return;
            }
            // Named: status (DirectCpuStatus) and the stage of SnapshotGuestCxTable that returned it, for the run that cannot be repeated.
            if (copied!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_PM4_REFUSED phase=register_copy status=%u stage=%s table=%" PRIx64 " count=%u base=%" PRIx64 "\n",unsigned(copied),stage ? stage : "none",table,packet[4],Common::GuestMemory::base);
            std::vector<GuestRegisterWrite> writes; size_t refusal=0;
            if (const auto* reason=PrepareGuestRegisterPairs(opcode,pairs,writes,refusal)) {
                if(execution.m_indirect_compute_group) {
                    (void)m_renderer.PublishRetainedGuestImage();
                    execution.AbandonIndirectComputeGroup("register_values",{},reason);
                }
                const bool pair_present=refusal<pairs.size()/2;
                const uint32_t raw=pair_present ? pairs[refusal*2] : 0;
                const uint32_t value=pair_present ? pairs[refusal*2+1] : 0;
                EXIT("GUEST_PM4_REFUSED phase=register_values pair=%zu reason=%s op=0x%02x pairs=%zu pair_present=%u raw=0x%08x offset=0x%08x value=0x%08x\n",refusal,reason,opcode,pairs.size()/2,unsigned(pair_present),raw,raw&~0x70000000u,value);
            }
            CpPipeline::Drain();
            for (const auto& write:writes) write.setter(*this,write.offset,write.value);
            advance(5); continue;
#else
            EXIT("GUEST_PM4_REFUSED phase=register_authority_unavailable\n");
#endif
        }
        if (execution.HasGuestRoot() && direct_register) {
            std::vector<GuestRegisterWrite> writes; size_t refusal=0;
            if (const auto* reason=PrepareGuestDirectRegisters(owned_packet,writes,refusal)) EXIT("GUEST_PM4_REFUSED phase=direct_register_values pair=%zu reason=%s op=0x%02x offset=0x%08x packet_dw=%zu\n",refusal,reason,opcode,packet[1],owned_packet.size());
            CpPipeline::Drain();
            for (const auto& write:writes) write.setter(*this,write.offset,write.value);
            advance(uint32_t(owned_packet.size())); continue;
        }
        if (execution.HasGuestRoot() && packet_header==0xc0032200u) {
            NoteGuestSync();
            CpPipeline::Drain();
            const uint64_t label=uint64_t(packet[1]&~3u)|(uint64_t(packet[2])<<32);
            uint32_t value=0;
            // The direct scalar helper cannot serve this request in either frontend view.
            uint32_t direct=0;
            const bool served=ReadGuestScalarDirect(m_renderer,label,&direct,4);
            if (served) PerfStats::Add(PerfStats::Counter::DirectReadCondServed,1);
            auto status=LibKernel::Memory::DirectCpuStatus::Ready;
            LibKernel::Memory::GpuCodeRefusal diagnostic{};
            if (served) value=direct;
            else {
                const LibKernel::Memory::GpuCodeRefusalScope scope(diagnostic);
                LibKernel::Memory::t_scalar_read_diagnose=true;
                status=LibKernel::Memory::ReadDirectCpu32(label,value);
                // Retries end here within GuestStallLimit: a suspended COND_EXEC would be retried without deadline or shutdown exit. A queued label
                // (bit 2) suspends it above instead: that wait ends with the drain, which also wakes the queue.
                for (const auto deadline=std::chrono::steady_clock::now()+LibKernel::Memory::GuestStallLimit;(status==LibKernel::Memory::DirectCpuStatus::RetryMutation || status==LibKernel::Memory::DirectCpuStatus::RetryAuthority) && std::chrono::steady_clock::now()<deadline;) { std::this_thread::yield(); diagnostic={}; status=LibKernel::Memory::ReadDirectCpu32(label,value); }
                LibKernel::Memory::t_scalar_read_diagnose=false;
            }
            if (status!=LibKernel::Memory::DirectCpuStatus::Ready) { const auto& d=diagnostic.details; EXIT("GUEST_PM4_REFUSED phase=cond_exec status=%u address=%llx site=%s raw_status=%u fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx\n",unsigned(status),static_cast<unsigned long long>(label),diagnostic.site ? diagnostic.site : "absent",unsigned(diagnostic.status),diagnostic.fields ? diagnostic.fields : diagnostic.literal ? diagnostic.literal : "none",(unsigned long long)d[0],(unsigned long long)d[1],(unsigned long long)d[2],(unsigned long long)d[3],(unsigned long long)d[4],(unsigned long long)d[5],(unsigned long long)d[6],(unsigned long long)d[7],(unsigned long long)d[8],(unsigned long long)d[9]); }
            const uint32_t skip=value ? 0 : packet[4]&0x3fffu;
            if (skip>remaining_dw-5) EXIT("GUEST_PM4_REFUSED phase=cond_exec_bounds skip=%u remaining_dw=%u\n",skip,remaining_dw);
            advance(5+skip); continue;
        }
        if (execution.HasGuestRoot() && (packet_header==0xc0061050u || packet_header==0xc0065800u)) {
            NoteGuestSync();
            CpPipeline::Drain();
            const auto& pair=m_renderer.GetRenderExecutor().m_resident_compute_pair;
            if (((pair && pair->deferred_label) || m_renderer.HasRetainedGuestLabel()) &&
                execution.m_compute_continuation_probe && execution.m_compute_continuation_probe->packets.GlobalWriteback() &&
                packet_header==0xc0065800u) {
                // The dispatch barrier orders A before B and no label has been published yet.
                advance(uint32_t(owned_packet.size())); continue;
            }
            // The guest-root path keeps the retirement path for GLI, a failed order check or full GL2 writeback. It calls Finish only if
            // shared-queue reuse fails. This branch requests no image download.
            if (Common::GuestMemory::DirectGuestPrefix()) {
                const uint32_t gcr=owned_packet.size()==8 ? owned_packet[7] : 3u; // GCR_CNTL (GuestAcquireMemSupported); another shape refuses
                if ((gcr&3u)!=0 || DirectGuestOrderRefusal(m_renderer)) { PerfStats::Add(PerfStats::Counter::DirectAcquireRefused,1); }
                // full GL2 write-back: x86 writes images back here, keep the retirement. On ARM this
                // Finish publishes nothing (no download, Finish pops no guest write): a GPU-written image or buffer stays GPU-only.
                else if (packet_header==0xc0065800u && (gcr&0x9800u)==0x8000u) { PerfStats::Add(PerfStats::Counter::DirectAcquireWriteback,1); }
                else {
                    PerfStats::Add(PerfStats::Counter::DirectAcquireSkipped,1);
                    advance(uint32_t(owned_packet.size()), 'Q'); continue;
                }
            }
            if (!GetScheduler().TryReuseRetiredSharedQueue()) {
                GetScheduler().Finish();
                PerfStats::Add(PerfStats::Counter::DirectAcquireFinish,1);
            }
            else {
                if (PerfStats::BindProfEnabled()) PerfStats::Add(PerfStats::Counter::GuestAcquireRetirementReuses,1);
            }
            advance(uint32_t(owned_packet.size()), 'Q'); continue;
        }
        if (execution.HasGuestRoot() && (packet_header == 0xc0027904u || packet_header == 0xc0017904u)) {
            // The biased ABI admits these internal-data tags as no-ops.
            cursor.offset_dw += uint32_t(owned_packet.size());
            execution.m_made_progress = true;
            continue;
        }
        if(execution.HasGuestRoot() && execution.ConsumeGuestZeroNop(owned_packet)) continue;
        struct PacketScope {
            std::span<const uint32_t> prior=g_current_packet;
            explicit PacketScope(std::span<const uint32_t> packet) { g_current_packet=packet; }
            ~PacketScope() { g_current_packet=prior; }
        } packet_scope(owned_packet);
        if (execution.HasGuestRoot() && (packet_header==0xc0061060u || packet_header==0xc0064900u)) {
            const uint32_t data_sel=(packet[2]>>29)&7u;
            NoteGuestSync();
            CpPipeline::Drain();
            const bool follows_clock = clock_irq_offset == cursor.offset_dw && packet_header == 0xc0064900u &&
                                       packet[1] == 0x06000514u && packet[2] == 0x01010000u;
            ReleaseMem(data_sel,(packet[2]>>24)&7u,reinterpret_cast<void*>(uint64_t(packet[3])|(uint64_t(packet[4])<<32)),uint64_t(packet[5])|(uint64_t(packet[6])<<32),packet[7]&0x07ffffffu,false,true,follows_clock);
            if (execution.m_suspended) return;
            // Only the clock already consumed in this slice qualifies its immediate successor.
            if (packet_header == 0xc0064900u && packet[1] == 0x528u && packet[2] == 0x60010000u) clock_irq_offset = cursor.offset_dw + 8;
            else clock_irq_offset.reset();
            advance(8); continue;
        }
		switch (opcode) {
			case Pm4::IT_DRAW_INDEX_2:
			case Pm4::IT_DRAW_INDEX_OFFSET_2:
			case Pm4::IT_DRAW_INDEX_MULTI_INST:
			case Pm4::IT_DRAW_INDEX_AUTO:
			case Pm4::IT_DRAW_INDIRECT:
			case Pm4::IT_DRAW_INDEX_INDIRECT:
			case Pm4::IT_DRAW_INDIRECT_MULTI:
			case Pm4::IT_DRAW_INDEX_INDIRECT_MULTI: EXIT_NOT_IMPLEMENTED(m_ucfg.HasUnsupportedStereoDrawState()); break;
			default: break;
		}
		auto handler = g_cp_op_func[opcode];
		// A flip or flip-done wait block opens with a SET_UCONFIG_REG of its tag, a pipelined packet,
		// but it drains and is a sync point like any flip: labels, EOP and flips keep their point.
		const bool flip_block = !execution.HasGuestRoot() && remaining_dw >= 3 &&
		                        Pm4::IsFlipBlock(packet_header, packet + 1, IsAsyncComputeQueue());
		if (flip_block) {
			CpSplitProf::Drain(CpSplitProf::Cause::Flip);
		} else {
			CpSplitProf::Packet(opcode, KYTY_PM4_R(packet_header));
		}
		if (flip_block || !KeepsLabelWrite(opcode, KYTY_PM4_R(packet_header))) {
			m_label_write = {};
		}
		if (flip_block || !IsPipelinedPacket(opcode, KYTY_PM4_R(packet_header))) {
			const bool indirect_draw = !flip_block && (opcode == Pm4::IT_DRAW_INDIRECT || opcode == Pm4::IT_DRAW_INDEX_INDIRECT ||
			                                           opcode == Pm4::IT_DRAW_INDIRECT_MULTI ||
			                                           opcode == Pm4::IT_DRAW_INDEX_INDIRECT_MULTI);
			// KYTY_QUEUE_INDIRECT_DRAWS: an indirect draw packet does not drain. Its handler checks the
			// queued writers' ranges before it reads the records or the count, and a draw it does not
			// queue drains first.
			if (!indirect_draw || !CpPipeline::QueueIndirectDraws() || GpuCapture::Recording()) {
				const bool     timed       = indirect_draw && CpPipeline::IndirectProfEnabled();
				const uint64_t drain_start = timed ? EopNowNs() : 0;
				CpPipeline::Drain();
				if (indirect_draw && PerfStats::Enabled()) {
					CpPipeline::NoteIndirectPacketDrain(timed ? EopNowNs() - drain_start : 0);
				}
			}
			NoteStreamPacket(); // labels, waits, DMA, dispatches, events: the guest may rewrite memory
			if (reprotect_batch && (flip_block || IsSyncPointPacket(opcode)) &&
			    g_gpu_state != nullptr) {
				g_gpu_state->FlushBatchedUploads();
			}
		}

        if (Common::GuestMemory::base && execution.HasGuestRoot() && packet_header==0xc0032500u) {
            DrawGuestIndirect(execution,std::span(owned_packet).first<5>());
            if (execution.m_suspended) return;
            execution.FinishGpuCodeRequest();
            advance(uint32_t(owned_packet.size()));
            continue;
        }
        if (Common::GuestMemory::base && opcode==Pm4::IT_GET_LOD_STATS) {
            if (!execution.HasGuestRoot()) EXIT("GUEST_LOD_STATS_REFUSED phase=unowned_packet\n");
            if (owned_packet[1]) ReportGuestLodStats(m_renderer.GetGpu(),uint64_t(owned_packet[2])|(uint64_t(owned_packet[3])<<32));
            advance(uint32_t(owned_packet.size()));
            continue;
        }

		if (handler == nullptr) {
            if (execution.HasGuestRoot()) EXIT("GUEST_PM4_REFUSED phase=handler op=%u\n",opcode);
			const auto offset = cursor.offset_dw;
			LOGF("unknown PM4 packet: data=0x%016" PRIx64 ", num_dw=%" PRIu32
			     ", offset=0x%05" PRIx32 ", current=0x%016" PRIx64 "\n",
			     reinterpret_cast<uint64_t>(packet - offset), total_dw, offset,
			     reinterpret_cast<uint64_t>(packet));
			const auto  dump_begin = (offset > 8 ? offset - 8 : 0);
			const auto  dump_end   = std::min<uint32_t>(total_dw, offset + 16);
			auto* const base       = packet - offset;
			for (uint32_t i = dump_begin; i < dump_end; i++) {
				LOGF("\t%05" PRIx32 "%s %08" PRIx32 "\n", i, (i == offset ? ":" : " "), base[i]);
			}
			EXIT("unknown op\n\t%05" PRIx32 ":\n\tcmd_id = %08" PRIx32 "\n", offset, packet_header);
		}

		// KYTY_WRITTEN_SYNC_DEFER: written synchronizations defer their GPU-ownership protections only
		// inside this handler call, and they apply as it returns: the next packet's direct reads of
		// guest memory (descriptors, indirect arguments, command data) fault as before.
		const bool defer_written = reprotect_batch && g_gpu_state != nullptr;
		const bool outer_packet  = std::exchange(g_in_packet_handler, defer_written);
        const uint32_t packet_dw=handler(*this,packet_header & ~1u,packet+1,execution.HasGuestRoot() ? uint32_t(owned_packet.size()) : remaining_dw,total_dw)+1;
		g_in_packet_handler = outer_packet;
		if (defer_written) {
			g_gpu_state->FlushWrittenProtect();
		}
		EXIT_IF(packet_dw > remaining_dw);
		if (execution.m_suspended) {
			return;
		}
		// Once per guest packet: a suspended packet runs again and counts when it completes (PERF entries).
		if (opcode == Pm4::IT_DISPATCH_DIRECT || opcode == Pm4::IT_DISPATCH_INDIRECT) {
			PerfStats::Add(opcode == Pm4::IT_DISPATCH_DIRECT ? PerfStats::Counter::DispatchPacketsDirect : PerfStats::Counter::DispatchPacketsIndirect, 1);
		}
        if(execution.m_gpu_code_pending && execution.m_gpu_code_pending->request.IsDraw()) execution.FinishGpuCodeRequest();
		advance(packet_dw);
		if (!execution.m_next_buffer.empty()) {
            EXIT_IF(execution.HasGuestRoot());
			// Chains and taken branches reuse the fetcher; only calls retain a return cursor.
			if (execution.m_chain) {
				cursor = {execution.m_next_buffer, 0, std::move(execution.m_next_identity_pm4)};
			} else {
				execution.m_buffer_stack.push_back({execution.m_next_buffer, 0, std::move(execution.m_next_identity_pm4)});
			}
			execution.m_next_buffer = {};
		}
	}
}

void CommandProcessor::ProcessPm4(Pm4Execution& execution) {
	ProcessPm4Loop(execution);
}

void CommandProcessor::SetGuestGdsOaRegister(uint32_t offset, uint32_t value) {
	auto& counter = m_guest_gds_oa.counters[m_guest_gds_oa.GetIndex()];
	switch (offset) {
		case Pm4::GDS_OA_CNTL: m_guest_gds_oa.cntl = value; break;
		case Pm4::GDS_OA_COUNTER: counter.counter = value; break;
		case Pm4::GDS_OA_ADDRESS: counter.address = value; break;
		default: EXIT("unknown GDS OA register: 0x%08" PRIx32 "\n", offset);
	}
}

void CommandProcessor::SetIndexType(uint32_t index_type_and_size) {
	m_index_type_and_size = index_type_and_size & 0x3u;
}

void CommandProcessor::SetIndexBaseAddress(uint64_t index_base_addr) {
	m_index_base_addr = index_base_addr;
}

void CommandProcessor::SetIndexBufferSize(uint32_t index_buffer_size) {
	m_index_buffer_size = index_buffer_size;
}

void CommandProcessor::SetDrawIndirectArgsBaseAddress(uint64_t draw_indirect_args_base_addr) {
	m_draw_indirect_args_base_addr = draw_indirect_args_base_addr;
}

void CommandProcessor::SetDispatchIndirectArgsBaseAddress(
    uint64_t dispatch_indirect_args_base_addr) {
	m_dispatch_indirect_args_base_addr = dispatch_indirect_args_base_addr;
}

void CommandProcessor::SetNumInstances(uint32_t num_instances) {
	if (num_instances == 0) {
		num_instances = 1;
	}

	m_num_instances      = num_instances;
	m_num_instances_addr = 0;
}

uint32_t CommandProcessor::NumInstances() {
	if (m_num_instances_addr != 0) {
		m_num_instances      = *reinterpret_cast<const uint32_t*>(m_num_instances_addr);
		m_num_instances_addr = 0;
	}
	return m_num_instances;
}

void CommandProcessor::SetPredication(uint32_t condition, uint32_t op, uint32_t wait_op,
                                      const volatile void* address) {
	uint64_t value = 0;

	switch (op) {
		case 0x00:
			m_predicate_skip = false;
			return;
		case 0x01: {
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			m_renderer.GetOcclusionQueries().Publish();
			// One begin/end pair per DB; bit 63 marks each counter ready.
			constexpr uint64_t ready_bit = 1ull << 63u;
			const auto* results = reinterpret_cast<const volatile uint64_t*>(address);
			for (uint32_t db = 0; db < 16u; db++) {
				const auto begin = results[db * 2u];
				const auto end   = results[db * 2u + 1u];
				if ((begin & end & ready_bit) == 0) {
					if (wait_op == 0) {
						SuspendPm4();
					} else {
						m_predicate_skip = false;
					}
					return;
				}
				value += end - begin;
			}
		} break;
		case 0x03:
			// The wait selector applies only to Z-pass query readiness.
			EXIT_NOT_IMPLEMENTED(address == nullptr);
		{
			bool from_pending = false;
			value = ReadFrontValue<uint64_t>(reinterpret_cast<const volatile uint64_t*>(address), &from_pending);
		}
			break;
		case 0x04: {
			// PREDICATION_OP_BOOL32 (Mesa sid.h, radv_begin_conditional_rendering).
			EXIT_NOT_IMPLEMENTED(address == nullptr);
			static std::atomic<bool> logged {false};
			if (!logged.exchange(true, std::memory_order_relaxed)) {
				LOGF("SetPredication: 32-bit value\n");
			}
			bool from_pending = false;
			value = ReadFrontValue<uint32_t>(reinterpret_cast<const volatile uint32_t*>(address), &from_pending);
		} break;
		default: EXIT("unknown predication op: 0x%08" PRIx32 "\n", op);
	}
	switch (condition) {
		case 0x00: m_predicate_skip = (value != 0); break;
		case 0x01: m_predicate_skip = (value == 0); break;
		default: EXIT("unknown predication condition: 0x%08" PRIx32 "\n", condition);
	}
}

// Submits the recorded work every N draws so the host GPU starts before a long buffer ends.
void CommandProcessor::CountDraw() {
	if (m_flush_draws == 0) {
		return;
	}
	if (m_draws == m_flush_draws) {
		// The CP back thread may still be recording queued draws into the buffer being submitted.
		CpPipeline::Drain();
		GetScheduler().Flush();
		m_draws = 0;
	}
	m_draws++;
}

void CommandProcessor::DrawIndex(DrawIndexArgs args) {
	if (Common::GuestMemory::base == 0) CountDraw();
	EXIT_NOT_IMPLEMENTED(m_ucfg.HasUnsupportedStereoDrawState());
	args.index_type_and_size = m_index_type_and_size;
	if (args.instance_count == 0) {
		args.instance_count = NumInstances();
	}
	if (Common::GuestMemory::base != 0) {
		if (!m_renderer.GetRenderExecutor().DrawIndex(m_submit_id, DrawBuffer(), args, &m_gpu_code_selection)) SuspendPm4();
		return;
	}
	m_renderer.GetRenderExecutor().DrawIndex(m_submit_id, DrawBuffer(), args);
}

CommandBuffer& CommandProcessor::DrawBuffer() {
	return CpPipeline::Mode() != 0 ? GetScheduler().CurrentUnchecked() : CurrentBuffer();
}

const void* CommandProcessor::IndexAddress(uint32_t first_index) const {
	uint64_t index_size = 0;
	switch (m_index_type_and_size) {
		case 0: index_size = 2; break;
		case 1: index_size = 4; break;
		case 2: index_size = 1; break;
		default: EXIT("unknown index_type_and_size: %u\n", m_index_type_and_size);
	}
	const uint64_t offset = uint64_t(first_index) * index_size;
	if (m_index_base_addr > UINT64_MAX - offset) EXIT("GUEST_DRAW_REFUSED phase=index_range base=%llx offset=%llx\n", static_cast<unsigned long long>(m_index_base_addr), static_cast<unsigned long long>(offset));
	return reinterpret_cast<const void*>(m_index_base_addr + offset);
}

void CommandProcessor::DrawIndexOffset(uint32_t index_offset, uint32_t index_count) {
	EXIT_NOT_IMPLEMENTED(m_ucfg.HasUnsupportedStereoDrawState());
	DrawIndex({.index_count = index_count, .index_addr = IndexAddress(index_offset)});
}

static void PatchIndirectDrawOffsets(CommandProcessor& cp, IndirectDrawRegisters registers,
                                     uint32_t vertex_offset, uint32_t instance_offset,
                                     uint32_t first_index, uint32_t draw_index) {
	// KYTY_QUEUE_INDIRECT_DRAWS=2: the queued draw of this record takes the patches for the back's check.
	auto& patch = CpPipeline::FrontWalkPatch();
	patch.count = 0;
	const bool verify = CpPipeline::VerifyIndirectDraws();
	const auto write  = [&](uint32_t location, uint32_t value) {
		if (location == Pm4::SH_NOP) {
			return;
		}
		EXIT_NOT_IMPLEMENTED(location >= Pm4::SH_NUM ||
		                     g_hw_sh_indirect_func[location] == nullptr);
		g_hw_sh_indirect_func[location](cp, location, value);
		if (verify) {
			patch.location[patch.count] = location;
			patch.value[patch.count++]  = value;
		}
	};
	write(registers.vertex_offset, vertex_offset);
	write(registers.instance_offset, instance_offset);
	write(registers.index_offset, first_index);
	write(registers.draw_index, draw_index);
}

// Writes the user-data slots the packet patches in the block at `base` (the vertex stage's: GS,
// or HS for tessellation); false when the shaders cannot read the offsets from GPU records: a
// first-index or subdraw-index destination, or another stage's user data (upstream a5b3673a).
static bool IndirectDrawOffsets(IndirectDrawRegisters registers, ShaderIndirectOffsets& offsets,
                                uint32_t base = Pm4::SPI_SHADER_USER_DATA_GS_0) {
	offsets = {};
	if (registers.index_offset != Pm4::SH_NOP || registers.draw_index != Pm4::SH_NOP) {
		return false;
	}
	for (const auto [location, slot]: {std::pair {registers.vertex_offset, &offsets.vertex},
	                                   std::pair {registers.instance_offset, &offsets.instance}}) {
		if (location == Pm4::SH_NOP) {
			continue;
		}
		const uint32_t index = location - base;
		if (location < base || index >= HW::UserSgprInfo::SGPRS_MAX) {
			return false;
		}
		*slot = static_cast<uint8_t>(index);
	}
	return true;
}

const char* PrepareGuestIndexIndirectDraw(std::span<const uint32_t,5> words, uint64_t index_base, uint32_t index_capacity, uint32_t index_type, DrawIndexArgs& out) {
    DrawIndexArgs draw{.index_count=words[0], .instance_count=words[1], .index_type_and_size=index_type,
                      .base_vertex=std::bit_cast<int32_t>(words[3]), .first_instance=words[4], .offset_source=DrawOffsetSource::IndirectArgs};
    if (draw.index_count && draw.instance_count) {
        const uint32_t first=words[2];
        if (index_type>2) return "index_type";
        const uint64_t element=index_type==0 ? 2 : index_type==1 ? 4 : 1;
        if (!index_base || first>index_capacity || draw.index_count>index_capacity-first ||
            !Common::GuestMemory::Valid(index_base,uint64_t(index_capacity)*element)) return "index_buffer_bounds";
        const auto address=index_base+uint64_t(first)*element;
        if (const auto* why=GuestIndexRangeReason(address,draw.index_count,index_type)) return why;
        // The renderer treats this as a guest address and copies the leased indices.
        draw.index_addr=reinterpret_cast<const void*>(address);
    }
    out=draw;
    return nullptr;
}

void CommandProcessor::DrawGuestIndirect(Pm4Execution& execution, std::span<const uint32_t,5> packet) {
    using namespace LibKernel::Memory;
    auto& pending=execution.m_indirect_draw_pending;
    if (!pending) {
        pending.emplace(Pm4Execution::IndirectDrawPending{
            .submit=m_submit_id, .offset=execution.m_buffer_stack.back().offset_dw,
            .deadline=std::chrono::steady_clock::now()+LibKernel::Memory::GuestStallLimit});
        std::ranges::copy(packet,pending->packet.begin());
    }
    const bool indexed=packet[0]==0xc0032500u;
    if (!pending->draw && !pending->auto_draw) {
        std::array<uint32_t,5> words{};
        const auto record=std::span(words).first(indexed ? 5 : 4);
        const uint64_t base=m_draw_indirect_args_base_addr, offset=packet[1];
        if (!base || base>UINT64_MAX-offset || !Common::GuestMemory::Valid(base+offset,record.size_bytes())) {
            EXIT("GUEST_DRAW_INDEX_INDIRECT_REFUSED phase=args_address base=%llx offset=%llx\n",
                 static_cast<unsigned long long>(base),static_cast<unsigned long long>(offset));
        }
        const auto address=base+offset;
        GpuCodeRefusal refusal{};
        DirectCpuStatus status;
        {
            GpuCodeRefusalScope scope(refusal);
            GpuCodeRefusalInvocation invocation;
            // The GPU read route needs GPU_READ and excludes guest CPU writers during the copy.
            // Its renderer qualification refuses an alias whose GPU data is still unpublished.
            DirectCpuSrtReadSet reader;
            status=reader.BeginGpuRead(pending->deadline,/*retry_at_packet_boundary=*/true);
            if (status==DirectCpuStatus::Ready) status=reader.Read(address,record) ? reader.Seal() : reader.Status();
        }
        ++pending->read_attempts;
        if (refusal.site && std::string_view(refusal.site)=="authority.retry.epoch_try" && refusal.details[1]) {
            if (!pending->first_epoch_busy.site) pending->first_epoch_busy=refusal;
            pending->last_epoch_busy=refusal;
        }
        if ((status==DirectCpuStatus::RetryAuthority || status==DirectCpuStatus::RetryMutation) &&
            std::chrono::steady_clock::now()<pending->deadline && SuspendPm4(status)) return;
        if (status!=DirectCpuStatus::Ready) {
            m_renderer.GetGpu().LogRetryWitness("GUEST_DRAW_INDEX_INDIRECT_EPOCH","GUEST_DRAW_INDEX_INDIRECT_QUEUE",pending->first_epoch_busy,pending->last_epoch_busy);
            EXIT("GUEST_DRAW_INDEX_INDIRECT_REFUSED phase=args_read status=%u address=%llx site=%s attempts=%u\n",
                 unsigned(status),static_cast<unsigned long long>(address),refusal.site ? refusal.site : "absent",pending->read_attempts);
        }
        // A shader capture can suspend. Keep this exact record for the retry.
        if (indexed) {
            DrawIndexArgs draw{};
            if (const auto* why=PrepareGuestIndexIndirectDraw(words,m_index_base_addr,m_index_buffer_size,m_index_type_and_size,draw)) {
                EXIT("GUEST_DRAW_INDEX_INDIRECT_REFUSED phase=%s base=%llx capacity=%u type=%u first=%u count=%u instances=%u\n",
                     why,static_cast<unsigned long long>(m_index_base_addr),m_index_buffer_size,m_index_type_and_size,words[2],words[0],words[1]);
            }
            pending->draw=draw;
        } else {
            pending->auto_draw=DrawAutoArgs{.vertex_count=words[0], .instance_count=words[1],
                                           .first_vertex=words[2], .first_instance=words[3],
                                           .offset_source=DrawOffsetSource::IndirectArgs};
        }
    }
    auto& renderer=m_renderer.GetRenderExecutor();
    const bool completed=indexed ? renderer.DrawIndex(m_submit_id,DrawBuffer(),*pending->draw,&m_gpu_code_selection) :
                                   renderer.DrawAuto(m_submit_id,DrawBuffer(),*pending->auto_draw,&m_gpu_code_selection);
    if (!completed) {
        SuspendPm4();
        return;
    }
    m_num_instances=indexed ? pending->draw->instance_count : pending->auto_draw->instance_count;
    m_num_instances_addr=0;
    pending.reset();
    Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws,1);
}

void CommandProcessor::DrawIndirectMulti(uint32_t data_offset, uint32_t max_count_or_count,
                                         const volatile uint32_t* count_addr,
                                         uint32_t stride_in_bytes, IndirectDrawRegisters registers,
                                         uint32_t draw_initiator, bool indexed) {
	if (Common::GuestMemory::base == 0) CountDraw();
	EXIT_NOT_IMPLEMENTED(m_ucfg.HasUnsupportedStereoDrawState());
	EXIT_NOT_IMPLEMENTED((draw_initiator & ~0x20u) != (indexed ? 0u : 2u));
	EXIT_NOT_IMPLEMENTED(m_draw_indirect_args_base_addr == 0);

	GpuCapture::Touch(reinterpret_cast<uint64_t>(count_addr), sizeof(uint32_t));
	// KYTY_QUEUE_INDIRECT_DRAWS: the packet did not drain; a queued writer draw of these bytes runs first.
	if (count_addr != nullptr) {
		(void)CpPipeline::ReadHazard(reinterpret_cast<uint64_t>(count_addr), sizeof(uint32_t));
	}
	const auto draw_count = count_addr == nullptr
	                            ? max_count_or_count
	                            : std::min(uint32_t {*count_addr}, max_count_or_count);
	// The guest records match Vulkan's indirect commands byte for byte. The stride only separates
	// them: with one record or none, any value will do.
	const uint32_t record_size =
	    indexed ? sizeof(vk::DrawIndexedIndirectCommand) : sizeof(vk::DrawIndirectCommand);
	if ((stride_in_bytes & 3u) != 0 || stride_in_bytes < record_size) {
		EXIT_NOT_IMPLEMENTED(draw_count > 1);
		static std::atomic<bool> logged {false};
		if (!logged.exchange(true, std::memory_order_relaxed)) {
			LOGF("DrawIndirectMulti: unused stride %u with %u draws\n", stride_in_bytes, draw_count);
		}
		stride_in_bytes = record_size;
	}
	if (draw_count == 0) {
		return;
	}
	Common::DebugCounters::Add(Common::DebugCounters::Counter::IndirectDraws, draw_count);
	struct PacketTimer {
		uint32_t records;
		uint64_t start = CpPipeline::IndirectProfEnabled() ? EopNowNs() : 0;
		~PacketTimer() {
			if (PerfStats::Enabled()) CpPipeline::NoteIndirectPacket(records, start != 0 ? EopNowNs() - start : 0);
		}
	} packet_timer {draw_count};

	auto&      executor  = m_renderer.GetRenderExecutor();
	const auto args_addr = m_draw_indirect_args_base_addr + data_offset;
	GpuCapture::Touch(args_addr, uint64_t {draw_count} * stride_in_bytes);
	(void)CpPipeline::ReadHazard(args_addr, uint64_t {draw_count} * stride_in_bytes);
	// KYTY_QUEUE_INDIRECT_DRAWS=2: the count and records read without a drain equal those after one.
	if (CpPipeline::VerifyIndirectDraws()) {
		const auto           size = uint64_t {draw_count} * stride_in_bytes;
		std::vector<uint8_t> before(size);
		std::memcpy(before.data(), reinterpret_cast<const void*>(args_addr), size);
		CpPipeline::Drain();
		const bool same_count =
		    count_addr == nullptr || std::min(uint32_t {*count_addr}, max_count_or_count) == draw_count;
		CpPipeline::NoteIndirectReadCheck(
		    same_count && std::memcmp(before.data(), reinterpret_cast<const void*>(args_addr), size) == 0);
	}
	struct IndirectScope {
		IndirectScope() { CpSplitProf::SetIndirect(true); }
		~IndirectScope() { CpSplitProf::SetIndirect(false); }
	} indirect_scope;
	// NUM_INSTANCES keeps the last draw's instance count.
	m_num_instances_addr = args_addr + static_cast<uint64_t>(draw_count - 1) * stride_in_bytes +
	                       offsetof(vk::DrawIndirectCommand, instanceCount);
	// With no SGPRs to patch, the GPU reads the records if the shaders allow. Shaders apply
	// the records' offsets only through those SGPRs: the index VGPRs leave Vulkan's bases out,
	// but a rewritten fetch still reads its attributes at them, which matches only while they
	// equal the SGPRs its prolog adds. With KYTY_MESH_INDIRECT_GPU, a mesh-emulated draw's task shader also
	// writes the records' bases to the patched vertex/instance user-data slots.
	DrawIndirectArgs records {args_addr, draw_count, stride_in_bytes};
	const bool       patched = registers.vertex_offset != Pm4::SH_NOP ||
	                     registers.instance_offset != Pm4::SH_NOP ||
	                     registers.index_offset != Pm4::SH_NOP || registers.draw_index != Pm4::SH_NOP;
	// With KYTY_INDIRECT_DRAW_GPU, a plain vertex shader, or the local shader of a tessellated
	// draw (its user data is the HS block; KYTY_INDIRECT_DRAW_GPU_TESS=0: CPU walk), loads the
	// patched slots from the records' bases, for records the GPU wrote (the CPU walk would wait
	// for them). Mesh, quad-list and 8-bit index draws keep the CPU walk.
	const auto vertex_records = [&] {
		const auto prim         = m_ucfg.GetPrimType();
		const bool tess         = prim == Prospero::PrimitiveType::kPatch;
		const auto records_size = static_cast<uint64_t>(draw_count - 1) * stride_in_bytes +
		                          (indexed ? sizeof(vk::DrawIndexedIndirectCommand)
		                                   : sizeof(vk::DrawIndirectCommand));
		return IndirectDrawGpuEnabled() && (!tess || IndirectDrawGpuTessEnabled()) &&
		       prim != Prospero::PrimitiveType::kQuadListLegacy &&
		       !(indexed && m_index_type_and_size == 2u) &&
		       IndirectDrawOffsets(registers, records.offsets,
		                           tess ? Pm4::SPI_SHADER_USER_DATA_HS_0
		                                : Pm4::SPI_SHADER_USER_DATA_GS_0) &&
		       (tess || !ShaderVertexStageIsMesh(m_sh_ctx.GetVs(), m_ctx)) &&
		       Libs::LibKernel::Memory::IsGpuDirtyBufferRange(args_addr, records_size);
	};
	// The executor reads a mesh draw's records from a task shader: give it one only when due.
	const bool mesh        = ShaderVertexStageIsMesh(m_sh_ctx.GetVs(), m_ctx);
	const bool mesh_gpu    = mesh && MeshIndirectGpuDue();
	const bool gpu_records = (!patched && (!mesh || mesh_gpu)) ||
	                         (mesh_gpu && IndirectDrawOffsets(registers, records.offsets)) ||
	                         vertex_records();
	if (gpu_records && (!indexed || m_index_buffer_size != 0) &&
	    (indexed ? executor.DrawIndex(m_submit_id, DrawBuffer(),
	                                  {.index_count         = m_index_buffer_size,
	                                   .index_addr          = IndexAddress(0),
	                                   .index_type_and_size = m_index_type_and_size,
	                                   .indirect            = records})
	             : executor.DrawAuto(m_submit_id, DrawBuffer(), {.indirect = records}))) {
		return;
	}

	for (uint32_t i = 0; i < draw_count; i++) {
		const auto addr = args_addr + static_cast<uint64_t>(i) * stride_in_bytes;
		if (!indexed) {
			const auto& args = *reinterpret_cast<const vk::DrawIndirectCommand*>(addr);
			PatchIndirectDrawOffsets(*this, registers, args.firstVertex, args.firstInstance, 0, i);
			executor.DrawAuto(m_submit_id, DrawBuffer(), {.vertex_count   = args.vertexCount,
			                                    .instance_count = args.instanceCount,
			                                    .first_vertex   = args.firstVertex,
			                                    .first_instance = args.firstInstance,
			                                    .offset_source  = DrawOffsetSource::IndirectArgs});
			continue;
		}

		const auto& args = *reinterpret_cast<const vk::DrawIndexedIndirectCommand*>(addr);
		PatchIndirectDrawOffsets(*this, registers, static_cast<uint32_t>(args.vertexOffset),
		                         args.firstInstance, args.firstIndex, i);
		const auto available =
		    m_index_buffer_size != 0
		        ? m_index_buffer_size - std::min(args.firstIndex, m_index_buffer_size)
		        : UINT32_MAX;
		executor.DrawIndex(m_submit_id, DrawBuffer(), {.index_count    = std::min(args.indexCount, available),
		                                     .index_addr     = IndexAddress(args.firstIndex),
		                                     .instance_count = args.instanceCount,
		                                     .index_type_and_size = m_index_type_and_size,
		                                     .base_vertex         = args.vertexOffset,
		                                     .first_instance      = args.firstInstance,
		                                     .offset_source = DrawOffsetSource::IndirectArgs});
	}
}

void CommandProcessor::DispatchDirect(uint32_t thread_group_x, uint32_t thread_group_y,
                                      uint32_t thread_group_z, uint32_t mode) {
    auto& renderer=m_renderer.GetRenderExecutor();
    std::shared_ptr<const ComputeCodeSnapshot> guest_code;
    Pm4Execution* compute_execution=nullptr;
    std::chrono::steady_clock::time_point prepare_deadline{};
    GuestRange borrowed{};
    std::shared_ptr<const ComputeCpuSnapshot> borrowed_cpu;
    std::shared_ptr<Pm4Execution::ComputeContinuationProbe> borrowed_successor;
    bool overwrite_borrowed=false;
    bool late_projection=false;
    constexpr bool retain_next_env = Common::GuestMemory::FexBuild; // frozen at its validated value
    const bool retain_next=retain_next_env;
    const auto retry_without_borrow=[&] {
        if(compute_execution) compute_execution->FinishGpuCodeRequest();
        m_gpu_code_selection.reset();
        (void)m_renderer.PublishRetainedGuestImage();
        DispatchDirect(thread_group_x,thread_group_y,thread_group_z,mode);
    };
    if (Common::GuestMemory::base && thread_group_x && thread_group_y && thread_group_z && (mode&1)) {
        const std::array<uint64_t,1> address{m_sh_ctx.GetCs().cs_regs.data_addr};
        LibKernel::Memory::GpuCodeRefusal diagnostic{}; diagnostic.cs=address[0]; diagnostic.count=1;
        LibKernel::Memory::DirectCpuStatus status;
        GpuCodeRequest request;
        std::chrono::steady_clock::time_point deadline;
        compute_execution=g_current_processor==this ? g_current_execution : nullptr;
        if (renderer.m_resident_compute_pair) {
            const auto* probe=compute_execution && compute_execution->m_compute_continuation_probe ? &*compute_execution->m_compute_continuation_probe : nullptr;
            const auto offset=compute_execution ? compute_execution->m_buffer_stack.back().offset_dw : 0u;
            auto regs=m_sh_ctx.GetCs();
            regs.cs_regs.wave_size=Pm4::ComputeWaveSize(mode);
            if (probe && probe->consumer && offset-probe->producer_offset==probe->packets.consumer_offset &&
                probe->packets.MatchesPacket(probe->packets.consumer_offset,g_current_packet) &&
                regs.cs_regs==probe->registers.cs_regs && std::ranges::equal(regs.cs_user_sgpr.value,probe->registers.cs_user_sgpr.value) &&
                ComputeCodeSnapshotCurrent(*probe->consumer->code)) {
                const auto consumer=probe->consumer;
                const auto& words=consumer->code->code;
                const std::span bytes(reinterpret_cast<const uint8_t*>(words.data()),words.size()*sizeof(uint32_t));
                const auto& owner=*renderer.m_resident_compute_pair->owner;
                if (owner.MatchesBacking(address[0],bytes) && consumer->ProjectedReadsMatch(owner)) {
                    m_sh_ctx.SetCsWaveSize(regs.cs_regs.wave_size);
                    const auto successor=probe->successor;
                    const bool retain=successor && renderer.m_resident_compute_pair->deferred_label &&
                                      successor->packets.MatchesPacket(0,g_current_packet);
                    const auto result=renderer.DispatchDirect(CurrentBuffer(),thread_group_x,thread_group_y,thread_group_z,mode,IsAsyncComputeQueue(),{},{},nullptr,nullptr,consumer,retain);
                    if(result==LibKernel::Memory::DirectCpuStatus::Ready) {
                        m_last_direct_compute_code=consumer->code;
                        if(retain && !m_renderer.RetainedGuestImageRange().Empty()) {
                            if(PerfStats::GuestComputeFlowEnabled())
                                std::fprintf(stderr,"GUEST_COMPUTE_RETAINED_NEXT bytes=%llu\n",static_cast<unsigned long long>(m_renderer.RetainedGuestImageRange().size));
                            compute_execution->m_compute_continuation_probe=std::move(*successor);
                        } else {
                            compute_execution->m_compute_continuation_probe.reset();
                        }
                        return;
                    }
                }
            }
            renderer.PublishResidentGuestComputePair();
            if(compute_execution) compute_execution->m_compute_continuation_probe.reset();
        }
        if(m_renderer.HasRetainedGuestImages()) {
            const auto* probe=compute_execution && compute_execution->m_compute_continuation_probe ? &*compute_execution->m_compute_continuation_probe : nullptr;
            const auto retained=m_renderer.RetainedGuestImageRange();
            auto registers=m_sh_ctx.GetCs();
            registers.cs_regs.wave_size=Pm4::ComputeWaveSize(mode);
            if(!retained.Empty() && probe && (probe->consumer || probe->code_for_projection) && m_renderer.HasRetainedGuestLabel() &&
               compute_execution->m_buffer_stack.back().offset_dw-probe->producer_offset==probe->packets.consumer_offset &&
               probe->packets.MatchesPacket(probe->packets.consumer_offset,g_current_packet) &&
               registers.cs_regs==probe->registers.cs_regs &&
               std::ranges::equal(registers.cs_user_sgpr.value,probe->registers.cs_user_sgpr.value)) {
                borrowed=retained;
                borrowed_cpu=probe->consumer;
                borrowed_successor=probe->successor;
                overwrite_borrowed=probe->overwrite_borrowed;
                guest_code=borrowed_cpu ? borrowed_cpu->code : probe->code_for_projection;
                late_projection=!borrowed_cpu;
            } else {
                if (probe && probe->code_for_projection && PerfStats::BindProfEnabled())
                    std::fputs("GUEST_COMPUTE_CHAIN_FALLBACK phase=dispatch_identity\n",stderr);
                if(PerfStats::GuestComputeFlowEnabled())
                    std::fputs("GUEST_COMPUTE_BORROW_REFUSED site=continuation_or_label\n",stderr);
                (void)m_renderer.PublishRetainedGuestImage();
            }
            if(compute_execution) compute_execution->m_compute_continuation_probe.reset();
        }
        status=compute_execution ? compute_execution->PrepareGpuCodeRequest(m_submit_id,g_current_packet,std::chrono::steady_clock::now(),request,deadline) : LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable;
        // An indirect request fixes the initiator only; its group counts are read from guest memory on every slice.
        if(status==LibKernel::Memory::DirectCpuStatus::Ready) {
            const auto& words=request.packet;
            const bool matches=words[0]==0xc0011600u ? words[2]==mode :
                               words[0]==0xc0021600u ? words[3]==mode :
                               words[1]==thread_group_x && words[2]==thread_group_y && words[3]==thread_group_z && words[4]==mode;
            if(!matches) status=LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable;
        }
        if(status!=LibKernel::Memory::DirectCpuStatus::Ready && !borrowed.Empty()) { retry_without_borrow();return; }
        if(status!=LibKernel::Memory::DirectCpuStatus::Ready) { if(compute_execution) compute_execution->FinishGpuCodeRequest();m_gpu_code_selection.reset();EXIT("GUEST_COMPUTE_REFUSED phase=request status=%u\n",unsigned(status)); }
        // A new capture excludes all live Direct leases, including the retained writer.
        if(borrowed.Empty()) {
            LibKernel::Memory::GpuCodeRefusalScope scope(diagnostic);
            status=SnapshotGpuCodeSet(address,std::span(&guest_code,1),m_gpu_code_selection,LibKernel::Memory::GpuCodeRoute::Compute,request,deadline,{},true);
        }
        if (status==LibKernel::Memory::DirectCpuStatus::UnsupportedDomain || status==LibKernel::Memory::DirectCpuStatus::CoherenceUnavailable) {
            static std::atomic_flag emitted=ATOMIC_FLAG_INIT;
            if (!emitted.test_and_set(std::memory_order_relaxed)) {
                char line[2048];
                using Metadata=LibKernel::Memory::GpuCodeRefusal::Metadata;
                const char* metadata=diagnostic.metadata==Metadata::Absent ? "absent" : diagnostic.metadata==Metadata::FoundInvalid ? "found_invalid" : diagnostic.metadata==Metadata::Selected ? "selected" : "not_exercised";
                const bool usable=diagnostic.status==status && diagnostic.site && diagnostic.fields && !diagnostic.claimed && LibKernel::Memory::g_gpu_code_refusal!=&diagnostic && diagnostic.cs==address[0] && diagnostic.index==0 && diagnostic.count==1 && diagnostic.metadata!=Metadata::NotExercised && (diagnostic.metadata!=Metadata::Selected || (diagnostic.domain_present && diagnostic.selected_generation_present));
                const int length=std::snprintf(line,sizeof(line),"GPU_COMPUTE_CODE_REFUSAL usable=%u status=%u record_valid=%u site=%s cs=%llx index=%llu count=%llu metadata=%s resumed=%u bytes=%llu type=%llu domain_present=%u domain=%llx selected_generation_present=%u selected_generation=%llu current_generation_present=%u current_generation=%llu literal=%s inventory_branch=%s fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx",unsigned(usable),unsigned(status),unsigned(usable),diagnostic.site ? diagnostic.site : "MISSING",(unsigned long long)diagnostic.cs,(unsigned long long)diagnostic.index,(unsigned long long)diagnostic.count,metadata,unsigned(diagnostic.resumed),(unsigned long long)diagnostic.bytes,(unsigned long long)diagnostic.type,unsigned(diagnostic.domain_present),(unsigned long long)diagnostic.domain,unsigned(diagnostic.selected_generation_present),(unsigned long long)diagnostic.selected_generation,unsigned(diagnostic.current_generation_present),(unsigned long long)diagnostic.current_generation,diagnostic.literal ? diagnostic.literal : "absent",diagnostic.inventory_branch ? diagnostic.inventory_branch : "absent",diagnostic.fields ? diagnostic.fields : "absent",(unsigned long long)diagnostic.details[0],(unsigned long long)diagnostic.details[1],(unsigned long long)diagnostic.details[2],(unsigned long long)diagnostic.details[3],(unsigned long long)diagnostic.details[4],(unsigned long long)diagnostic.details[5],(unsigned long long)diagnostic.details[6],(unsigned long long)diagnostic.details[7],(unsigned long long)diagnostic.details[8],(unsigned long long)diagnostic.details[9]);
                if (length<0) {
                    constexpr char error4[]="GPU_COMPUTE_CODE_REFUSAL usable=0 status=4 record_valid=0 format_error=1",error5[]="GPU_COMPUTE_CODE_REFUSAL usable=0 status=5 record_valid=0 format_error=1";
                    std::memcpy(line,status==LibKernel::Memory::DirectCpuStatus::UnsupportedDomain ? error4 : error5,sizeof(error4));
                } else if (size_t(length)>=sizeof(line)) {
                    constexpr char truncated4[]="GPU_COMPUTE_CODE_REFUSAL usable=0 status=4 record_valid=0 TRUNCATED=1",truncated5[]="GPU_COMPUTE_CODE_REFUSAL usable=0 status=5 record_valid=0 TRUNCATED=1";
                    std::memcpy(line,status==LibKernel::Memory::DirectCpuStatus::UnsupportedDomain ? truncated4 : truncated5,sizeof(truncated4));
                }
                std::fprintf(stderr,"%s\n",line);
                if (const auto& pending=compute_execution->m_gpu_code_pending) {
                    const auto& last=pending->last_suspension;
                    const auto remaining_us=std::chrono::duration_cast<std::chrono::microseconds>(pending->deadline-std::chrono::steady_clock::now()).count();
                    std::fprintf(stderr,"GUEST_COMPUTE_CODE_PREPARATION submit=%llx root=%llx offset=%x preparing=%u captures=%u last_suspend=%s last_status=%d last_site=%s suspend_deadline_armed=%u remaining_us_at_suspend=%lld remaining_us=%lld\n",
                                 static_cast<unsigned long long>(request.submit),static_cast<unsigned long long>(request.root),request.offset,unsigned(pending->preparing),pending->successful_captures,
                                 last.stage ? last.stage : "absent",last.status ? int(*last.status) : -1,last.site ? last.site : "absent",
                                 unsigned(last.remaining_us.has_value()),static_cast<long long>(last.remaining_us.value_or(0)),static_cast<long long>(remaining_us));
                }
            }
        }
        if (SuspendPm4(status)) {
            compute_execution->RecordGpuCodeSuspension("compute_code_capture",status,diagnostic.site);
            return;
        }
        if (status!=LibKernel::Memory::DirectCpuStatus::Ready) { compute_execution->FinishGpuCodeRequest();EXIT("GUEST_COMPUTE_REFUSED phase=code_capture status=%u\n",unsigned(status)); }
        prepare_deadline=compute_execution->BeginGpuCodePreparation(m_submit_id,std::chrono::steady_clock::now());
        if (late_projection) {
            using LibKernel::Memory::DirectCpuStatus;
            // The live label lease can exclude the SRT page even when the descriptor bytes are disjoint.
            if(!m_renderer.SignalRetiredGuestLabel()) {
                if(PerfStats::BindProfEnabled())
                    std::fputs("GUEST_COMPUTE_CHAIN_FALLBACK phase=label_retirement\n",stderr);
                retry_without_borrow();
                return;
            }
            auto regs=m_sh_ctx.GetCs();
            regs.cs_regs.wave_size=Pm4::ComputeWaveSize(mode);
            const auto deadline=std::min(prepare_deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(2));
            LibKernel::Memory::GpuCodeRefusal refusal{};
            DirectCpuStatus projected;
            {
                LibKernel::Memory::GpuCodeRefusalScope scope(refusal);
                projected=m_renderer.GetPipelineCache().PrepareGuestComputeCpu(regs,mode,thread_group_x,thread_group_y,thread_group_z,IsAsyncComputeQueue(),guest_code,deadline,borrowed_cpu,true);
            }
            if(projected!=DirectCpuStatus::Ready) {
                if(PerfStats::BindProfEnabled())
                    std::fprintf(stderr,"GUEST_COMPUTE_CHAIN_FALLBACK phase=srt status=%u site=%s\n",unsigned(projected),refusal.site ? refusal.site : "none");
                retry_without_borrow();
                return;
            }
        }
    }
	m_sh_ctx.SetCsWaveSize(Pm4::ComputeWaveSize(mode));
	if (Common::GuestMemory::base != 0) {
		if (graphics_debug_dump_enabled()) {
			static std::atomic<uint32_t> log_count {0};
			if (log_count.fetch_add(1, std::memory_order_relaxed) < 1024) {
				const auto& cs = m_sh_ctx.GetCs().cs_regs;
				const auto& oa = m_guest_gds_oa.counters[m_guest_gds_oa.GetIndex()];
				LOGF("QueuePoint DispatchDirect: frame=%u submit=%" PRIu64
				     " groups=%ux%ux%u local=%ux%ux%u mode=0x%08" PRIx32 " wave=%u cs=0x%016" PRIx64
				     " oa_index=%u oa_enabled=%s oa_addr=0x%04" PRIx32 " oa_space=0x%08" PRIx32
				     "\n",
				     m_renderer.GetGpu().GetFrameNum(), m_submit_id, thread_group_x, thread_group_y, thread_group_z,
				     std::max(cs.num_thread_x, 1u), std::max(cs.num_thread_y, 1u),
				     std::max(cs.num_thread_z, 1u), mode, static_cast<uint32_t>(cs.wave_size),
				     cs.data_addr, m_guest_gds_oa.GetIndex(),
				     oa.IsCounterEnabled() ? "true" : "false", oa.GetAddressBytes(),
				     oa.GetSpaceAvailable());
			}
		}

		const auto offset=compute_execution ? compute_execution->m_buffer_stack.back().offset_dw : 0u;
		const bool trace_pairs=PerfStats::GuestComputeFlowEnabled();
		constexpr bool retain_output_env = Common::GuestMemory::FexBuild; // frozen at its validated value
		const bool retain_output=retain_output_env;
		if(retain_output && borrowed.Empty() && compute_execution &&
		   StartGuestIndirectComputeGroup(*compute_execution,{thread_group_x,thread_group_y,thread_group_z},mode,guest_code,prepare_deadline)) {
			if(!compute_execution->m_suspended) compute_execution->FinishGpuCodeRequest();
			return;
		}
		const auto* probe=compute_execution && compute_execution->m_compute_continuation_probe ? &*compute_execution->m_compute_continuation_probe : nullptr;
		const bool check_consumer=trace_pairs && probe && offset-probe->producer_offset==probe->packets.consumer_offset;
		std::optional<Pm4Execution::GuestComputeContinuation> next;
		std::optional<HW::ComputeShaderInfo> consumer_registers;
		std::optional<RenderExecutor::GuestComputePairPreparation> pair;
		std::shared_ptr<Pm4Execution::ComputeContinuationProbe> successor;
		if (borrowed.Empty() && compute_execution && (trace_pairs || retain_output) && g_current_packet.front()==0xc0031500u) {
			// This diagnostic uses the producer address from the measured intro.
			const bool trace_global=trace_pairs && guest_code->guest_address==0x5007c7500;
			const char* global_refusal=nullptr;
			next=compute_execution->SnapshotComputeContinuation(offset,trace_global ? &global_refusal : nullptr);
			const bool producer_matches=next && next->MatchesPacket(0,g_current_packet);
			if (trace_global && (!producer_matches || !next->GlobalWriteback())) {
				std::fprintf(stderr,"GUEST_COMPUTE_GLOBAL_SNAPSHOT_REFUSED root=%llx submit=%llx offset=%x phase=%s\n",
				             (unsigned long long)compute_execution->GuestRootAddress(),(unsigned long long)m_submit_id,
				             offset,global_refusal ? global_refusal : "producer_mismatch");
			}
			if (producer_matches) {
				consumer_registers=next->ConsumerRegisters(m_sh_ctx.GetCs());
				auto consumer_code=guest_code;
				if (next->GlobalWriteback()) {
					consumer_code.reset();
					const auto& cursor=compute_execution->m_buffer_stack.back();
					const auto packet=std::span(next->words).subspan(next->consumer_offset,5);
					const auto request=MakeGpuCodeRequest(m_submit_id,*compute_execution,compute_execution->m_buffer_stack.size(),cursor.commands,offset+next->consumer_offset,packet);
					const std::array addresses{consumer_registers->cs_regs.data_addr};
					std::shared_ptr<GpuCodeSelection> selection;
					const auto deadline=std::min(prepare_deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(2));
					if (request.Valid() && addresses[0]!=guest_code->guest_address) {
						// The renderer compares both shaders' physical backing under the owner before dispatching.
						if (m_last_direct_compute_code && m_last_direct_compute_code->guest_address==addresses[0] &&
						    ComputeCodeSnapshotCurrent(*m_last_direct_compute_code)) {
							consumer_code=m_last_direct_compute_code;
							if (trace_pairs) std::fputs("GUEST_COMPUTE_GLOBAL_CAPTURE_REUSED\n",stderr);
						} else {
							const auto capture=SnapshotGpuCodeSet(addresses,std::span(&consumer_code,1),selection,LibKernel::Memory::GpuCodeRoute::Compute,request,deadline);
							if (trace_pairs) std::fprintf(stderr,"GUEST_COMPUTE_GLOBAL_CAPTURE root=%llx submit=%llx offset=%x status=%u\n",
							                             (unsigned long long)request.root,(unsigned long long)request.submit,offset,unsigned(capture));
							if (capture!=LibKernel::Memory::DirectCpuStatus::Ready) consumer_code.reset();
						}
					} else if (trace_global) {
						std::fprintf(stderr,"GUEST_COMPUTE_GLOBAL_SNAPSHOT_REFUSED root=%llx submit=%llx offset=%x phase=%s\n",
						             (unsigned long long)compute_execution->GuestRootAddress(),(unsigned long long)m_submit_id,offset,
						             request.Valid() ? "same_shader" : "consumer_request");
					}
				}
				if (consumer_code) {
					pair.emplace(RenderExecutor::GuestComputePairPreparation{*consumer_registers,next->groups,next->mode,next->label64,next->label32,next->writeback_address,std::move(consumer_code)});
					pair->retain_output=retain_output;
					if(retain_next && retain_output && next->CanDeferGlobalLabel()) {
						const auto producer=offset+next->consumer_offset;
						const auto next_dispatch=std::span(next->words).subspan(next->consumer_offset,5);
						if(const auto following=compute_execution->SnapshotComputeContinuation(producer);
						   following && following->CanDeferGlobalLabel() && following->MatchesPacket(0,next_dispatch)) {
							const auto regs=following->ConsumerRegisters(*consumer_registers);
							if(regs.cs_regs.data_addr==guest_code->guest_address) {
								std::shared_ptr<const ComputeCpuSnapshot> cpu;
								const auto deadline=std::min(prepare_deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(2));
								const auto status=m_renderer.GetPipelineCache().PrepareGuestComputeCpu(regs,following->mode,following->groups[0],following->groups[1],following->groups[2],IsAsyncComputeQueue(),guest_code,deadline,cpu,true);
								if(status==LibKernel::Memory::DirectCpuStatus::Ready) {
									successor=std::make_shared<Pm4Execution::ComputeContinuationProbe>(*following,producer,producer+uint32_t(next_dispatch.size()),regs,std::move(cpu),nullptr);
									const auto overwrite_producer=producer+following->consumer_offset;
									const auto third_dispatch=std::span(following->words).subspan(following->consumer_offset,5);
									const auto repeat=compute_execution->SnapshotComputeContinuation(overwrite_producer);
									if(repeat && repeat->CanDeferGlobalLabel() && repeat->MatchesPacket(0,third_dispatch)) {
										const auto overwrite_regs=repeat->ConsumerRegisters(regs);
										if(overwrite_regs.cs_regs.data_addr==pair->consumer_code->guest_address) {
											std::shared_ptr<const ComputeCpuSnapshot> overwrite_cpu;
											const auto overwrite_deadline=std::min(prepare_deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(2));
											const auto projected=m_renderer.GetPipelineCache().PrepareGuestComputeCpu(overwrite_regs,repeat->mode,repeat->groups[0],repeat->groups[1],repeat->groups[2],IsAsyncComputeQueue(),pair->consumer_code,overwrite_deadline,overwrite_cpu,true);
											if(projected==LibKernel::Memory::DirectCpuStatus::Ready) {
												successor->successor=std::make_shared<Pm4Execution::ComputeContinuationProbe>(*repeat,overwrite_producer,overwrite_producer+uint32_t(third_dispatch.size()),overwrite_regs,std::move(overwrite_cpu),nullptr,true);
												auto* tail=successor->successor.get();
												// Keep only code identities for later steps. Project the live SRT when each dispatch is reached.
												for (unsigned extra=0;extra<8;++extra) {
													const auto producer=tail->producer_offset+tail->packets.consumer_offset;
													const auto packet=std::span(tail->packets.words).subspan(tail->packets.consumer_offset,5);
													const auto continuation=compute_execution->SnapshotComputeContinuation(producer);
													if(!continuation || !continuation->CanDeferGlobalLabel() || !continuation->MatchesPacket(0,packet)) break;
													const auto regs=continuation->ConsumerRegisters(tail->registers);
													const bool overwrite=!tail->overwrite_borrowed;
													const auto& code=overwrite ? pair->consumer_code : guest_code;
													if(regs.cs_regs.data_addr!=code->guest_address) break;
													tail->successor=std::make_shared<Pm4Execution::ComputeContinuationProbe>(*continuation,producer,producer+uint32_t(packet.size()),regs,nullptr,nullptr,overwrite,code);
													tail=tail->successor.get();
												}
											}
										}
									}
								} else if(trace_pairs) {
									std::fprintf(stderr,"GUEST_COMPUTE_BORROW_REFUSED site=early_srt status=%u\n",unsigned(status));
								}
							}
						}
					}
				}
			}
		}
		std::shared_ptr<const ComputeCpuSnapshot> observed;
		const auto status=renderer.DispatchDirect(CurrentBuffer(), thread_group_x, thread_group_y, thread_group_z, mode, IsAsyncComputeQueue(),guest_code,prepare_deadline,check_consumer ? &observed : nullptr,pair ? &*pair : nullptr,{},false,borrowed,borrowed_cpu,bool(borrowed_successor),overwrite_borrowed,nullptr);
		if(late_projection && PerfStats::BindProfEnabled())
			std::fprintf(stderr,"GUEST_COMPUTE_CHAIN_DISPATCH status=%u overwrite=%u bytes=%llu\n",unsigned(status),unsigned(overwrite_borrowed),static_cast<unsigned long long>(borrowed.size));
		if(status!=LibKernel::Memory::DirectCpuStatus::Ready && !borrowed.Empty()) { retry_without_borrow();return; }
		if (status==LibKernel::Memory::DirectCpuStatus::RetryMutation && SuspendPm4(status)) return;
        if(compute_execution) compute_execution->FinishGpuCodeRequest();
        if(status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_COMPUTE_REFUSED phase=prepare status=%u\n",unsigned(status));
        if ((trace_pairs || retain_output) && guest_code && !g_current_packet.empty() && g_current_packet.front()==0xc0031500u)
            m_last_direct_compute_code=guest_code;
        if(borrowed_successor && !m_renderer.RetainedGuestImageRange().Empty())
            compute_execution->m_compute_continuation_probe=std::move(*borrowed_successor);
		if (check_consumer && compute_execution->m_compute_continuation_probe) {
			auto& probe=*compute_execution->m_compute_continuation_probe;
			const auto& expected=*probe.consumer;
			const bool matches=observed && expected.code->SameSource(*observed->code) &&
			    expected.dispatch==observed->dispatch && expected.workgroups==observed->workgroups &&
			    expected.local_size==observed->local_size && expected.mode==observed->mode &&
			    expected.user_data_count==observed->user_data_count && expected.user_data==observed->user_data &&
			    expected.has_address_writes==observed->has_address_writes && expected.scratch_dwords==observed->scratch_dwords &&
			    expected.plan.info==observed->plan.info && expected.resources==observed->resources &&
			    expected.specialization==observed->specialization;
			std::fprintf(stderr,"GUEST_COMPUTE_CONTINUATION_MATCH root=%llx submit=%llx producer=%x consumer=%x match=%u\n",
			             (unsigned long long)compute_execution->GuestRootAddress(),(unsigned long long)m_submit_id,
			             probe.producer_offset,offset,unsigned(matches));
			compute_execution->m_compute_continuation_probe.reset();
		}
		if (pair) {
			const auto root=compute_execution->GuestRootAddress();
			auto& consumer=pair->consumer;
			if (trace_pairs) {
				std::fprintf(stderr,"GUEST_COMPUTE_CONTINUATION root=%llx submit=%llx offset=%x wb=%llx label64=%llx label32=%llx\n",
				             (unsigned long long)root,(unsigned long long)m_submit_id,offset,
				             (unsigned long long)next->writeback_address,(unsigned long long)next->label64,(unsigned long long)next->label32);
				std::fprintf(stderr,"GUEST_COMPUTE_CONTINUATION_CPU root=%llx submit=%llx offset=%x status=%u buffers=%zu images=%zu srt_reads=%zu\n",
				             (unsigned long long)root,(unsigned long long)m_submit_id,offset,
				             unsigned(pair->cpu_status),consumer ? consumer->resources.buffers.size() : 0,consumer ? consumer->resources.images.size() : 0,
				             consumer ? consumer->projected_reads.size() : 0);
				std::fprintf(stderr,"GUEST_COMPUTE_CONTINUATION_LEASE root=%llx submit=%llx offset=%x status=%u site=%s bytes=%llu\n",
				             (unsigned long long)root,(unsigned long long)m_submit_id,offset,unsigned(pair->admission),
				             pair->site,static_cast<unsigned long long>(pair->image_bytes));
			}
			if (consumer && !consumer->resources.images.empty() && (trace_pairs || renderer.m_resident_compute_pair)) {
				compute_execution->m_compute_continuation_probe=Pm4Execution::ComputeContinuationProbe{*next,offset,offset+uint32_t(g_current_packet.size()),*consumer_registers,std::move(consumer),std::move(successor)};
			}
		}
		return;
	}
	m_renderer.GetRenderExecutor().DispatchDirect(CurrentBuffer(), thread_group_x, thread_group_y,
	                                              thread_group_z, mode, IsAsyncComputeQueue());
}

void CommandProcessor::ProcessPssr(const Pssr::Request& request) {
	Pssr::Prof::Note(request);
	EXIT_NOT_IMPLEMENTED(IsAsyncComputeQueue());
	m_renderer.GetRenderExecutor().ProcessPssr(CurrentBuffer(), request);
}

bool CommandProcessor::StartGuestIndirectComputeGroup(Pm4Execution& execution,const std::array<uint32_t,3>& groups,uint32_t mode,const std::shared_ptr<const ComputeCodeSnapshot>& code,std::chrono::steady_clock::time_point deadline) {
#if defined(KYTY_FEX_GUEST)
    using namespace LibKernel::Memory;
    auto& renderer=m_renderer.GetRenderExecutor();
    if(IsAsyncComputeQueue() || g_current_packet.size()!=3 || g_current_packet.front()!=0xc0011600u ||
       mode!=0x41 || !code || execution.m_buffer_stack.size()!=1) return false;
    const auto& cursor=execution.m_buffer_stack.back();
    const bool trace=PerfStats::BindProfEnabled();
    const auto refuse=[&](const char* phase,DirectCpuStatus status=DirectCpuStatus::UnsupportedDomain,const char* site=nullptr,unsigned stage=0) {
        if(trace) std::fprintf(stderr,"GUEST_INDIRECT_COMPUTE_PREFLIGHT phase=%s status=%u stage=%u site=%s shader=%llx root=%llx offset=%u\n",
            phase,unsigned(status),stage,site ? site : "none",static_cast<unsigned long long>(code->guest_address),
            static_cast<unsigned long long>(execution.GuestRootAddress()),cursor.offset_dw);
        return false;
    };
    const bool known_shape=code->guest_address==0x5005d9100;
    if(renderer.m_resident_compute_pair || m_renderer.GuestComputeOwner() ||
       m_renderer.HasRetainedGuestImages()) return known_shape ? refuse("owner") : false;
    Pm4Execution::IndirectComputeGroup plan{};
    DirectCpuStatus copied{};
    if(!execution.SnapshotIndirectComputeGroup(cursor.offset_dw,plan,&copied) ||
       !plan.MatchesPacket(cursor.offset_dw,g_current_packet)) {
        if(trace && known_shape) std::fprintf(stderr,"GUEST_INDIRECT_COMPUTE_PACKET size=%zu heads=%08x,%08x,%08x,%08x,%08x,%08x,%08x,%08x\n",
            cursor.commands.size()-cursor.offset_dw,plan.words[0],plan.words[3],plan.words[8],plan.words[26],plan.words[30],plan.words[32],plan.words[64],plan.words[67]);
        return known_shape ? refuse("packet",copied) : false;
    }
    deadline=std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(4));
    RenderExecutor::GuestIndirectComputePreparation preparation{
        {},{GetDispatchIndirectArgsBaseAddress(),sizeof(groups)},
        {reinterpret_cast<const uint8_t*>(groups.data()),sizeof(groups)},
    };
    GpuCodeRefusal diagnostic{};
    GpuCodeRefusalScope scope(diagnostic);
    auto status=m_renderer.GetPipelineCache().PrepareGuestComputeCpu(m_sh_ctx.GetCs(),mode,groups[0],groups[1],groups[2],false,code,deadline,preparation.cpu,true,/*indirect_group=*/true);
    if(status!=DirectCpuStatus::Ready) {
        // Give the exact group one chance to resume before the ordinary dispatch publishes its outputs.
        const bool retry=execution.SuspendIndirectComputeGroupForRetry(status,diagnostic.site,std::chrono::steady_clock::now());
        (void)refuse(retry ? "cpu_retry" : "cpu",status,diagnostic.site);
        return retry;
    }
    execution.RetainIndirectComputeRegisterPacket(plan);
    status=renderer.DispatchDirect(CurrentBuffer(),groups[0],groups[1],groups[2],mode,false,code,deadline,nullptr,nullptr,{},false,{}, {},false,false,&preparation);
    if(status!=DirectCpuStatus::Ready) return refuse("renderer",status);
    if(m_renderer.HasRetainedGuestImages()) {
        if(trace) std::fputs("GUEST_INDIRECT_COMPUTE_HANDOFF dispatched=1\n",stderr);
        execution.m_indirect_compute_group=std::move(plan);
    }
    return true;
#else
    return false;
#endif
}

void CommandProcessor::DispatchIndirect(uint64_t args_addr, uint32_t mode) {
    if (Common::GuestMemory::base) {
        // The group counts are read like a WAIT_REG_MEM label, then dispatched by the biased DISPATCH_DIRECT path.
        // The request is taken first, so a suspended read keeps the packet identity and its budget.
        using LibKernel::Memory::DirectCpuStatus;
        if (!args_addr || (args_addr&3u) || !Common::GuestMemory::Valid(args_addr,3*sizeof(uint32_t))) EXIT("GUEST_DISPATCH_INDIRECT_REFUSED address=%llx\n",(unsigned long long)args_addr);
        auto* const execution=g_current_processor==this ? g_current_execution : nullptr;
        GpuCodeRequest request;
        std::chrono::steady_clock::time_point deadline;
        const auto prepare_request=[&] {
            const auto status=execution ? execution->PrepareGpuCodeRequest(m_submit_id,g_current_packet,std::chrono::steady_clock::now(),request,deadline) : DirectCpuStatus::CoherenceUnavailable;
            if(status!=DirectCpuStatus::Ready) {
                if(execution) execution->FinishGpuCodeRequest();
                EXIT("GUEST_DISPATCH_INDIRECT_REFUSED phase=request status=%u\n",unsigned(status));
            }
        };
        prepare_request();
        auto& plan=execution->m_indirect_compute_group;
        if(plan && !m_renderer.HasRetainedGuestImages()) execution->AbandonIndirectComputeGroup("images_absent");
        std::array<uint32_t,3> groups{};
        size_t word=0;
        const auto read_groups=[&] {
            for(word=0;word<groups.size();++word) {
                const auto status=LibKernel::Memory::ReadDirectCpu32(args_addr+4*word,groups[word]);
                if(status!=DirectCpuStatus::Ready) return status;
            }
            return DirectCpuStatus::Ready;
        };
        auto status=read_groups();
        if(plan) {
            const auto stage=(request.offset-plan->offset)/Pm4Execution::IndirectComputeGroup::Stride;
            if(status==DirectCpuStatus::Ready && stage>=1 && stage<=plan->tail.size() &&
               args_addr==plan->tail[stage-1].args && mode==0x41 && groups[0] && groups[1] && groups[2]) {
                const auto writers=m_renderer.RetainedGuestImageWriters();
                const std::array addresses{m_sh_ctx.GetCs().cs_regs.data_addr};
                std::shared_ptr<const ComputeCodeSnapshot> code;
                std::shared_ptr<GpuCodeSelection> selection;
                deadline=std::min(deadline,std::chrono::steady_clock::now()+std::chrono::milliseconds(4));
                LibKernel::Memory::GpuCodeRefusal diagnostic{};
                {
                    LibKernel::Memory::GpuCodeRefusalScope scope(diagnostic);
                    status=SnapshotGpuCodeSet(addresses,std::span(&code,1),selection,LibKernel::Memory::GpuCodeRoute::Compute,request,deadline,writers);
                }
                RenderExecutor::GuestIndirectComputePreparation preparation{
                    {},{args_addr,sizeof(groups)},{reinterpret_cast<const uint8_t*>(groups.data()),sizeof(groups)},
                };
                if(status==DirectCpuStatus::Ready) {
                    m_sh_ctx.SetCsWaveSize(Pm4::ComputeWaveSize(mode));
                    (void)execution->BeginGpuCodePreparation(m_submit_id,std::chrono::steady_clock::now());
                    LibKernel::Memory::GpuCodeRefusalScope scope(diagnostic);
                    status=m_renderer.GetPipelineCache().PrepareGuestComputeCpu(m_sh_ctx.GetCs(),mode,groups[0],groups[1],groups[2],false,code,deadline,preparation.cpu,true,/*indirect_group=*/true);
                }
                if(status==DirectCpuStatus::Ready)
                    status=m_renderer.GetRenderExecutor().DispatchDirect(CurrentBuffer(),groups[0],groups[1],groups[2],mode,false,code,deadline,nullptr,nullptr,{},false,{}, {},false,false,&preparation);
                if(status==DirectCpuStatus::Ready) {
                    execution->FinishGpuCodeRequest();
                    if(PerfStats::BindProfEnabled()) std::fprintf(stderr,"GUEST_INDIRECT_COMPUTE_HANDOFF dispatched=%u\n",stage+1);
                    if(stage==plan->tail.size()) {
                        plan.reset();
                        (void)m_renderer.PublishRetainedGuestImage();
                    }
                    return;
                }
                if(PerfStats::BindProfEnabled())
                    std::fprintf(stderr,"GUEST_INDIRECT_COMPUTE_HANDOFF_REFUSED stage=%u status=%u site=%s\n",stage,unsigned(status),diagnostic.site ? diagnostic.site : "renderer");
                plan.reset();
            } else {
                execution->AbandonIndirectComputeGroup(status==DirectCpuStatus::Ready ? "dispatch_identity" : "argument_read",status);
            }
            execution->FinishGpuCodeRequest();
            m_gpu_code_selection.reset();
            (void)m_renderer.PublishRetainedGuestImage();
            prepare_request();
            status=read_groups();
        }
        if(SuspendPm4(status)) {
            execution->RecordGpuCodeSuspension("compute_indirect_counts",status);
            return;
        }
        if(status!=DirectCpuStatus::Ready) { execution->FinishGpuCodeRequest();EXIT("GUEST_DISPATCH_INDIRECT_REFUSED phase=read status=%u address=%llx word=%zu\n",unsigned(status),(unsigned long long)args_addr,word); }
        // A no-op also drops a shader selection kept by an earlier slice's capture retry.
        if (!groups[0] || !groups[1] || !groups[2]) { execution->FinishGpuCodeRequest();m_gpu_code_selection.reset();return; }
        DispatchDirect(groups[0],groups[1],groups[2],mode);
        return;
    }
	EXIT_NOT_IMPLEMENTED(args_addr == 0 || (args_addr & 3u) != 0);
	GpuCapture::Touch(args_addr, sizeof(vk::DispatchIndirectCommand));
	// The direct path applies COMPUTE_START_X/Y/Z, with the arguments read on the CPU.
	const bool started = (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_FORCE_START_AT_000) == 0 &&
	                     m_sh_ctx.GetCs().cs_regs.start != std::array<uint32_t, 3> {};
	if (started || (mode & Pm4::COMPUTE_DISPATCH_INITIATOR_USE_THREAD_DIMENSIONS) != 0) {
		// Unless KYTY_DISPATCH_THREADS_GPU=0, thread counts the GPU wrote become group counts on the
		// GPU instead of the CPU waiting for them. The executor refuses programs that need the counts
		// on the CPU.
		m_sh_ctx.SetCsWaveSize(Pm4::ComputeWaveSize(mode));
		if (!started && DispatchThreadsGpuEnabled() &&
		    Libs::LibKernel::Memory::IsGpuDirtyBufferRange(args_addr,
		                                                   sizeof(vk::DispatchIndirectCommand)) &&
		    m_renderer.GetTextureCache().WriteBackTick(args_addr,
		                                               sizeof(vk::DispatchIndirectCommand)) == 0 &&
		    m_renderer.GetRenderExecutor().DispatchIndirect(CurrentBuffer(), args_addr, mode,
		                                                    IsAsyncComputeQueue())) {
			return;
		}
		// Snapshot all dimensions: the 12 bytes can cross a page boundary. ReadGuestMemory reads
		// GPU-written bytes through the backing, and a pending image write-back by a faulting read.
		vk::DispatchIndirectCommand args {};
		Libs::LibKernel::Memory::ReadGuestMemory(args_addr, &args, sizeof(args));
		DispatchDirect(args.x, args.y, args.z, mode);
		return;
	}
	m_sh_ctx.SetCsWaveSize(Pm4::ComputeWaveSize(mode));
	m_renderer.GetRenderExecutor().DispatchIndirect(CurrentBuffer(), args_addr, mode,
	                                                IsAsyncComputeQueue());
}

void CommandProcessor::DrawIndexAuto(DrawAutoArgs args) {
	if (Common::GuestMemory::base == 0) CountDraw();
	EXIT_NOT_IMPLEMENTED(m_ucfg.HasUnsupportedStereoDrawState());
	if (args.instance_count == 0) {
		args.instance_count = NumInstances();
	}
	if (Common::GuestMemory::base != 0) {
		if (!m_renderer.GetRenderExecutor().DrawAuto(m_submit_id, DrawBuffer(), args, &m_gpu_code_selection)) SuspendPm4();
		return;
	}
	m_renderer.GetRenderExecutor().DrawAuto(m_submit_id, DrawBuffer(), args);
}

void CommandProcessor::WaitGuestFlipDone(uint32_t handle, uint32_t index) {
	if (!m_renderer.HasVideoOut() || index == UINT32_MAX || index == UINT32_MAX - 1u) return;
	constexpr uint32_t LabelCount = 16; // Video out's buffer-label table.
	EXIT_NOT_IMPLEMENTED(index >= LabelCount);
	int bus = 0;
	const auto* labels = VideoOut::VideoOutGetBufferLabels(static_cast<int>(handle), &bus);
	EXIT_IF(labels == nullptr);
	WaitFlipDone(labels + index);
}

void CommandProcessor::WaitFlipDone(const uint64_t* label) {
	// Stall only this command processor, not the host command lane or other queues.
	if (m_renderer.HasVideoOut() && !m_renderer.GetVideoOut().IsSafeForRendering(label)) {
		SuspendPm4();
	}
}

// KYTY_GPU_OWNED_EOP_LABEL=0 disables. A RELEASE_MEM label often shares a tracker page with
// GPU-written bytes (for example a fence next to a small buffer written by compute). The CPU
// store then faulted on the GPU thread and drained the GPU to publish the page. When a cache
// buffer owns that GPU-modified page, write the label like WRITE_DATA does: into the backing
// and into the cached buffer at this point of the command stream.
static bool GpuOwnedEopLabelEnabled() {
	static std::atomic<int64_t> enabled_once {Common::OnceUnset};
	const auto enabled = static_cast<bool>(Common::Once(enabled_once, [] {
		const char* value = std::getenv("KYTY_GPU_OWNED_EOP_LABEL");
		return value == nullptr || std::strcmp(value, "0") != 0;
	}));
	return enabled;
}

// A 4- or 8-byte aligned label is published with one release store, so a guest that polls it never sees a torn value.
static void StoreLabel(void* dst, const void* data, uint64_t size) {
	const auto address = reinterpret_cast<uint64_t>(dst);
	if (size == 4 && address % 4 == 0) {
		uint32_t value = 0;
		std::memcpy(&value, data, 4);
		__atomic_store_n(static_cast<uint32_t*>(dst), value, __ATOMIC_RELEASE);
	} else if (size == 8 && address % 8 == 0) {
		uint64_t value = 0;
		std::memcpy(&value, data, 8);
		__atomic_store_n(static_cast<uint64_t*>(dst), value, __ATOMIC_RELEASE);
	} else {
		std::memcpy(dst, data, size);
	}
}

void CommandProcessor::WriteEopLabel(void* dst, const void* data, uint64_t size) {
	const auto address = reinterpret_cast<uint64_t>(dst);
	LateRead::NoteBackingWrite(address, size, true); // KYTY_LATE_READ_PROF: a command-processor write
	if (GpuOwnedEopLabelEnabled() &&
	    m_renderer.GetBufferCache().WriteGpuOwned(address, data, size)) {
		m_renderer.GetTextureCache().InvalidateMemory(address, size, RefreshProf::Label);
	} else {
		StoreLabel(dst, data, size);
	}
	LateRead::NoteBackingWrite(address, size, true);
}

void CommandProcessor::ReleaseMem(uint32_t data_sel, uint32_t interrupt_selector, void* address,
                                  uint64_t data, uint32_t interrupt_context_id,
                                  bool gl2_writeback, bool guest_packet, bool follows_clock) {
    LibKernel::Memory::GpuCodeRefusal neutral{};neutral.claimed=true;
    LibKernel::Memory::GpuCodeRefusalScope neutral_scope(neutral);
    LibKernel::Memory::GpuCodeRefusalInvocation neutral_invocation;
    if (Common::GuestMemory::base) {
        const bool interrupt=interrupt_selector!=0 && interrupt_selector!=3;
        if (interrupt_selector>4 || data_sel>3 || (data_sel && data_sel!=1 && data_sel!=2 && data_sel!=3)) EXIT("GUEST_RELEASE_REFUSED shape\n");
        RefClockWrite clock{data_sel==3 && PerfStats::Enabled()};
        const auto irq_callback = [renderer=&m_renderer,id=m_interrupt_event_id,interrupt_context_id](bool profile_reuse) {
            return [renderer,id,interrupt_context_id,profile_reuse] {
                renderer->TriggerInterrupt(id,interrupt_context_id);
                if (profile_reuse) PerfStats::Add(PerfStats::Counter::GuestReleaseReusedIrqCallbacks,1);
            };
        };
        if (follows_clock && guest_packet && data_sel==0 && interrupt_selector==1) {
            constexpr bool drain_retired_irq = Common::GuestMemory::FexBuild; // frozen at its validated value
            auto& scheduler=GetScheduler();
            const bool profile = PerfStats::BindProfEnabled();
            if (scheduler.TryReuseRetiredSharedQueue(irq_callback(profile))) {
                // This callback only signals the guest and its tick has already retired. Clear the
                // priority barrier before the next packet snapshot, which would otherwise suspend.
                if (drain_retired_irq && scheduler.WaitPriorityOperationsUntil(scheduler.CurrentTick()-1,std::chrono::steady_clock::now()+std::chrono::milliseconds(2)) && profile)
                    PerfStats::Add(PerfStats::Counter::GuestReleaseClockIrqDrained,1);
                if (profile) {
                    PerfStats::Add(PerfStats::Counter::GuestReleaseIrqRetirementReuses,1);
                    PerfStats::Add(PerfStats::Counter::GuestReleaseClockIrqRetired,1);
                }
                return;
            }
        }
        const bool reuse = guest_packet && data_sel==0 && interrupt_selector<=1 && GetScheduler().TryReuseRetiredSharedQueue();
        const bool profile_reuse = reuse && PerfStats::BindProfEnabled();
        if (data_sel) {
            LibKernel::Memory::DirectCpuLease lease;
            // Own refusal record: the neutral scope above discards sites, so a terminal refusal names none.
            LibKernel::Memory::GpuCodeRefusal diagnostic{};
            LibKernel::Memory::GpuCodeRefusalScope diagnostic_scope(diagnostic);
            LibKernel::Memory::GpuCodeRefusalInvocation diagnostic_invocation;
            if(!g_current_execution || g_current_packet.size()!=8 || reinterpret_cast<uint64_t>(address)!=(uint64_t(g_current_packet[3])|(uint64_t(g_current_packet[4])<<32)) || data!=(uint64_t(g_current_packet[5])|(uint64_t(g_current_packet[6])<<32)) || data_sel!=((g_current_packet[2]>>29)&7) || interrupt_selector!=((g_current_packet[2]>>24)&7) || interrupt_context_id!=(g_current_packet[7]&0x07ffffffu)) EXIT("GUEST_RELEASE_REFUSED identity\n");
            const auto& pair=m_renderer.GetRenderExecutor().m_resident_compute_pair;
            if (guest_packet && data_sel==2 && interrupt_selector==0 && g_current_processor==this &&
                g_current_execution->m_compute_continuation_probe &&
                pair && pair->label64_write.GuestAddress()==reinterpret_cast<uint64_t>(address)) {
                auto& renderer=m_renderer.GetRenderExecutor();
                // The second RELEASE still executes its ordinary writeback boundary.
                if (!g_current_execution->m_compute_continuation_probe->packets.GlobalSecondRelease() &&
                    renderer.DeferResidentGuestComputeLabel(data)) return;
                if (pair->publish_before_label) renderer.PublishResidentGuestComputeProducer();
                if (LibKernel::Memory::WaitDirectCpuWriteCompletion(pair->label64_write)!=LibKernel::Memory::DirectCpuStatus::Ready)
                    EXIT("GUEST_RELEASE_REFUSED resident_label64_retirement\n");
                pair->label64_write.Store64(data);
                return;
            }
            if(m_renderer.HasRetainedGuestImages()) {
                const auto& probe=g_current_execution->m_compute_continuation_probe;
                const auto label=reinterpret_cast<uint64_t>(address);
                if(guest_packet && data_sel==2 && interrupt_selector==0 && probe && (probe->consumer || probe->code_for_projection) &&
                   probe->packets.CanDeferGlobalLabel() && probe->packets.label64==label &&
                   m_renderer.DeferRetainedGuestLabel(label,data)) return;
                if (probe && probe->code_for_projection && PerfStats::BindProfEnabled())
                    std::fputs("GUEST_COMPUTE_CHAIN_FALLBACK phase=label\n",stderr);
                (void)m_renderer.PublishRetainedGuestImage();
                g_current_execution->m_compute_continuation_probe.reset();
            }
            auto status=g_current_execution->WritePm4Prefix(m_submit_id,g_current_packet,nullptr,nullptr,nullptr,nullptr,data_sel==3 ? &clock : nullptr);
            const bool prefix=status!=LibKernel::Memory::DirectCpuStatus::UnsupportedDomain;
            if(!prefix) {
                const bool claimed=diagnostic.claimed;diagnostic={};diagnostic.claimed=claimed;
                status=LibKernel::Memory::AcquireDirectCpu(reinterpret_cast<uint64_t>(address),data_sel==1 ? LibKernel::Memory::DirectCpuAccess::Write32 : LibKernel::Memory::DirectCpuAccess::Write64,lease);
                if(status==LibKernel::Memory::DirectCpuStatus::Ready) status=LibKernel::Memory::PrepareDirectCpu(lease);
            }
            if (SuspendPm4(status)) {
                g_current_execution->RecordGpuCodeSuspension("release_mem",status,diagnostic.site);
                return;
            }
            if (status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_RELEASE_REFUSED status=%u phase=%s site=%s raw_status=%u literal=%s fields=%s values=%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx,%llx\n",unsigned(status),prefix ? "prefix" : "direct",diagnostic.site ? diagnostic.site : "absent",unsigned(diagnostic.status),diagnostic.literal ? diagnostic.literal : "absent",diagnostic.fields ? diagnostic.fields : "absent",(unsigned long long)diagnostic.details[0],(unsigned long long)diagnostic.details[1],(unsigned long long)diagnostic.details[2],(unsigned long long)diagnostic.details[3],(unsigned long long)diagnostic.details[4],(unsigned long long)diagnostic.details[5],(unsigned long long)diagnostic.details[6],(unsigned long long)diagnostic.details[7],(unsigned long long)diagnostic.details[8],(unsigned long long)diagnostic.details[9]);
            if(!prefix) {
                {
                    const auto counter = data_sel==3 ? PerfStats::Counter::GuestReleaseDirectClockRetireNs
                                                     : PerfStats::Counter::GuestReleaseDirectLabelRetireNs;
                    PerfStats::ScopedTimer timer(counter,PerfStats::BindProfEnabled());
                    status=LibKernel::Memory::WaitDirectCpuWriteCompletion(lease);
                }
                if (status!=LibKernel::Memory::DirectCpuStatus::Ready) EXIT("GUEST_RELEASE_REFUSED retirement=%u\n",unsigned(status));
                if (data_sel==1) lease.Store32(uint32_t(data));
                else lease.Store64(data_sel==3 ? clock.Value() : data);
                if (data_sel==3) clock.Published(PerfStats::RefClockPath::AfterRetire);
            }
        } else if (!reuse) GetScheduler().Finish();
        if (profile_reuse) PerfStats::Add(interrupt ? PerfStats::Counter::GuestReleaseIrqRetirementReuses : PerfStats::Counter::GuestReleaseRetirementReuses,1);
        if (interrupt) GetScheduler().DeferPriorityOperation(irq_callback(profile_reuse));
        return;
    }
	GpuCapture::Touch(reinterpret_cast<uint64_t>(address), sizeof(uint64_t));
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::ReleaseMem()\n"
		     "\t data_sel           = %" PRIu32 "\n"
		     "\t interrupt_selector = %" PRIu32 "\n"
		     "\t address            = 0x%016" PRIx64 "\n"
		     "\t data               = 0x%016" PRIx64 "\n"
		     "\t interrupt_context  = 0x%08" PRIx32 "\n",
		     data_sel, interrupt_selector, reinterpret_cast<uint64_t>(address), data,
		     interrupt_context_id);
	}

	// QueuedInterrupt: kNone, kOnly, kAfterWriteConfirm, kDataAfterWriteConfirm, kSendIntCtx.
	EXIT_NOT_IMPLEMENTED(interrupt_selector > 4);
	const bool interrupt = (interrupt_selector != 0 && interrupt_selector != 3);
	// kSendIntCtx has no label, and kOnly writes none on graphics queues.
	if (address == nullptr || interrupt_selector == 4 ||
	    (interrupt_selector == 1 && !IsAsyncComputeQueue())) {
		data_sel = 0;
	}
	// A GL2 writeback makes GPU writes CPU-visible even without a signal.
	if (gl2_writeback) {
		WriteBackImages();
	}
	if (data_sel == 0 && !interrupt) {
		return;
	}
	// KYTY_RECORDER_HOST_COPY: the guest may reuse what earlier draws read once it sees this signal.
	RecorderHostCopy::DrainPending();

	// Dumped occlusion counters are written before any end-of-pipe signal reaches the guest.
	m_renderer.GetOcclusionQueries().Publish();
	// KYTY_LATE_READ_PROF: checked before this signal reaches the guest.
	m_renderer.GetBufferCache().SealLateReads();

	if (data_sel == 1 || data_sel == 2) {
		RememberLabelWrite(reinterpret_cast<uint64_t>(address), &data, data_sel == 1 ? sizeof(uint32_t) : sizeof(uint64_t));
	}
	const int eop_mode = EopAtGpuMode();
	if (eop_mode == 1) {
		ReleaseMemAtGpu(data_sel, interrupt, address, data, interrupt_context_id);
		return;
	}

	// EndOfPipeData: kNone, kImmediate32b, kImmediate64b, kRefClk; 5 reads GDS.
	uint32_t label_size = 0;
	switch (data_sel) {
		case 0: break;
		case 1: {
			const auto value = static_cast<uint32_t>(data);
			WriteEopLabel(address, &value, sizeof(value));
			label_size = sizeof(value);
			data       = value;
			break;
		}
		case 3: data = Sync::ReadReferenceClock(); [[fallthrough]];
		case 2:
			WriteEopLabel(address, &data, sizeof(data));
			label_size = sizeof(data);
			break;
		case 5: {
			GetScheduler().Finish();
			const auto gds = static_cast<uint32_t>(data);
			Sync::ReadGds(*m_renderer.GetBufferCache().GetGdsBuffer(),
			              static_cast<uint32_t*>(address), gds & 0xffffu, gds >> 16u);
			break;
		}
		default: EXIT("unknown release_mem data selector: %" PRIu32 "\n", data_sel);
	}

	if (eop_mode == 2) {
		// Verify: the label is already in memory. It is also entered in the pending table (so the
		// overlays are exercised and compared with memory), and the completion checks the delivery
		// order and whether the guest rewrote the label before the host GPU got there.
		auto&      st            = g_eop_stats;
		const auto address_value = reinterpret_cast<uint64_t>(address);
		const auto order         = g_eop_next_order.fetch_add(1, std::memory_order_relaxed);
		uint64_t   seq           = 0;
		if (label_size != 0) {
			uint64_t memory = 0;
			if (Libs::LibKernel::Memory::TryReadBacking(address_value, &memory, label_size) &&
			    std::memcmp(&memory, &data, label_size) != 0) {
				st.value_errors.fetch_add(1, std::memory_order_relaxed);
			}
			seq = g_pending_labels.Add(address_value, label_size, data, true);
		}
		const auto released_ns = EopNowNs();
		GetScheduler().DeferPriorityOperation([&renderer = m_renderer, event_id = m_interrupt_event_id,
		                                       interrupt_context_id, interrupt, address_value, label_size,
		                                       value = data, seq, order, released_ns] {
			auto& st = g_eop_stats;
			CheckOrder(order);
			if (label_size != 0) {
				NoteLatency(released_ns);
				st.checked.fetch_add(1, std::memory_order_relaxed);
				uint64_t memory = 0;
				const auto mask = g_pending_labels.RepairMask(address_value, label_size, seq);
				if (Libs::LibKernel::Memory::TryReadBacking(address_value, &memory, label_size)) {
					for (uint32_t byte = 0; byte < label_size; byte++) {
						if ((mask & (1u << byte)) != 0 && ((memory ^ value) & (uint64_t {0xff} << (8u * byte))) != 0) {
							st.overwritten.fetch_add(1, std::memory_order_relaxed);
							break;
						}
					}
				}
				g_pending_labels.Delivered(address_value, seq);
			}
			if (interrupt) {
				st.interrupts.fetch_add(1, std::memory_order_relaxed);
				renderer.TriggerInterrupt(event_id, interrupt_context_id);
			}
		}, address_value, address_value + label_size);
		return;
	}

	// GuestGpu::Process's end-of-slice flush submits the work this interrupt waits on.
	if (interrupt) {
		GetScheduler().DeferPriorityOperation(
		    [&renderer = m_renderer, event_id = m_interrupt_event_id, interrupt_context_id] {
			    renderer.TriggerInterrupt(event_id, interrupt_context_id);
		    },
		    0, 0);
	}
}

// KYTY_EOP_AT_GPU=1: see EopAtGpuMode. The completion operation captures the render context, not
// this processor: priority operations can still run while the guest GPU shuts down.
void CommandProcessor::ReleaseMemAtGpu(uint32_t data_sel, bool interrupt, void* address, uint64_t data,
                                       uint32_t interrupt_context_id, uint32_t clock_size) {
	auto&      st            = g_eop_stats;
	const auto address_value = reinterpret_cast<uint64_t>(address);
	uint32_t   label_size    = 0;
	bool       ref_clock     = false;
	switch (data_sel) {
		case 0: break;
		case 1:
			label_size = sizeof(uint32_t);
			data       = static_cast<uint32_t>(data);
			break;
		case 3:
			ref_clock  = true;
			label_size = clock_size;
			break;
		case 2: label_size = sizeof(uint64_t); break;
		case 5: {
			// The GDS bytes are read once all earlier work completed and every earlier label was
			// delivered (nothing older stays pending), then written at once.
			GetScheduler().Finish();
			GetScheduler().WaitPriorityOperations(GetScheduler().CurrentTick() - 1);
			// Timeline completion can leave older label repairs queued on the GPU thread.
			if (g_gpu_state != nullptr) {
				g_gpu_state->ProcessCommands();
			}
			const auto gds = static_cast<uint32_t>(data);
			Sync::ReadGds(*m_renderer.GetBufferCache().GetGdsBuffer(),
			              static_cast<uint32_t*>(address), gds & 0xffffu, gds >> 16u);
			st.gds.fetch_add(1, std::memory_order_relaxed);
			break;
		}
		default: EXIT("unknown release_mem data selector: %" PRIu32 "\n", data_sel);
	}

	bool     deferred = false;
	uint64_t seq      = 0;
	uint64_t value    = data;
	// Its value exists at completion only, so it never takes the immediate path.
	const bool host_clock = ref_clock && m_renderer.GetHostGpuClock().Enabled();
	if (label_size != 0) {
		value = ref_clock ? Sync::ReadReferenceClock() : data;
		// A GPU-modified destination keeps the immediate GPU-owned path: the guest reads it only
		// through a readback, which waits for this point of the command stream. Not while an older
		// label to these bytes is pending: that one would land after this one.
		if (!host_clock && GpuOwnedEopLabelEnabled() && !g_pending_labels.HasPending(address_value, label_size) &&
		    m_renderer.GetBufferCache().WriteGpuOwned(address_value, &value, label_size)) {
			m_renderer.GetTextureCache().InvalidateMemory(address_value, label_size, RefreshProf::Label);
			seq = g_pending_labels.Add(address_value, label_size, value, false);
			st.gpu_owned.fetch_add(1, std::memory_order_relaxed);
		} else {
			seq      = g_pending_labels.Add(address_value, label_size, value, true);
			deferred = true;
		}
	}
	if (!deferred && !interrupt) {
		return;
	}
	// KYTY_AB_FLAG=gpu_clock: arm 0 keeps the packet clock.
	const auto query       = host_clock && !PerfStats::AbOff("gpu_clock")
	                             ? m_renderer.GetHostGpuClock().Record(CurrentBuffer().Handle())
	                             : std::nullopt;
	const auto order       = g_eop_next_order.fetch_add(1, std::memory_order_relaxed);
	const auto released_ns = EopNowNs();
	GetScheduler().DeferPriorityOperation([&renderer = m_renderer, event_id = m_interrupt_event_id,
	                                       interrupt_context_id, interrupt, deferred, address_value,
	                                       label_size, value, host_clock, query, seq, order, released_ns] {
		auto& st = g_eop_stats;
		CheckOrder(order);
		if (deferred) {
			// End-of-pipe timestamps keep the clock read with the packet (as with 0). Read now,
			// every packet of a command buffer would get the buffer's end time and the guest's
			// pass timings would collapse; games that size their work from them then add work.
			const uint64_t label  = host_clock ? renderer.GetHostGpuClock().Resolve(query, value) : value;
			if (host_clock) {
				(query.has_value() ? st.host_clock : st.packet_clock).fetch_add(1, std::memory_order_relaxed);
			}
			const auto     result = renderer.WriteCompletedLabel(address_value, &label, label_size);
			bool repair_required = false;
			if (result == RenderContext::CompletedWrite::NotBacking &&
			    !renderer.IsMapped(address_value, label_size)) {
				// Untracked memory outside the backing: a plain store cannot need the GPU thread.
				StoreLabel(reinterpret_cast<void*>(address_value), &label, label_size);
			} else if (result != RenderContext::CompletedWrite::Done) {
				// A readback of GPU-written bytes would overwrite the label (or it lies outside the
				// backing): the GPU thread writes it again, in front of any later fault readback of
				// the page, unless a newer label to these bytes was released meanwhile.
				(result == RenderContext::CompletedWrite::GpuOwned ? st.fixups : st.fallback)
				    .fetch_add(1, std::memory_order_relaxed);
				repair_required = true;
				renderer.TrySendGpuCommand([&renderer, address_value, label_size, label, seq] {
					const auto mask = g_pending_labels.RepairMask(address_value, label_size, seq);
					for (uint32_t begin = 0; begin < label_size;) {
						if ((mask & (1u << begin)) == 0) {
							begin++;
							continue;
						}
						uint32_t end = begin + 1;
						while (end < label_size && (mask & (1u << end)) != 0) {
							end++;
						}
						const auto target = address_value + begin;
						const auto size   = end - begin;
						const auto* bytes = reinterpret_cast<const uint8_t*>(&label) + begin;
						if (GpuOwnedEopLabelEnabled() &&
						    renderer.GetBufferCache().WriteGpuOwned(target, bytes, size)) {
							renderer.GetTextureCache().InvalidateMemory(target, size, RefreshProf::Label);
						} else {
							std::memcpy(reinterpret_cast<void*>(target), bytes, size);
						}
						begin = end;
					}
					g_pending_labels.Delivered(address_value, seq);
				},LibKernel::Memory::CommandOriginGuest::EopLabelRepair);
			} else {
				uint64_t memory = 0;
				if (Libs::LibKernel::Memory::TryReadBacking(address_value, &memory, label_size) &&
				    std::memcmp(&memory, &label, label_size) != 0) {
					st.value_errors.fetch_add(1, std::memory_order_relaxed);
				}
			}
			if (!repair_required) {
				g_pending_labels.Delivered(address_value, seq);
			}
			st.deferred.fetch_add(1, std::memory_order_relaxed);
			st.checked.fetch_add(1, std::memory_order_relaxed);
			NoteLatency(released_ns);
		}
		if (interrupt) {
			st.interrupts.fetch_add(1, std::memory_order_relaxed);
			renderer.TriggerInterrupt(event_id, interrupt_context_id);
		}
	}, address_value, deferred ? address_value + label_size : address_value);
	if (deferred && EopFlushEnabled()) {
		GetScheduler().Flush();
	}
}

void CommandProcessor::WriteBackImages() {
	// GPU-written images are copied back without holding any signal: a held signal exposes the host
	// GPU's speed. Guest accesses to them wait for the copies.
	if (m_renderer.GetTextureCache().WriteBackImages()) {
		GetScheduler().Flush();
	}
}

void CommandProcessor::TriggerEvent(uint32_t event_type, uint32_t event_index,
                                    uint64_t event_address) {
	// Occlusion results: one begin/end pair of u64 per DB, 16 DBs.
	if (Common::GuestMemory::base == 0) GpuCapture::Touch(event_address, 16u * 2u * sizeof(uint64_t));
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::TriggerEvent()\n"
		     "\t event_type  = 0x%08" PRIx32 "\n"
		     "\t event_index = 0x%08" PRIx32 "\n"
		     "\t address     = 0x%016" PRIx64 "\n",
		     event_type, event_index, event_address);
	}

	const auto valid_cache_event_index = event_index == 0x00000000 || event_index == 0x00000007;
	// Partial flushes and cache writebacks only order GPU work, which the renderer's resource
	// barriers already order.
	switch (event_type) {
		// CsPartialFlush, GsPartialFlush, PsPartialFlush.
		case 0x00000007:
		case 0x0000000f:
		case 0x00000010: break;
		// CbDbDataWritebackInvalidate, CbDataWritebackInvalidate, DbDataWritebackInvalidate,
		// DbMetadataWritebackInvalidate, CbMetadataWritebackInvalidate.
		case 0x00000016:
		case 0x00000031:
		case 0x0000002a:
		case 0x0000002c:
		case 0x0000002e:
			if (!valid_cache_event_index) {
				EXIT("unknown event type: 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", event_type,
				     event_index);
			}
			break;
		case 0x0000000d:
		case 0x0000000e:
		case 0x00000012:
		case 0x00000017:
		case 0x00000018:
		case 0x00000019:
		case 0x0000001a:
		case 0x0000001b:
		case 0x00000038:
		case 0x0000003a:
			LOGF("\t temporary: ignoring unsupported event_write type 0x%08" PRIx32
			     ", index 0x%08" PRIx32 "\n",
			     event_type, event_index);
			break;
		case 0x00000039: {
			if (event_index != 0x00000001 || event_address == 0 || (event_address & 0x7u) != 0) {
				EXIT("invalid occlusion-counter dump: index=0x%08" PRIx32 ", address=0x%016" PRIx64
				     "\n",
				     event_index, event_address);
			}
			if (Common::GuestMemory::base) {
				if (m_renderer.GetOcclusionQueries().Enabled()) EXIT("GUEST_OCCLUSION_REFUSED phase=host_queries\n");
				constexpr uint64_t ready=1ull<<63u;
				WriteGuestDirectPacket(0,event_address,LibKernel::Memory::DirectPm4OcclusionSpan,ready|m_synthetic_occlusion_counter);
				if (!g_current_execution->m_suspended) m_synthetic_occlusion_counter=(m_synthetic_occlusion_counter+1u)&(ready-1u);
				break;
			}
			if (auto& queries = m_renderer.GetOcclusionQueries(); queries.Enabled()) {
				queries.Dump(event_address);
				break;
			}
			static std::once_flag warning_once;
			std::call_once(warning_once, [] {
				std::printf("Warning: game uses occlusion queries, which are treated as always "
				            "visible without --occlusion-queries; GPU usage may be higher and FPS "
				            "may be lower.\n");
			});

			// Without host occlusion queries, publish an always-visible result. The PS5 layout
			// contains one interleaved begin/end pair per DB, and bit 63 marks a result ready.
			constexpr uint64_t ready_bit    = 1ull << 63u;
			constexpr uint64_t counter_mask = ready_bit - 1u;
			auto*              results      = reinterpret_cast<volatile uint64_t*>(event_address);
			RecorderHostCopy::NoteCpWrite(event_address, 16u * 2u * sizeof(uint64_t));
			const auto         value        = ready_bit | m_synthetic_occlusion_counter;
			for (uint32_t db = 0; db < 16u; db++) {
				results[db * 2u] = value;
			}
			m_synthetic_occlusion_counter = (m_synthetic_occlusion_counter + 1u) & counter_mask;
			break;
		}
		default:
			EXIT("unknown event type: 0x%08" PRIx32 ", 0x%08" PRIx32 "\n", event_type, event_index);
	}
}

void CommandProcessor::Flip(int handle, int index, int flip_mode, int64_t flip_arg) {
	if (graphics_debug_dump_enabled()) {
		LOGF("CommandProcessor::Flip()\n");
	}
	m_renderer.GetOcclusionQueries().Publish();
	NoteFlipForGc();
	if (!m_renderer.HasVideoOut()) return;

	auto& command = CurrentBuffer();
	auto  request = Sync::PrepareVideoOutFlip(command, handle, index, flip_mode, flip_arg);
	// Flip completion touches no guest memory.
	GetScheduler().DeferPriorityOperation(
	    [&renderer = m_renderer, request] { renderer.GetVideoOut().CompleteFlip(request); }, 0, 0);
	GetScheduler().Flush();
}

void CommandProcessor::NoteFlipForGc() {
	if (m_renderer.GetGpu().m_flip_gc.Flip()) {
		PerfStats::Add(PerfStats::Counter::FlipsNoSuspend, 1);
	}
}

void CommandProcessor::PrepareCpuFlip(uint64_t request_id) {
	NoteFlipForGc();
	auto& command = CurrentBuffer();
	if (g_current_processor != nullptr) {
		EXIT("invalid graphics-thread CPU flip preparation\n");
	}
	struct ProcessorScope {
		explicit ProcessorScope(CommandProcessor& processor) { g_current_processor = &processor; }
		~ProcessorScope() { g_current_processor = nullptr; }
	};
	ProcessorScope processor_scope(*this);
	m_renderer.GetVideoOut().PrepareFlip(request_id, command);
	GetScheduler().DeferPriorityOperation(
	    [this, request_id] { m_renderer.GetVideoOut().CompleteFlip(request_id); }, 0, 0);
	GetScheduler().Flush();
}

bool GuestGpu::InPacketHandler() noexcept {
	return g_in_packet_handler;
}

bool GuestGpu::IsGpuThread() noexcept {
	return g_gpu_thread;
}

void GuestGpu::FlushBatchedUploads() {
	static const bool enabled = BufferCache::ReprotectBatchEnabled();
	if (enabled) {
		m_renderer.GetBufferCache().FlushBatchedUploads();
	}
}

void GuestGpu::FlushWrittenProtect() {
	m_renderer.GetBufferCache().FlushWrittenProtect();
}

void GuestGpu::MarkHostGpuThread() noexcept {
	g_gpu_thread = true;
}

} // namespace Libs::Graphics
